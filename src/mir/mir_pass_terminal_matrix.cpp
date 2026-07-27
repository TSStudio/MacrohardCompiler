#include "mir_pass_support.h"

#include <limits>

namespace mc::mir_detail {
namespace {

struct TerminalMatrixChain {
  MirStmt* producer = nullptr;
  MirStmt* vector = nullptr;
  MirStmt* rowMinimum = nullptr;
  MirStmt* axisNegation = nullptr;
  MirStmt* finalSum = nullptr;
  std::size_t producerIndex = 0;
  std::size_t rowMinimumIndex = 0;
  std::size_t axisNegationIndex = 0;
  std::size_t finalSumIndex = 0;
  std::string matrix;
  std::string row;
  std::string finalRow;
  std::string sum;
};

const MirStmt* singleStatement(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  if (stmt->kind != MirStmtKind::Block) return stmt;
  const MirStmt* result = nullptr;
  for (const MirStmtPtr& child : stmt->statements) {
    if (child->kind == MirStmtKind::Nop) continue;
    if (result) return nullptr;
    result = child.get();
  }
  return result;
}

bool sameLoopUpper(const MirStmt& lhs, const MirStmt& rhs) {
  return lhs.condition && rhs.condition &&
         lhs.condition->kind == MirExprKind::Binary &&
         rhs.condition->kind == MirExprKind::Binary &&
         lhs.condition->operands.size() == 2 &&
         rhs.condition->operands.size() == 2 &&
         sameVectorExpr(*lhs.condition->operands[1],
                        *rhs.condition->operands[1]);
}

bool directElement(const MirAddress* address, const std::string& matrix,
                   const std::string& row, const std::string& column) {
  return address && address->name == matrix && address->indices.size() == 2 &&
         isLoadOf(address->indices[0].get(), row) &&
         isLoadOf(address->indices[1].get(), column);
}

bool scalarIncrement(const MirStmt& stmt, const std::string& induction) {
  std::string step;
  return stmt.kind == MirStmtKind::Store &&
         isScalarAddressOf(stmt.address.get(), induction) &&
         matchStepExpr(stmt.expr.get(), induction, step) && step == "1";
}

bool findLoopLatch(const MirStmt& loop, const std::string& induction,
                   const MirStmt*& latch) {
  latch = nullptr;
  if (!loop.body || loop.body->kind != MirStmtKind::Block) return false;
  for (const MirStmtPtr& child : loop.body->statements) {
    if (!scalarIncrement(*child, induction)) continue;
    if (latch) return false;
    latch = child.get();
  }
  return latch != nullptr;
}

bool hasMatchingZeroInit(const MirStmt& block, std::size_t loopIndex,
                         const std::string& induction) {
  for (std::size_t index = loopIndex; index-- > 0;) {
    const MirStmt& candidate = *block.statements[index];
    if (candidate.kind == MirStmtKind::Nop ||
        candidate.kind == MirStmtKind::Local) {
      continue;
    }
    return scalarZeroDefinition(candidate, induction);
  }
  return false;
}

bool findInnerLoops(const MirStmt& outer, std::vector<const MirStmt*>& loops) {
  loops.clear();
  if (!outer.body || outer.body->kind != MirStmtKind::Block) return false;
  for (const MirStmtPtr& child : outer.body->statements) {
    if (child->kind == MirStmtKind::While) loops.push_back(child.get());
  }
  return !loops.empty();
}

const MirStmt* findPrecedingZero(const MirStmt& outer,
                                const MirStmt& inner,
                                const std::string& induction) {
  if (!outer.body || outer.body->kind != MirStmtKind::Block) return nullptr;
  std::size_t innerIndex = outer.body->statements.size();
  for (std::size_t index = 0; index < outer.body->statements.size(); ++index) {
    if (outer.body->statements[index].get() == &inner) {
      innerIndex = index;
      break;
    }
  }
  for (std::size_t index = innerIndex; index-- > 0;) {
    const MirStmt& candidate = *outer.body->statements[index];
    if (scalarZeroDefinition(candidate, induction)) return &candidate;
    if (candidate.kind == MirStmtKind::Nop ||
        (candidate.kind == MirStmtKind::Local &&
         candidate.local.name != induction &&
         (!candidate.local.init ||
          !initHasSideEffects(*candidate.local.init)))) {
      continue;
    }
    return nullptr;
  }
  return nullptr;
}

bool resolveI32Maximum(const MirModule& module, const MirExpr& expr) {
  if (isScalarConst(expr)) {
    return intValue(expr) == std::numeric_limits<std::int32_t>::max();
  }
  const std::string* name = scalarLoadName(&expr);
  if (!name) return false;
  for (const MirDecl& global : module.globals) {
    if (global.name != *name || !global.isConst || !global.init ||
        global.init->kind != MirInitKind::Expr || !global.init->expr ||
        !isScalarConst(*global.init->expr)) {
      continue;
    }
    return intValue(*global.init->expr) ==
           std::numeric_limits<std::int32_t>::max();
  }
  return false;
}

bool matchMinimumUpdate(const MirStmt& stmt, const std::string& matrix,
                        const std::string& row, const std::string& column,
                        const std::string& minimum) {
  if (stmt.kind != MirStmtKind::If || !stmt.condition || stmt.elseStmt ||
      stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->operands.size() != 2) {
    return false;
  }
  const MirExpr* element = nullptr;
  const MirExpr* current = nullptr;
  if (stmt.condition->op == "<") {
    element = stmt.condition->operands[0].get();
    current = stmt.condition->operands[1].get();
  } else if (stmt.condition->op == ">") {
    current = stmt.condition->operands[0].get();
    element = stmt.condition->operands[1].get();
  } else {
    return false;
  }
  if (!element || element->kind != MirExprKind::Load ||
      !directElement(element->address.get(), matrix, row, column) ||
      !isLoadOf(current, minimum)) {
    return false;
  }
  const MirStmt* update = singleStatement(stmt.thenStmt.get());
  return update && update->kind == MirStmtKind::Store &&
         isScalarAddressOf(update->address.get(), minimum) && update->expr &&
         update->expr->kind == MirExprKind::Load &&
         directElement(update->expr->address.get(), matrix, row, column);
}

bool matchMinimumLoop(const MirModule& module, const MirStmt& outer,
                      const std::string& matrix, const MirStmt& producer) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !sameLoopUpper(outer, producer)) {
    return false;
  }
  std::vector<const MirStmt*> loops;
  if (!findInnerLoops(outer, loops) || loops.size() != 2) return false;

  std::string reductionColumn;
  std::string broadcastColumn;
  if (!canonicalZeroBasedUnitLoop(*loops[0], reductionColumn) ||
      !canonicalZeroBasedUnitLoop(*loops[1], broadcastColumn) ||
      reductionColumn != broadcastColumn ||
      !sameLoopUpper(outer, *loops[0]) ||
      !sameLoopUpper(outer, *loops[1]) ||
      !findPrecedingZero(outer, *loops[0], reductionColumn) ||
      !findPrecedingZero(outer, *loops[1], broadcastColumn)) {
    return false;
  }

  const MirDecl* minimum = nullptr;
  for (const MirStmtPtr& child : outer.body->statements) {
    if (child->kind == MirStmtKind::Local && child->local.init &&
        child->local.init->kind == MirInitKind::Expr &&
        child->local.init->expr &&
        resolveI32Maximum(module, *child->local.init->expr)) {
      if (minimum) return false;
      minimum = &child->local;
    }
  }
  if (!minimum) return false;

  const MirStmt* reductionLatch = nullptr;
  const MirStmt* broadcastLatch = nullptr;
  if (!findLoopLatch(*loops[0], reductionColumn, reductionLatch) ||
      !findLoopLatch(*loops[1], broadcastColumn, broadcastLatch)) {
    return false;
  }
  bool sawMinimum = false;
  for (const MirStmtPtr& child : loops[0]->body->statements) {
    if (child.get() == reductionLatch || child->kind == MirStmtKind::Nop) continue;
    if (sawMinimum ||
        !matchMinimumUpdate(*child, matrix, row, reductionColumn,
                            minimum->name)) {
      return false;
    }
    sawMinimum = true;
  }
  bool sawBroadcast = false;
  for (const MirStmtPtr& child : loops[1]->body->statements) {
    if (child.get() == broadcastLatch || child->kind == MirStmtKind::Nop) continue;
    if (sawBroadcast || child->kind != MirStmtKind::Store ||
        !directElement(child->address.get(), matrix, row, broadcastColumn) ||
        !isLoadOf(child->expr.get(), minimum->name)) {
      return false;
    }
    sawBroadcast = true;
  }
  return sawMinimum && sawBroadcast;
}

bool matchInPlaceAxisNegation(const MirStmt& outer, const std::string& matrix,
                          const MirStmt& producer) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !sameLoopUpper(outer, producer)) {
    return false;
  }
  std::vector<const MirStmt*> loops;
  if (!findInnerLoops(outer, loops) || loops.size() != 1) return false;
  std::string column;
  if (!canonicalZeroBasedUnitLoop(*loops[0], column) ||
      !sameLoopUpper(outer, *loops[0]) ||
      !findPrecedingZero(outer, *loops[0], column)) {
    return false;
  }
  const MirStmt* latch = nullptr;
  if (!findLoopLatch(*loops[0], column, latch)) return false;
  bool sawStore = false;
  for (const MirStmtPtr& child : loops[0]->body->statements) {
    if (child.get() == latch || child->kind == MirStmtKind::Nop) continue;
    if (sawStore || child->kind != MirStmtKind::Store ||
        !directElement(child->address.get(), matrix, row, column) ||
        !child->expr || child->expr->kind != MirExprKind::Unary ||
        child->expr->op != "-" || child->expr->operands.size() != 1 ||
        child->expr->operands[0]->kind != MirExprKind::Load ||
        !directElement(child->expr->operands[0]->address.get(), matrix,
                       column, row)) {
      return false;
    }
    sawStore = true;
  }
  return sawStore;
}

bool matchSumReduction(const MirStmt& outer, const std::string& matrix,
                       const MirStmt& producer, std::string& sum,
                       std::string& finalRow) {
  std::string row;
  if (!canonicalZeroBasedUnitLoop(outer, row) ||
      !sameLoopUpper(outer, producer)) {
    return false;
  }
  std::vector<const MirStmt*> loops;
  if (!findInnerLoops(outer, loops) || loops.size() != 1) return false;
  std::string column;
  if (!canonicalZeroBasedUnitLoop(*loops[0], column) ||
      !sameLoopUpper(outer, *loops[0]) ||
      !findPrecedingZero(outer, *loops[0], column)) {
    return false;
  }
  const MirStmt* latch = nullptr;
  if (!findLoopLatch(*loops[0], column, latch)) return false;
  bool sawReduction = false;
  for (const MirStmtPtr& child : loops[0]->body->statements) {
    if (child.get() == latch || child->kind == MirStmtKind::Nop) continue;
    if (sawReduction || child->kind != MirStmtKind::Store || !child->address ||
        !child->address->indices.empty() || !child->expr ||
        child->expr->kind != MirExprKind::Binary || child->expr->op != "+" ||
        child->expr->operands.size() != 2) {
      return false;
    }
    const std::string candidate = child->address->name;
    const MirExpr* value = nullptr;
    if (isLoadOf(child->expr->operands[0].get(), candidate)) {
      value = child->expr->operands[1].get();
    } else if (isLoadOf(child->expr->operands[1].get(), candidate)) {
      value = child->expr->operands[0].get();
    }
    if (!value || value->kind != MirExprKind::Load ||
        !directElement(value->address.get(), matrix, row, column)) {
      return false;
    }
    sum = candidate;
    finalRow = row;
    sawReduction = true;
  }
  return sawReduction;
}

bool findProducer(MirStmt& block, TerminalMatrixChain& chain) {
  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    MirStmt& loop = *block.statements[index];
    std::string row;
    if (!canonicalZeroBasedUnitLoop(loop, row) ||
        !hasMatchingZeroInit(block, index, row)) {
      continue;
    }
    MirStmt* vector = nullptr;
    for (MirStmtPtr& child : loop.body->statements) {
      auto mode = child->metadata.find("mode");
      if (child->kind != MirStmtKind::VectorMulAdd ||
          mode == child->metadata.end() ||
          mode->second != "conditional-dot-row-i32") {
        continue;
      }
      if (vector) {
        vector = nullptr;
        break;
      }
      vector = child.get();
    }
    if (!vector || !vector->address || vector->address->indices.size() != 2 ||
        !isLoadOf(vector->address->indices[0].get(), row) ||
        !isIntegerConstant(vector->address->indices[1].get(), 0)) {
      continue;
    }
    chain.producer = &loop;
    chain.vector = vector;
    chain.producerIndex = index;
    chain.matrix = vector->address->name;
    chain.row = row;
    return true;
  }
  return false;
}

bool onlyChainObservesMatrix(const MirModule& module, const MirFunction& owner,
                             const TerminalMatrixChain& chain) {
  for (const MirFunction& function : module.functions) {
    if (!function.body) continue;
    if (&function != &owner) {
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*function.body, reads, writes);
      if (reads.count(chain.matrix) || writes.count(chain.matrix)) return false;
      continue;
    }
    for (std::size_t index = 0; index < function.body->statements.size(); ++index) {
      const MirStmt* statement = function.body->statements[index].get();
      if (statement == chain.producer || statement == chain.rowMinimum ||
          statement == chain.axisNegation || statement == chain.finalSum) {
        continue;
      }
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*statement, reads, writes);
      if (reads.count(chain.matrix) || writes.count(chain.matrix)) return false;
    }
  }
  return true;
}

bool findTerminalChain(MirModule& module, MirFunction& function,
                       TerminalMatrixChain& chain) {
  if (!function.body || function.body->kind != MirStmtKind::Block ||
      !findProducer(*function.body, chain)) {
    return false;
  }
  for (std::size_t index = chain.producerIndex + 1;
       index < function.body->statements.size(); ++index) {
    MirStmt& candidate = *function.body->statements[index];
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(candidate, reads, writes);
    if (!reads.count(chain.matrix) && !writes.count(chain.matrix)) continue;
    if (!chain.rowMinimum &&
        matchMinimumLoop(module, candidate, chain.matrix, *chain.producer)) {
      chain.rowMinimum = &candidate;
      chain.rowMinimumIndex = index;
      continue;
    }
    if (chain.rowMinimum && !chain.axisNegation &&
        matchInPlaceAxisNegation(candidate, chain.matrix, *chain.producer)) {
      chain.axisNegation = &candidate;
      chain.axisNegationIndex = index;
      continue;
    }
    if (chain.axisNegation && !chain.finalSum &&
        matchSumReduction(candidate, chain.matrix, *chain.producer,
                          chain.sum, chain.finalRow)) {
      chain.finalSum = &candidate;
      chain.finalSumIndex = index;
      continue;
    }
    return false;
  }
  if (!chain.rowMinimum || !chain.axisNegation || !chain.finalSum ||
      chain.sum.empty() || chain.finalRow.empty() ||
      !(chain.producerIndex < chain.rowMinimumIndex &&
        chain.rowMinimumIndex < chain.axisNegationIndex &&
        chain.axisNegationIndex < chain.finalSumIndex)) {
    return false;
  }
  return onlyChainObservesMatrix(module, function, chain);
}

std::string uniqueGlobalName(const MirModule& module,
                             const std::string& base) {
  std::set<std::string> names;
  for (const MirDecl& global : module.globals) names.insert(global.name);
  for (std::size_t suffix = 0;; ++suffix) {
    std::string candidate =
        suffix == 0 ? base : base + "_" + std::to_string(suffix);
    if (!names.count(candidate)) return candidate;
  }
}

MirExprPtr makeArrayLoad(SourceLocation loc, const MirDecl& array,
                         MirExprPtr index) {
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = array.name;
  address->type = Type::intType();
  address->indices.push_back(std::move(index));
  auto load = std::make_unique<MirExpr>();
  load->kind = MirExprKind::Load;
  load->loc = loc;
  load->type = Type::intType();
  load->address = std::move(address);
  return load;
}

bool materializeTerminalChain(MirModule& module, MirFunction& function,
                              TerminalMatrixChain& chain,
                              const Type& matrixType) {
  const MirStmt* latch = nullptr;
  if (!findLoopLatch(*chain.finalSum, chain.finalRow, latch)) return false;

  MirDecl minima;
  minima.loc = chain.vector->loc;
  minima.name =
      uniqueGlobalName(module, "__mc_terminal_row_min_" + function.name);
  minima.type = Type::intType();
  minima.type.dims.push_back(matrixType.dims[0]);
  minima.metadata["observable_storage"] = "terminal-row-summary";
  module.globals.push_back(std::move(minima));
  MirDecl& rowMinima = module.globals.back();

  chain.vector->address->name = rowMinima.name;
  chain.vector->address->type = Type::intType();
  chain.vector->address->indices.resize(1);
  chain.vector->metadata["mode"] = "conditional-dot-row-min-i32";
  chain.vector->metadata["terminal_aggregate"] = "signed-row-min";

  auto body = std::make_unique<MirStmt>();
  body->kind = MirStmtKind::Block;
  body->loc = chain.finalSum->loc;
  MirExprPtr updated = makeBinaryExpr(
      chain.finalSum->loc, "-",
      makeScalarLoad(chain.finalSum->loc, chain.sum, Type::intType()),
      makeArrayLoad(chain.finalSum->loc, rowMinima,
                    makeScalarLoad(chain.finalSum->loc, chain.finalRow,
                                   Type::intType())));
  body->statements.push_back(makeScalarStore(
      chain.finalSum->loc, chain.sum, Type::intType(), std::move(updated)));
  body->statements.push_back(cloneMirStmt(*latch));
  chain.finalSum->body = std::move(body);
  chain.finalSum->metadata["terminal_aggregate"] = "negative-row-min-sum";

  *chain.rowMinimum = MirStmt{};
  chain.rowMinimum->kind = MirStmtKind::Nop;
  *chain.axisNegation = MirStmt{};
  chain.axisNegation->kind = MirStmtKind::Nop;

  module.globals.erase(
      std::remove_if(module.globals.begin(), module.globals.end(),
                     [&](const MirDecl& global) {
                       return global.name == chain.matrix;
                     }),
      module.globals.end());
  function.metadata["terminal_matrix_aggregate"] =
      "broadcast-axis-negation-sum-to-row-min";
  return true;
}

bool optimizeFunction(MirModule& module, MirFunction& function) {
  if (!function.body || function.body->kind != MirStmtKind::Block) return false;
  MirStmtPtr original = cloneMirStmt(*function.body);

  std::unordered_map<std::string, Type> globalTypes;
  for (const MirDecl& global : module.globals) {
    if (global.type.dims.size() == 2) globalTypes[global.name] = global.type;
  }
  if (!vectorizeAxisSwapConditionalDots(*function.body, globalTypes, true)) {
    return false;
  }

  TerminalMatrixChain chain;
  if (!findTerminalChain(module, function, chain)) {
    function.body = std::move(original);
    return false;
  }
  auto matrix = globalTypes.find(chain.matrix);
  if (matrix == globalTypes.end() || matrix->second.dims.size() != 2 ||
      matrix->second.dims[0] == 0 || matrix->second.dims[1] == 0 ||
      matrix->second.dims[0] != matrix->second.dims[1]) {
    function.body = std::move(original);
    return false;
  }
  if (!materializeTerminalChain(module, function, chain, matrix->second)) {
    function.body = std::move(original);
    return false;
  }
  return true;
}

class TerminalMatrixAggregatePass final : public MirPass {
 public:
  std::string name() const override { return "terminal-matrix-aggregate"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= optimizeFunction(module, function);
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(TerminalMatrixAggregatePass)

}  // namespace mc::mir_detail
