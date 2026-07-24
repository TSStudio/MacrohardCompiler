#include "mir_pass_support.h"

namespace mc::mir_detail {

bool partiallyUnrollStmt(MirStmt& stmt);

bool partiallyUnrollChildren(MirStmt& stmt) {
  bool changed = false;
  if (stmt.thenStmt) changed |= partiallyUnrollStmt(*stmt.thenStmt);
  if (stmt.elseStmt) changed |= partiallyUnrollStmt(*stmt.elseStmt);
  if (stmt.body) changed |= partiallyUnrollStmt(*stmt.body);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= partiallyUnrollStmt(*child);
  }
  return changed;
}

bool exprContainsIntegerDivision(const MirExpr* expr) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
      expr->type.scalar == ScalarKind::Int) {
    return true;
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprContainsIntegerDivision(index.get())) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprContainsIntegerDivision(operand.get())) return true;
  }
  return false;
}

bool stmtContainsIntegerDivision(const MirStmt& stmt) {
  if (exprContainsIntegerDivision(stmt.expr.get()) ||
      exprContainsIntegerDivision(stmt.secondaryExpr.get()) ||
      exprContainsIntegerDivision(stmt.condition.get())) {
    return true;
  }
  if (stmt.local.init && stmt.local.init->expr &&
      exprContainsIntegerDivision(stmt.local.init->expr.get())) {
    return true;
  }
  if (stmt.thenStmt && stmtContainsIntegerDivision(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsIntegerDivision(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsIntegerDivision(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsIntegerDivision(*child)) return true;
  }
  return false;
}

bool exprContainsRuntimeIntegerDivision(const MirExpr* expr) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Binary && expr->op == "/" &&
      expr->type.scalar == ScalarKind::Int && expr->operands.size() == 2 &&
      !isScalarConst(*expr->operands[1])) {
    return true;
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprContainsRuntimeIntegerDivision(index.get())) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprContainsRuntimeIntegerDivision(operand.get())) return true;
  }
  return false;
}

bool stmtContainsRuntimeIntegerDivision(const MirStmt& stmt) {
  if (exprContainsRuntimeIntegerDivision(stmt.expr.get()) ||
      exprContainsRuntimeIntegerDivision(stmt.secondaryExpr.get()) ||
      exprContainsRuntimeIntegerDivision(stmt.condition.get())) {
    return true;
  }
  if (stmt.local.init && stmt.local.init->expr &&
      exprContainsRuntimeIntegerDivision(stmt.local.init->expr.get())) {
    return true;
  }
  if (stmt.thenStmt && stmtContainsRuntimeIntegerDivision(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsRuntimeIntegerDivision(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsRuntimeIntegerDivision(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsRuntimeIntegerDivision(*child)) return true;
  }
  return false;
}

bool stmtContainsLoop(const MirStmt& stmt) {
  if (stmt.kind == MirStmtKind::While) return true;
  if (stmt.thenStmt && stmtContainsLoop(*stmt.thenStmt)) return true;
  if (stmt.elseStmt && stmtContainsLoop(*stmt.elseStmt)) return true;
  if (stmt.body && stmtContainsLoop(*stmt.body)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (stmtContainsLoop(*child)) return true;
  }
  return false;
}

bool tryMainTailUnrollDivisionLoop(MirStmt& stmt) {
  if (stmtContainsLoop(*stmt.body) || !stmtContainsIntegerDivision(*stmt.body) ||
      stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
      !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
    return false;
  }
  const std::string induction = stmt.metadata["induction"];
  if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;
  std::int64_t lower = 0;
  if (!parseExactInt(stmt.metadata["lower"], lower) || lower < 0) return false;

  auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
  MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
  MirStmtPtr first = std::move(mainLoop->body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  third->metadata["partial_unroll_iteration"] = "2";
  fourth->metadata["partial_unroll_iteration"] = "3";
  mainLoop->body = std::make_unique<MirStmt>();
  mainLoop->body->kind = MirStmtKind::Block;
  mainLoop->body->loc = mainLoop->loc;
  mainLoop->body->statements.push_back(std::move(first));
  mainLoop->body->statements.push_back(std::move(second));
  mainLoop->body->statements.push_back(std::move(third));
  mainLoop->body->statements.push_back(std::move(fourth));

  MirExprPtr originalCondition = cloneMirExpr(*mainLoop->condition);
  MirExprPtr remaining = makeBinaryExpr(
      mainLoop->loc, "-", cloneMirExpr(*mainLoop->condition->operands[1]),
      makeScalarLoad(mainLoop->loc, induction, Type::intType()));
  MirExprPtr fourAvailable = makeBinaryExpr(
      mainLoop->loc, ">=", std::move(remaining), makeIntConst(mainLoop->loc, 4));
  mainLoop->condition = makeBinaryExpr(mainLoop->loc, "&&", std::move(originalCondition),
                                       std::move(fourAvailable));
  mainLoop->metadata["partial_unroll"] = "4-division-main";
  tailLoop->metadata["partial_unroll"] = "4-division-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = mainLoop->loc;
  replacement.metadata["partial_unroll"] = "4-division-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tailLoop));
  stmt = std::move(replacement);
  return true;
}

MirStmtPtr makePartialUnrollGuard(const MirStmt& loop) {
  auto inverted = std::make_unique<MirExpr>();
  inverted->kind = MirExprKind::Unary;
  inverted->loc = loop.condition->loc;
  inverted->type = Type::intType();
  inverted->op = "!";
  inverted->operands.push_back(cloneMirExpr(*loop.condition));

  auto stop = std::make_unique<MirStmt>();
  stop->kind = MirStmtKind::Break;
  stop->loc = loop.loc;
  auto guard = std::make_unique<MirStmt>();
  guard->kind = MirStmtKind::If;
  guard->loc = loop.loc;
  guard->condition = std::move(inverted);
  guard->thenStmt = std::move(stop);
  guard->metadata["partial_unroll_guard"] = "true";
  return guard;
}

void countInductionIndexedLoads(const MirExpr* expr, const std::string& induction,
                                std::size_t& count) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address &&
      !expr->address->indices.empty()) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprReadsName(index.get(), induction)) {
        ++count;
        break;
      }
    }
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      countInductionIndexedLoads(index.get(), induction, count);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    countInductionIndexedLoads(operand.get(), induction, count);
  }
}

bool analyzeOrderedRecurrenceBody(const MirStmt& stmt, const std::string& induction,
                                  std::size_t& indexedLoads) {
  if ((stmt.kind == MirStmtKind::Store && stmt.address &&
       !stmt.address->indices.empty()) ||
      stmt.kind == MirStmtKind::VectorMulAdd || stmt.kind == MirStmtKind::VectorFill ||
      stmt.kind == MirStmtKind::VectorAxpy || stmt.kind == MirStmtKind::VectorDivAdd ||
      stmt.kind == MirStmtKind::ParallelFor) {
    return false;
  }
  if (stmt.local.init && stmt.local.init->expr) {
    countInductionIndexedLoads(stmt.local.init->expr.get(), induction, indexedLoads);
  }
  countInductionIndexedLoads(stmt.expr.get(), induction, indexedLoads);
  countInductionIndexedLoads(stmt.secondaryExpr.get(), induction, indexedLoads);
  countInductionIndexedLoads(stmt.condition.get(), induction, indexedLoads);
  for (const MirExprPtr& operand : stmt.operands) {
    countInductionIndexedLoads(operand.get(), induction, indexedLoads);
  }
  if (stmt.thenStmt &&
      !analyzeOrderedRecurrenceBody(*stmt.thenStmt, induction, indexedLoads)) {
    return false;
  }
  if (stmt.elseStmt &&
      !analyzeOrderedRecurrenceBody(*stmt.elseStmt, induction, indexedLoads)) {
    return false;
  }
  if (stmt.body && !analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!analyzeOrderedRecurrenceBody(*child, induction, indexedLoads)) return false;
  }
  return true;
}

bool hasConditionalReplacementStore(const MirStmt& stmt, const std::string& accumulator,
                                    bool conditionReadsAccumulator) {
  if (stmt.kind == MirStmtKind::Store &&
      isScalarAddressOf(stmt.address.get(), accumulator)) {
    return conditionReadsAccumulator && stmt.expr &&
           !exprReadsName(stmt.expr.get(), accumulator);
  }
  bool found = false;
  if (stmt.kind == MirStmtKind::If && stmt.condition) {
    conditionReadsAccumulator |= exprReadsName(stmt.condition.get(), accumulator);
  }
  if (stmt.thenStmt) {
    found |= hasConditionalReplacementStore(*stmt.thenStmt, accumulator,
                                            conditionReadsAccumulator);
  }
  if (stmt.elseStmt) {
    found |= hasConditionalReplacementStore(*stmt.elseStmt, accumulator,
                                            conditionReadsAccumulator);
  }
  if (stmt.body) {
    found |= hasConditionalReplacementStore(*stmt.body, accumulator,
                                            conditionReadsAccumulator);
  }
  for (const MirStmtPtr& child : stmt.statements) {
    found |= hasConditionalReplacementStore(*child, accumulator,
                                            conditionReadsAccumulator);
  }
  return found;
}

bool tryMainTailUnrollOrderedRecurrenceLoop(
    MirStmt& stmt, const std::set<std::string>& promotedMemoryCells) {
  if (stmt.metadata["bound_op"] != "<" || stmt.metadata["step"] != "1" ||
      !stmt.condition || stmt.condition->kind != MirExprKind::Binary ||
      stmt.condition->op != "<" || stmt.condition->operands.size() != 2) {
    return false;
  }
  const std::string induction = stmt.metadata["induction"];
  if (!isLoadOf(stmt.condition->operands[0].get(), induction)) return false;

  std::set<std::string> reads;
  std::set<std::string> writes;
  collectStmtReadsWrites(*stmt.body, reads, writes);
  writes.erase(induction);
  if (writes.size() != 1 || reads.find(*writes.begin()) == reads.end() ||
      promotedMemoryCells.find(*writes.begin()) == promotedMemoryCells.end() ||
      scalarStoreCount(*stmt.body, *writes.begin()) != 1 ||
      !hasConditionalReplacementStore(*stmt.body, *writes.begin(), false)) {
    return false;
  }

  std::size_t indexedLoads = 0;
  if (!analyzeOrderedRecurrenceBody(*stmt.body, induction, indexedLoads) ||
      indexedLoads < 2) {
    return false;
  }

  auto mainLoop = std::make_unique<MirStmt>(std::move(stmt));
  MirStmtPtr tailLoop = cloneMirStmt(*mainLoop);
  MirStmtPtr first = std::move(mainLoop->body);
  MirStmtPtr second = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  mainLoop->body = std::make_unique<MirStmt>();
  mainLoop->body->kind = MirStmtKind::Block;
  mainLoop->body->loc = mainLoop->loc;
  mainLoop->body->statements.push_back(std::move(first));
  mainLoop->body->statements.push_back(std::move(second));

  MirExprPtr originalCondition = cloneMirExpr(*mainLoop->condition);
  MirExprPtr nextInduction = makeBinaryExpr(
      mainLoop->loc, "+", makeScalarLoad(mainLoop->loc, induction, Type::intType()),
      makeIntConst(mainLoop->loc, 1));
  MirExprPtr nextAvailable =
      makeBinaryExpr(mainLoop->loc, "<", std::move(nextInduction),
                     cloneMirExpr(*mainLoop->condition->operands[1]));
  mainLoop->condition = makeBinaryExpr(mainLoop->loc, "&&", std::move(originalCondition),
                                       std::move(nextAvailable));
  mainLoop->metadata["partial_unroll"] = "2-ordered-recurrence-main";
  tailLoop->metadata["partial_unroll"] = "2-ordered-recurrence-tail";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = mainLoop->loc;
  replacement.metadata["partial_unroll"] = "2-ordered-recurrence-main-tail";
  replacement.statements.push_back(std::move(mainLoop));
  replacement.statements.push_back(std::move(tailLoop));
  stmt = std::move(replacement);
  return true;
}

bool tryGuardedPartialUnrollDivisionLoop(MirStmt& stmt) {
  if (stmtContainsLoop(*stmt.body) || !stmtContainsIntegerDivision(*stmt.body) ||
      (stmt.metadata["canonical"] == "true" && stmt.metadata["step"] != "1")) {
    return false;
  }
  MirStmtPtr first = std::move(stmt.body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["partial_unroll_iteration"] = "0";
  second->metadata["partial_unroll_iteration"] = "1";
  third->metadata["partial_unroll_iteration"] = "2";
  fourth->metadata["partial_unroll_iteration"] = "3";
  stmt.body = std::make_unique<MirStmt>();
  stmt.body->kind = MirStmtKind::Block;
  stmt.body->loc = stmt.loc;
  stmt.body->statements.push_back(std::move(first));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(second));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(third));
  stmt.body->statements.push_back(makePartialUnrollGuard(stmt));
  stmt.body->statements.push_back(std::move(fourth));
  stmt.metadata["partial_unroll"] = "4-division";
  return true;
}

void collectPromotedMemoryCellLocals(const MirStmt& stmt,
                                     std::set<std::string>& promotedMemoryCells) {
  if (stmt.kind == MirStmtKind::Local &&
      stmt.local.metadata.find("promoted_memory_cell") != stmt.local.metadata.end()) {
    promotedMemoryCells.insert(stmt.local.name);
  }
  if (stmt.thenStmt) collectPromotedMemoryCellLocals(*stmt.thenStmt, promotedMemoryCells);
  if (stmt.elseStmt) collectPromotedMemoryCellLocals(*stmt.elseStmt, promotedMemoryCells);
  if (stmt.body) collectPromotedMemoryCellLocals(*stmt.body, promotedMemoryCells);
  for (const MirStmtPtr& child : stmt.statements) {
    collectPromotedMemoryCellLocals(*child, promotedMemoryCells);
  }
}

bool unrollOrderedRecurrenceStmt(MirStmt& stmt,
                                 const std::set<std::string>& promotedMemoryCells) {
  bool changed = false;
  if (stmt.thenStmt) {
    changed |= unrollOrderedRecurrenceStmt(*stmt.thenStmt, promotedMemoryCells);
  }
  if (stmt.elseStmt) {
    changed |= unrollOrderedRecurrenceStmt(*stmt.elseStmt, promotedMemoryCells);
  }
  if (stmt.body) changed |= unrollOrderedRecurrenceStmt(*stmt.body, promotedMemoryCells);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= unrollOrderedRecurrenceStmt(*child, promotedMemoryCells);
  }
  if (stmt.kind != MirStmtKind::While || !stmt.body ||
      stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
      !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
      stmtHasCall(*stmt.body) || stmtContainsLoop(*stmt.body) ||
      statementCost(*stmt.body) > 32) {
    return changed;
  }
  const std::string induction = stmt.metadata["induction"];
  if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 ||
      !stmt.condition || exprHasSideEffects(*stmt.condition) ||
      stmtContainsIntegerDivision(*stmt.body)) {
    return changed;
  }
  return tryMainTailUnrollOrderedRecurrenceLoop(stmt, promotedMemoryCells) || changed;
}

class OrderedRecurrenceUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "ordered-recurrence-unroll"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (!function.body) continue;
      std::set<std::string> promotedMemoryCells;
      collectPromotedMemoryCellLocals(*function.body, promotedMemoryCells);
      changed |= unrollOrderedRecurrenceStmt(*function.body, promotedMemoryCells);
    }
    return changed;
  }
};

bool partiallyUnrollStmt(MirStmt& stmt) {
  bool changed = partiallyUnrollChildren(stmt);
  if (stmt.kind != MirStmtKind::While || !stmt.body ||
      stmt.body->kind != MirStmtKind::Block || stmt.metadata["canonical"] != "true" ||
      !stmt.metadata["partial_unroll"].empty() || stmtHasBreakOrContinue(*stmt.body) ||
      stmtHasCall(*stmt.body) || statementCost(*stmt.body) > 96) {
    return changed;
  }
  const std::string induction = stmt.metadata["induction"];
  if (induction.empty() || scalarStoreCount(*stmt.body, induction) != 1 || !stmt.condition ||
      exprHasSideEffects(*stmt.condition)) {
    return changed;
  }
  if (stmtContainsRuntimeIntegerDivision(*stmt.body)) {
    return tryMainTailUnrollDivisionLoop(stmt) || changed;
  }
  if (stmtContainsIntegerDivision(*stmt.body)) {
    return tryGuardedPartialUnrollDivisionLoop(stmt) || changed;
  }
  return changed;
}

class PartialUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "partial-unroll"; }
  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= partiallyUnrollStmt(*function.body);
    }
    return changed;
  }
};

void substituteScalarExpressions(
    MirStmt& stmt, const std::unordered_map<std::string, MirExprPtr>& replacements) {
  if (stmt.local.init && stmt.local.init->expr) {
    stmt.local.init->expr = substituteExpr(*stmt.local.init->expr, replacements);
  }
  if (stmt.address) {
    for (MirExprPtr& index : stmt.address->indices) {
      index = substituteExpr(*index, replacements);
    }
  }
  if (stmt.expr) stmt.expr = substituteExpr(*stmt.expr, replacements);
  if (stmt.secondaryExpr) {
    stmt.secondaryExpr = substituteExpr(*stmt.secondaryExpr, replacements);
  }
  if (stmt.condition) stmt.condition = substituteExpr(*stmt.condition, replacements);
  if (stmt.thenStmt) substituteScalarExpressions(*stmt.thenStmt, replacements);
  if (stmt.elseStmt) substituteScalarExpressions(*stmt.elseStmt, replacements);
  if (stmt.body) substituteScalarExpressions(*stmt.body, replacements);
  for (MirStmtPtr& child : stmt.statements) {
    substituteScalarExpressions(*child, replacements);
  }
}


MC_DEFINE_MIR_PASS_FACTORY(OrderedRecurrenceUnrollPass)
MC_DEFINE_MIR_PASS_FACTORY(PartialUnrollPass)

}  // namespace mc::mir_detail
