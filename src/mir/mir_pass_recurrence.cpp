#include "mir_pass_support.h"

namespace mc::mir_detail {

class RowRecurrenceInterchangePass final : public MirPass {
 public:
  std::string name() const override { return "row-recurrence-interchange"; }

  bool run(MirModule& module) override {
    const auto distinctPairs = computeDistinctArrayParameterPairs(module);
    std::set<std::string> globalArrays;
    for (const MirDecl& global : module.globals) {
      if (global.type.isArray()) globalArrays.insert(global.name);
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> concreteArrays = globalArrays;
      collectLocalArrayObjects(*function.body, concreteArrays);
      for (const ParameterInfo& parameter : function.params) {
        if (parameter.type.isArray()) concreteArrays.erase(parameter.name);
      }
      auto found = distinctPairs.find(function.name);
      static const std::set<std::string> noDistinctParameters;
      const std::set<std::string>& pairs =
          found == distinctPairs.end() ? noDistinctParameters : found->second;
      changed |=
          interchangeRowRecurrences(*function.body, pairs, concreteArrays);
    }
    return changed;
  }
};

MirExprPtr makeAddressLoad(std::unique_ptr<MirAddress> address) {
  auto load = std::make_unique<MirExpr>();
  load->kind = MirExprKind::Load;
  load->loc = address->loc;
  load->type = address->type;
  load->address = std::move(address);
  return load;
}

bool skipsMultiplicativeIdentity(const MirExpr* condition,
                                 const MirAddress& coefficient) {
  if (!condition || condition->kind != MirExprKind::Unary ||
      condition->op != "!" || condition->operands.size() != 1) {
    return false;
  }
  const MirExpr* equality = condition->operands[0].get();
  if (!equality || equality->kind != MirExprKind::Binary ||
      equality->op != "==" || equality->operands.size() != 2) {
    return false;
  }
  for (int side = 0; side < 2; ++side) {
    const MirExpr* loaded = equality->operands[side].get();
    const MirExpr* identity = equality->operands[1 - side].get();
    if (loaded && loaded->kind == MirExprKind::Load && loaded->address &&
        sameVectorAddress(*loaded->address, coefficient) &&
        identity && isScalarConst(*identity) && intValue(*identity) == 1) {
      return true;
    }
  }
  return false;
}

bool addAnnihilatorRecurrenceSkip(MirStmtPtr& stmt) {
  if (!stmt) return false;
  bool changed = false;
  changed |= addAnnihilatorRecurrenceSkip(stmt->thenStmt);
  changed |= addAnnihilatorRecurrenceSkip(stmt->elseStmt);
  changed |= addAnnihilatorRecurrenceSkip(stmt->body);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= addAnnihilatorRecurrenceSkip(child);
  }
  if (stmt->kind != MirStmtKind::While ||
      stmt->metadata["row_recurrence_interchange"] != "row_outer" ||
      stmt->metadata["annihilator_recurrence_skip"] == "true" ||
      !stmt->body || stmt->body->kind != MirStmtKind::Block ||
      stmt->body->statements.size() < 3) {
    return changed;
  }

  MirStmt& reductionInit = *stmt->body->statements[0];
  MirStmt& reductionLoop = *stmt->body->statements[1];
  if (reductionInit.kind != MirStmtKind::Store || !reductionInit.address ||
      !reductionInit.address->indices.empty() ||
      reductionLoop.kind != MirStmtKind::While || !reductionLoop.condition ||
      reductionLoop.condition->kind != MirExprKind::Binary ||
      reductionLoop.condition->op != "<" ||
      reductionLoop.condition->operands.size() != 2 ||
      reductionLoop.metadata["row_recurrence_interchange"] != "reduction_inner" ||
      !reductionLoop.body || reductionLoop.body->kind != MirStmtKind::Block ||
      reductionLoop.body->statements.size() != 2) {
    return changed;
  }
  const std::string reduction = reductionInit.address->name;
  if (!isLoadOf(reductionLoop.condition->operands[0].get(), reduction)) {
    return changed;
  }
  MirStmt& execute = *reductionLoop.body->statements[0];
  if (execute.kind != MirStmtKind::If || !execute.thenStmt ||
      execute.thenStmt->kind != MirStmtKind::Block ||
      execute.thenStmt->statements.size() != 2) {
    return changed;
  }
  MirStmt& vector = *execute.thenStmt->statements[1];
  if (vector.kind != MirStmtKind::VectorMulAdd || !vector.coefficientAddress ||
      vector.metadata.count("mode") != 0 ||
      !skipsMultiplicativeIdentity(execute.condition.get(),
                                   *vector.coefficientAddress)) {
    return changed;
  }

  SourceLocation loc = reductionLoop.loc;
  MirExprPtr upper = cloneMirExpr(*reductionLoop.condition->operands[1]);
  reductionInit.expr = makeBinaryExpr(
      loc, "-", cloneMirExpr(*upper), makeIntConst(loc, 1));

  auto scan = std::make_unique<MirStmt>();
  scan->kind = MirStmtKind::While;
  scan->loc = loc;
  scan->condition = makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, reduction, Type::intType()),
      makeIntConst(loc, 0));
  scan->body = std::make_unique<MirStmt>();
  scan->body->kind = MirStmtKind::Block;
  scan->body->loc = loc;

  auto found = std::make_unique<MirStmt>();
  found->kind = MirStmtKind::If;
  found->loc = loc;
  found->condition = makeBinaryExpr(
      loc, "==", makeAddressLoad(cloneMirAddress(*vector.coefficientAddress)),
      makeIntConst(loc, 0));
  found->thenStmt = std::make_unique<MirStmt>();
  found->thenStmt->kind = MirStmtKind::Break;
  found->thenStmt->loc = loc;
  scan->body->statements.push_back(std::move(found));
  scan->body->statements.push_back(makeScalarStore(
      loc, reduction, Type::intType(),
      makeBinaryExpr(loc, "-", makeScalarLoad(loc, reduction, Type::intType()),
                     makeIntConst(loc, 1))));
  scan->metadata["annihilator"] = "i32_zero";

  auto normalize = std::make_unique<MirStmt>();
  normalize->kind = MirStmtKind::If;
  normalize->loc = loc;
  normalize->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, reduction, Type::intType()),
      makeIntConst(loc, 0));
  normalize->thenStmt =
      makeScalarStore(loc, reduction, Type::intType(), makeIntConst(loc, 0));
  normalize->metadata["annihilator_fallback"] = "no_zero";

  stmt->body->statements.insert(stmt->body->statements.begin() + 1,
                                std::move(scan));
  stmt->body->statements.insert(stmt->body->statements.begin() + 2,
                                std::move(normalize));
  stmt->metadata["annihilator_recurrence_skip"] = "true";
  return true;
}

class AnnihilatorRecurrenceSkipPass final : public MirPass {
 public:
  std::string name() const override { return "annihilator-recurrence-skip"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= addAnnihilatorRecurrenceSkip(function.body);
    }
    return changed;
  }
};

bool propagateProvenVectorNoAlias(MirStmtPtr& stmt, bool proven) {
  if (!stmt) return false;
  proven |= stmt->metadata["row_recurrence_interchange"] ==
            "affine-row-partition-closed-world-v2";
  bool changed = false;
  if (proven && stmt->kind == MirStmtKind::VectorMulAdd &&
      stmt->metadata["alias_guard"] != "proven-noalias") {
    stmt->metadata["alias_guard"] = "proven-noalias";
    changed = true;
  }
  changed |= propagateProvenVectorNoAlias(stmt->thenStmt, proven);
  changed |= propagateProvenVectorNoAlias(stmt->elseStmt, proven);
  changed |= propagateProvenVectorNoAlias(stmt->body, proven);
  for (MirStmtPtr& child : stmt->statements) {
    changed |= propagateProvenVectorNoAlias(child, proven);
  }
  return changed;
}

class VectorNoAliasPropagationPass final : public MirPass {
 public:
  std::string name() const override { return "vector-noalias-propagation"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= propagateProvenVectorNoAlias(function.body, false);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(RowRecurrenceInterchangePass)
MC_DEFINE_MIR_PASS_FACTORY(AnnihilatorRecurrenceSkipPass)
MC_DEFINE_MIR_PASS_FACTORY(VectorNoAliasPropagationPass)

}  // namespace mc::mir_detail
