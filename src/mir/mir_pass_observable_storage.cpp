#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct LoopView {
  MirStmt* stmt = nullptr;
  MirStmt* latch = nullptr;
  std::string induction;
  const MirExpr* upper = nullptr;
  std::int64_t lower = 0;
};

struct SweepProof {
  MirFunction* function = nullptr;
  MirStmt* fill = nullptr;
  MirStmt* fillStore = nullptr;
  MirStmt* sweep = nullptr;
  MirStmt* sweepStore = nullptr;
  LoopView fillLoops[3];
  LoopView sweepLoops[3];
  MirExprPtr initialValue;
  std::string object;
  Type objectType;
  std::size_t fillIndex = 0;
  std::size_t sweepIndex = 0;
};

struct SliceDemand {
  MirExpr* addressExpr = nullptr;
  MirExprPtr plane;
  MirExprPtr row;
  std::string snapshot;
};

MirStmtPtr block(SourceLocation loc) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Block;
  result->loc = loc;
  return result;
}

MirStmtPtr conditional(SourceLocation loc, MirExprPtr condition,
                       MirStmtPtr thenStmt) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::If;
  result->loc = loc;
  result->condition = std::move(condition);
  result->thenStmt = std::move(thenStmt);
  return result;
}

std::unique_ptr<MirAddress> arrayAddress(SourceLocation loc,
                                         const std::string& name,
                                         std::vector<MirExprPtr> indices) {
  auto result = std::make_unique<MirAddress>();
  result->loc = loc;
  result->name = name;
  result->type = Type::intType();
  result->indices = std::move(indices);
  return result;
}

MirExprPtr arrayLoad(SourceLocation loc, const std::string& name,
                     std::vector<MirExprPtr> indices) {
  auto result = std::make_unique<MirExpr>();
  result->kind = MirExprKind::Load;
  result->loc = loc;
  result->type = Type::intType();
  result->address = arrayAddress(loc, name, std::move(indices));
  return result;
}

MirStmtPtr arrayStore(SourceLocation loc, const std::string& name,
                      std::vector<MirExprPtr> indices, MirExprPtr value) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Store;
  result->loc = loc;
  result->address = arrayAddress(loc, name, std::move(indices));
  result->expr = std::move(value);
  return result;
}

MirExprPtr parityIndex(SourceLocation loc, const std::string& induction,
                       std::int64_t offset) {
  MirExprPtr value = makeScalarLoad(loc, induction, Type::intType());
  if (offset != 0) {
    value = makeBinaryExpr(loc, offset > 0 ? "+" : "-", std::move(value),
                           makeIntConst(loc, std::abs(offset)));
  }
  return makeBinaryExpr(loc, "&", std::move(value), makeIntConst(loc, 1));
}

bool canonicalUnitLoop(MirStmt& stmt, LoopView& view) {
  auto canonical = stmt.metadata.find("canonical");
  auto induction = stmt.metadata.find("induction");
  auto lower = stmt.metadata.find("lower");
  auto step = stmt.metadata.find("step");
  auto boundOp = stmt.metadata.find("bound_op");
  if (stmt.kind != MirStmtKind::While || !stmt.body ||
      stmt.body->kind != MirStmtKind::Block || !stmt.condition ||
      stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->op != "<" || stmt.condition->operands.size() != 2 ||
      canonical == stmt.metadata.end() || canonical->second != "true" ||
      induction == stmt.metadata.end() || lower == stmt.metadata.end() ||
      step == stmt.metadata.end() || step->second != "1" ||
      boundOp == stmt.metadata.end() || boundOp->second != "<" ||
      !parseExactInt(lower->second, view.lower) ||
      !isLoadOf(stmt.condition->operands[0].get(), induction->second)) {
    return false;
  }
  MirStmt* latch = lastStmtInBody(stmt.body.get());
  if (!latch ||
      !matchScalarStore(latch, induction->second, "+", induction->second, 1)) {
    return false;
  }
  view.stmt = &stmt;
  view.latch = latch;
  view.induction = induction->second;
  view.upper = stmt.condition->operands[1].get();
  return !view.induction.empty() && view.upper &&
         !exprHasSideEffects(*view.upper);
}

MirStmt* uniqueNestedLoop(MirStmt& body, const MirStmt* latch) {
  if (body.kind != MirStmtKind::Block) return nullptr;
  MirStmt* result = nullptr;
  for (const MirStmtPtr& child : body.statements) {
    if (child.get() == latch || child->kind == MirStmtKind::Nop ||
        child->kind == MirStmtKind::Local ||
        (child->kind == MirStmtKind::Store && child->address &&
         child->address->indices.empty())) {
      continue;
    }
    if (child->kind != MirStmtKind::While || result) return nullptr;
    result = child.get();
  }
  return result;
}

MirStmt* uniqueArrayStore(MirStmt& body, const MirStmt* latch,
                          const std::string* expected = nullptr) {
  if (body.kind != MirStmtKind::Block) return nullptr;
  MirStmt* result = nullptr;
  for (const MirStmtPtr& child : body.statements) {
    if (child.get() == latch || child->kind == MirStmtKind::Nop ||
        child->kind == MirStmtKind::Local ||
        (child->kind == MirStmtKind::Store && child->address &&
         child->address->indices.empty())) {
      continue;
    }
    if (child->kind != MirStmtKind::Store || !child->address ||
        child->address->indices.empty() || result ||
        (expected && child->address->name != *expected)) {
      return nullptr;
    }
    result = child.get();
  }
  return result;
}

bool directInductionIndex(const MirExpr& expr, const std::string& induction) {
  return isLoadOf(&expr, induction);
}

bool matchTripleLoop(MirStmt& outer, LoopView (&loops)[3],
                     MirStmt*& store, const std::string* expected = nullptr) {
  if (!canonicalUnitLoop(outer, loops[0])) return false;
  MirStmt* middle = uniqueNestedLoop(*outer.body, loops[0].latch);
  if (!middle || !canonicalUnitLoop(*middle, loops[1])) return false;
  MirStmt* inner = uniqueNestedLoop(*middle->body, loops[1].latch);
  if (!inner || !canonicalUnitLoop(*inner, loops[2])) return false;
  store = uniqueArrayStore(*inner->body, loops[2].latch, expected);
  if (!store || !store->address || !store->expr ||
      store->address->indices.size() != 3) {
    return false;
  }
  for (std::size_t dimension = 0; dimension < 3; ++dimension) {
    if (!directInductionIndex(*store->address->indices[dimension],
                              loops[dimension].induction)) {
      return false;
    }
  }
  return true;
}

bool boundMinusOne(const MirExpr& candidate, const MirExpr& original) {
  return candidate.kind == MirExprKind::Binary && candidate.op == "-" &&
         candidate.operands.size() == 2 &&
         sameVectorExpr(*candidate.operands[0], original) &&
         isIntegerConstant(candidate.operands[1].get(), 1);
}

bool findSweepProof(MirModule& module, MirFunction& function,
                    SweepProof& proof) {
  if (!function.body || function.body->kind != MirStmtKind::Block) return false;
  auto& statements = function.body->statements;
  for (std::size_t fillIndex = 0; fillIndex < statements.size(); ++fillIndex) {
    MirStmt* fillStore = nullptr;
    LoopView fillLoops[3];
    if (!matchTripleLoop(*statements[fillIndex], fillLoops, fillStore) ||
        fillLoops[0].lower != 0 || fillLoops[1].lower != 0 ||
        fillLoops[2].lower != 0 || !isScalarConst(*fillStore->expr) ||
        exprHasSideEffects(*fillStore->expr)) {
      continue;
    }
    const std::string object = fillStore->address->name;
    auto global = std::find_if(module.globals.begin(), module.globals.end(),
                               [&](const MirDecl& decl) {
                                 return decl.name == object && !decl.isConst &&
                                        decl.type.scalar == ScalarKind::Int &&
                                        decl.type.dims.size() == 3;
                               });
    if (global == module.globals.end() ||
        std::any_of(global->type.dims.begin(), global->type.dims.end(),
                    [](std::int64_t extent) {
                      return extent <= 0 || extent > 4096;
                    })) {
      continue;
    }
    if (!sameVectorExpr(*fillLoops[0].upper, *fillLoops[1].upper) ||
        !sameVectorExpr(*fillLoops[0].upper, *fillLoops[2].upper)) {
      continue;
    }
    for (std::size_t sweepIndex = fillIndex + 1;
         sweepIndex < statements.size(); ++sweepIndex) {
      MirStmt* sweepStore = nullptr;
      LoopView sweepLoops[3];
      if (!matchTripleLoop(*statements[sweepIndex], sweepLoops, sweepStore,
                           &object) ||
          sweepLoops[0].lower != 1 || sweepLoops[1].lower != 1 ||
          sweepLoops[2].lower != 1 ||
          !boundMinusOne(*sweepLoops[0].upper, *fillLoops[0].upper) ||
          !boundMinusOne(*sweepLoops[1].upper, *fillLoops[1].upper) ||
          !boundMinusOne(*sweepLoops[2].upper, *fillLoops[2].upper) ||
          exprHasSideEffects(*sweepStore->expr) ||
          stmtHasCall(*statements[sweepIndex])) {
        continue;
      }
      proof.function = &function;
      proof.fill = statements[fillIndex].get();
      proof.fillStore = fillStore;
      proof.sweep = statements[sweepIndex].get();
      proof.sweepStore = sweepStore;
      std::copy(std::begin(fillLoops), std::end(fillLoops),
                std::begin(proof.fillLoops));
      std::copy(std::begin(sweepLoops), std::end(sweepLoops),
                std::begin(proof.sweepLoops));
      proof.initialValue = cloneMirExpr(*fillStore->expr);
      proof.object = object;
      proof.objectType = global->type;
      proof.fillIndex = fillIndex;
      proof.sweepIndex = sweepIndex;
      return true;
    }
  }
  return false;
}

bool affineOffset(const MirExpr& expr, const std::string& induction,
                  std::int64_t& offset) {
  std::int64_t coefficient = 0;
  if (!affineInductionIndex(expr, induction, coefficient, offset) ||
      coefficient != 1 || offset < -1 || offset > 1) {
    return false;
  }
  return true;
}

bool rewriteSweepExpr(MirExprPtr& expr, const SweepProof& proof,
                      const std::string& ring) {
  if (!expr) return true;
  if (expr->kind == MirExprKind::Load && expr->address &&
      expr->address->name == proof.object) {
    if (expr->address->indices.size() != 3) return false;
    std::int64_t offsets[3] = {};
    for (std::size_t dimension = 0; dimension < 3; ++dimension) {
      if (!affineOffset(*expr->address->indices[dimension],
                        proof.sweepLoops[dimension].induction,
                        offsets[dimension])) {
        return false;
      }
    }
    bool alreadyComputed = false;
    for (std::int64_t offset : offsets) {
      if (offset < 0) {
        alreadyComputed = true;
        break;
      }
      if (offset > 0) break;
    }
    if (!alreadyComputed) {
      expr = cloneMirExpr(*proof.initialValue);
      return true;
    }
    std::vector<MirExprPtr> indices;
    indices.push_back(parityIndex(expr->loc,
                                  proof.sweepLoops[0].induction, offsets[0]));
    indices.push_back(cloneMirExpr(*expr->address->indices[1]));
    indices.push_back(cloneMirExpr(*expr->address->indices[2]));
    expr = arrayLoad(expr->loc, ring, std::move(indices));
    return true;
  }
  if (expr->address && expr->address->name == proof.object) return false;
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      if (!rewriteSweepExpr(index, proof, ring)) return false;
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    if (!rewriteSweepExpr(operand, proof, ring)) return false;
  }
  return true;
}

bool containsObjectExpr(const MirExpr* expr, const std::string& object) {
  if (!expr) return false;
  if (expr->address && expr->address->name == object) return true;
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (containsObjectExpr(index.get(), object)) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (containsObjectExpr(operand.get(), object)) return true;
  }
  return false;
}

bool containsObjectStmt(const MirStmt& stmt, const std::string& object) {
  auto hasAddress = [&](const std::unique_ptr<MirAddress>& address) {
    if (!address) return false;
    if (address->name == object) return true;
    return std::any_of(address->indices.begin(), address->indices.end(),
                       [&](const MirExprPtr& index) {
                         return containsObjectExpr(index.get(), object);
                       });
  };
  if (hasAddress(stmt.address) || hasAddress(stmt.sourceAddress) ||
      hasAddress(stmt.coefficientAddress) ||
      containsObjectExpr(stmt.expr.get(), object) ||
      containsObjectExpr(stmt.secondaryExpr.get(), object) ||
      containsObjectExpr(stmt.condition.get(), object)) {
    return true;
  }
  for (const MirExprPtr& operand : stmt.operands) {
    if (containsObjectExpr(operand.get(), object)) return true;
  }
  if (stmt.thenStmt && containsObjectStmt(*stmt.thenStmt, object)) return true;
  if (stmt.elseStmt && containsObjectStmt(*stmt.elseStmt, object)) return true;
  if (stmt.body && containsObjectStmt(*stmt.body, object)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (containsObjectStmt(*child, object)) return true;
  }
  return false;
}

void collectAddressExprs(MirExpr* expr, const std::string& object,
                         std::vector<MirExpr*>& result, bool& invalid) {
  if (!expr || invalid) return;
  if (expr->address && expr->address->name == object) {
    if (expr->kind != MirExprKind::Address ||
        expr->address->indices.size() != 2) {
      invalid = true;
      return;
    }
    result.push_back(expr);
  }
  if (expr->address) {
    for (MirExprPtr& index : expr->address->indices) {
      collectAddressExprs(index.get(), object, result, invalid);
    }
  }
  for (MirExprPtr& operand : expr->operands) {
    collectAddressExprs(operand.get(), object, result, invalid);
  }
}

bool collectDemands(const MirModule& module, const SweepProof& proof,
                    std::vector<SliceDemand>& demands) {
  for (const MirFunction& function : module.functions) {
    if (&function == proof.function) continue;
    if (function.body && containsObjectStmt(*function.body, proof.object)) {
      return false;
    }
  }
  const auto& statements = proof.function->body->statements;
  for (std::size_t index = 0; index < statements.size(); ++index) {
    if (index == proof.fillIndex || index == proof.sweepIndex) continue;
    MirStmt& statement = *statements[index];
    if (index <= proof.sweepIndex) {
      if (containsObjectStmt(statement, proof.object)) return false;
      continue;
    }
    if (statement.kind == MirStmtKind::Eval && statement.expr &&
        statement.expr->kind == MirExprKind::Call &&
        statement.expr->callee == "putarray") {
      std::vector<MirExpr*> addresses;
      bool invalid = false;
      collectAddressExprs(statement.expr.get(), proof.object, addresses,
                          invalid);
      if (invalid) return false;
      for (MirExpr* address : addresses) {
        SliceDemand demand;
        demand.addressExpr = address;
        demand.plane = cloneMirExpr(*address->address->indices[0]);
        demand.row = cloneMirExpr(*address->address->indices[1]);
        demands.push_back(std::move(demand));
      }
      continue;
    }
    if (containsObjectStmt(statement, proof.object)) return false;
  }
  return !demands.empty();
}

std::string freshGlobalName(const MirModule& module,
                            const std::string& stem) {
  std::set<std::string> names;
  for (const MirDecl& global : module.globals) names.insert(global.name);
  std::string result = stem;
  for (std::size_t suffix = 0; names.count(result) != 0; ++suffix) {
    result = stem + "_" + std::to_string(suffix + 1);
  }
  return result;
}

void setLoopUpper(LoopView& loop, MirExprPtr upper) {
  loop.stmt->condition->operands[1] = std::move(upper);
  loop.stmt->metadata.erase("canonical");
  loop.stmt->metadata.erase("upper");
}

MirStmtPtr makeSnapshotFill(const SweepProof& proof,
                            const std::string& snapshot) {
  const SourceLocation loc = proof.sweep->loc;
  const std::string& induction = proof.sweepLoops[2].induction;
  auto result = block(loc);
  result->statements.push_back(makeScalarStore(
      loc, induction, Type::intType(), makeIntConst(loc, 0)));
  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, induction, Type::intType()),
      cloneMirExpr(*proof.fillLoops[2].upper));
  loop->body = block(loc);
  std::vector<MirExprPtr> index;
  index.push_back(makeScalarLoad(loc, induction, Type::intType()));
  loop->body->statements.push_back(arrayStore(
      loc, snapshot, std::move(index), cloneMirExpr(*proof.initialValue)));
  loop->body->statements.push_back(makeScalarStore(
      loc, induction, Type::intType(),
      makeBinaryExpr(loc, "+",
                     makeScalarLoad(loc, induction, Type::intType()),
                     makeIntConst(loc, 1))));
  result->statements.push_back(std::move(loop));
  return result;
}

MirStmtPtr makeSnapshotCopy(const SweepProof& proof,
                            const SliceDemand& demand,
                            const std::string& ring) {
  const SourceLocation loc = proof.sweep->loc;
  const std::string& outer = proof.sweepLoops[0].induction;
  const std::string& copy = proof.sweepLoops[2].induction;
  auto body = block(loc);
  body->statements.push_back(
      makeScalarStore(loc, copy, Type::intType(), makeIntConst(loc, 0)));
  auto loop = std::make_unique<MirStmt>();
  loop->kind = MirStmtKind::While;
  loop->loc = loc;
  loop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, copy, Type::intType()),
      cloneMirExpr(*proof.fillLoops[2].upper));
  loop->body = block(loc);
  std::vector<MirExprPtr> sourceIndices;
  sourceIndices.push_back(parityIndex(loc, outer, 0));
  sourceIndices.push_back(cloneMirExpr(*demand.row));
  sourceIndices.push_back(makeScalarLoad(loc, copy, Type::intType()));
  std::vector<MirExprPtr> destinationIndex;
  destinationIndex.push_back(makeScalarLoad(loc, copy, Type::intType()));
  loop->body->statements.push_back(arrayStore(
      loc, demand.snapshot, std::move(destinationIndex),
      arrayLoad(loc, ring, std::move(sourceIndices))));
  loop->body->statements.push_back(makeScalarStore(
      loc, copy, Type::intType(),
      makeBinaryExpr(loc, "+", makeScalarLoad(loc, copy, Type::intType()),
                     makeIntConst(loc, 1))));
  body->statements.push_back(std::move(loop));
  return conditional(
      loc,
      makeBinaryExpr(loc, "==",
                     makeScalarLoad(loc, outer, Type::intType()),
                     cloneMirExpr(*demand.plane)),
      std::move(body));
}

bool materialize(MirModule& module, SweepProof& proof,
                 std::vector<SliceDemand>& demands) {
  std::unordered_map<std::string, MirExprPtr> exits;
  exits[proof.sweepLoops[0].induction] =
      cloneMirExpr(*proof.sweepLoops[0].upper);
  exits[proof.sweepLoops[1].induction] =
      cloneMirExpr(*proof.sweepLoops[1].upper);
  for (SliceDemand& demand : demands) {
    demand.plane = substituteExpr(*demand.plane, exits);
    demand.row = substituteExpr(*demand.row, exits);
    if (exprHasSideEffects(*demand.plane) ||
        exprHasSideEffects(*demand.row)) {
      return false;
    }
  }

  MirExprPtr rewrittenSweep = cloneMirExpr(*proof.sweepStore->expr);
  const std::string ring =
      freshGlobalName(module, "__mc_observable_ring_" + proof.object);
  if (!rewriteSweepExpr(rewrittenSweep, proof, ring)) return false;
  MirStmt& outerBody = *proof.sweep->body;
  auto latch = std::find_if(
      outerBody.statements.begin(), outerBody.statements.end(),
      [&](const MirStmtPtr& statement) {
        return statement.get() == proof.sweepLoops[0].latch;
      });
  if (latch == outerBody.statements.end()) return false;

  MirDecl ringDecl;
  ringDecl.loc = proof.sweep->loc;
  ringDecl.name = ring;
  ringDecl.type = proof.objectType;
  ringDecl.type.dims[0] = 2;
  ringDecl.metadata["observable_storage"] = "two-plane-ring";
  module.globals.push_back(std::move(ringDecl));

  std::unordered_map<std::string, std::string> snapshots;
  for (SliceDemand& demand : demands) {
    const std::string key =
        exprSummary(*demand.plane) + ":" + exprSummary(*demand.row);
    auto existing = snapshots.find(key);
    if (existing != snapshots.end()) {
      demand.snapshot = existing->second;
      continue;
    }
    demand.snapshot = freshGlobalName(
        module, "__mc_observable_slice_" + proof.object + "_" +
                    std::to_string(snapshots.size()));
    snapshots[key] = demand.snapshot;
    MirDecl snapshot;
    snapshot.loc = proof.sweep->loc;
    snapshot.name = demand.snapshot;
    snapshot.type = Type::intType();
    snapshot.type.dims.push_back(proof.objectType.dims[2]);
    snapshot.metadata["observable_storage"] = "demanded-slice";
    module.globals.push_back(std::move(snapshot));
  }

  proof.sweepStore->expr = std::move(rewrittenSweep);
  proof.fillStore->address->name = ring;
  proof.sweepStore->address->name = ring;
  proof.sweepStore->address->indices[0] =
      parityIndex(proof.sweepStore->loc,
                  proof.sweepLoops[0].induction, 0);
  setLoopUpper(proof.fillLoops[0], makeIntConst(proof.fill->loc, 2));
  proof.fill->metadata["observable_storage"] = "ring-initialization";
  proof.sweep->metadata["observable_storage"] =
      "lexicographic-forward-sweep";

  auto& top = proof.function->body->statements;
  std::vector<MirStmtPtr> initialization;
  for (const auto& snapshot : snapshots) {
    initialization.push_back(makeSnapshotFill(proof, snapshot.second));
  }
  top.insert(top.begin() + static_cast<std::ptrdiff_t>(proof.fillIndex + 1),
             std::make_move_iterator(initialization.begin()),
             std::make_move_iterator(initialization.end()));
  proof.sweepIndex += initialization.size();

  std::vector<MirStmtPtr> copies;
  std::set<std::string> emitted;
  for (const SliceDemand& demand : demands) {
    if (emitted.insert(demand.snapshot).second) {
      copies.push_back(makeSnapshotCopy(proof, demand, ring));
    }
  }
  outerBody.statements.insert(
      latch, std::make_move_iterator(copies.begin()),
      std::make_move_iterator(copies.end()));

  for (SliceDemand& demand : demands) {
    demand.addressExpr->address->name = demand.snapshot;
    demand.addressExpr->address->indices.clear();
    demand.addressExpr->address->type = Type::intType();
    demand.addressExpr->address->type.dims.push_back(
        proof.objectType.dims[2]);
    demand.addressExpr->type = demand.addressExpr->address->type;
    demand.addressExpr->metadata["observable_storage"] = "snapshot-read";
  }

  module.globals.erase(
      std::remove_if(module.globals.begin(), module.globals.end(),
                     [&](const MirDecl& global) {
                       return global.name == proof.object;
                     }),
      module.globals.end());
  proof.function->metadata["observable_storage_contract"] =
      "constant-init-lexicographic-ring";
  return true;
}

class ObservableStorageContractPass final : public MirPass {
 public:
  std::string name() const override {
    return "observable-storage-contract";
  }

  bool run(MirModule& module) override {
    for (MirFunction& function : module.functions) {
      SweepProof proof;
      if (!findSweepProof(module, function, proof)) continue;
      std::vector<SliceDemand> demands;
      if (!collectDemands(module, proof, demands)) continue;
      return materialize(module, proof, demands);
    }
    return false;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ObservableStorageContractPass)

}  // namespace mc::mir_detail
