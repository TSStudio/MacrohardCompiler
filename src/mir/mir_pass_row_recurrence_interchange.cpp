#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

struct CanonicalLoop {
  std::string induction;
  std::int64_t lower = 0;
  const MirExpr* upper = nullptr;
};

struct RowRecurrenceMatch {
  CanonicalLoop reductionLoop;
  CanonicalLoop rowLoop;
  const MirStmt* rowInit = nullptr;
  const MirStmt* rowLoopStmt = nullptr;
  const MirStmt* reductionLatch = nullptr;
  const MirStmt* rowLatch = nullptr;
  const MirStmt* vectorInit = nullptr;
  const MirStmt* vector = nullptr;
  const MirExpr* guard = nullptr;
  bool negateGuard = false;
};

bool canonicalConstantLowerLoop(const MirStmt& loop, CanonicalLoop& result) {
  auto canonical = loop.metadata.find("canonical");
  auto boundOp = loop.metadata.find("bound_op");
  auto step = loop.metadata.find("step");
  auto lower = loop.metadata.find("lower");
  auto induction = loop.metadata.find("induction");
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block || !loop.condition ||
      loop.condition->kind != MirExprKind::Binary ||
      loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
      canonical == loop.metadata.end() || canonical->second != "true" ||
      boundOp == loop.metadata.end() || boundOp->second != "<" ||
      step == loop.metadata.end() || step->second != "1" ||
      lower == loop.metadata.end() || induction == loop.metadata.end() ||
      !parseExactInt(lower->second, result.lower)) {
    return false;
  }
  result.induction = induction->second;
  result.upper = loop.condition->operands[1].get();
  return !result.induction.empty() &&
         isLoadOf(loop.condition->operands[0].get(), result.induction) &&
         !exprReadsName(result.upper, result.induction) &&
         !exprHasSideEffects(*result.upper);
}

const MirExpr* scalarDefinition(const MirStmt& stmt,
                                const std::string& name) {
  if (stmt.kind == MirStmtKind::Store &&
      isScalarAddressOf(stmt.address.get(), name) && stmt.expr) {
    return stmt.expr.get();
  }
  if (stmt.kind == MirStmtKind::Local && stmt.local.name == name &&
      stmt.local.type.isScalar() && stmt.local.init &&
      stmt.local.init->kind == MirInitKind::Expr &&
      stmt.local.init->expr) {
    return stmt.local.init->expr.get();
  }
  return nullptr;
}

bool initializesLoop(const MirStmt& stmt, const CanonicalLoop& loop) {
  const MirExpr* value = scalarDefinition(stmt, loop.induction);
  return value && isScalarConst(*value) && intValue(*value) == loop.lower;
}

bool isUnitLatch(const MirStmt& stmt, const std::string& induction) {
  if (stmt.kind != MirStmtKind::Store ||
      !isScalarAddressOf(stmt.address.get(), induction) || !stmt.expr) {
    return false;
  }
  std::string step;
  return matchStepExpr(stmt.expr.get(), induction, step) && step == "1";
}

bool sameUnitLatch(const MirStmt& lhs, const MirStmt& rhs,
                   const std::string& induction) {
  return isUnitLatch(lhs, induction) && isUnitLatch(rhs, induction) &&
         lhs.expr && rhs.expr && sameVectorExpr(*lhs.expr, *rhs.expr);
}

bool ignoredStatement(const MirStmt& stmt) {
  return stmt.kind == MirStmtKind::Nop;
}

bool exprHasIndexedLoad(const MirExpr* expr) {
  if (!expr) return false;
  if (expr->kind == MirExprKind::Load && expr->address &&
      !expr->address->indices.empty()) {
    return true;
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      if (exprHasIndexedLoad(index.get())) return true;
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    if (exprHasIndexedLoad(operand.get())) return true;
  }
  return false;
}

void collectIndexedLoads(const MirExpr* expr,
                         std::vector<const MirAddress*>& loads) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load && expr->address &&
      !expr->address->indices.empty()) {
    loads.push_back(expr->address.get());
  }
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectIndexedLoads(index.get(), loads);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectIndexedLoads(operand.get(), loads);
  }
}

bool addressReadsName(const MirAddress& address, const std::string& name) {
  for (const MirExprPtr& index : address.indices) {
    if (exprReadsName(index.get(), name)) return true;
  }
  return false;
}

bool addressPartitionedBy(const MirAddress& address, const std::string& row,
                          const std::string& reduction) {
  bool partitioned = false;
  for (const MirExprPtr& index : address.indices) {
    if (exprReadsName(index.get(), reduction)) return false;
    std::int64_t coefficient = 0;
    std::int64_t offset = 0;
    if (affineInductionIndex(*index, row, coefficient, offset) &&
        coefficient != 0) {
      partitioned = true;
    }
  }
  return partitioned;
}

bool rootsProvenDistinct(const std::string& lhs, const std::string& rhs,
                         const std::set<std::string>& distinctPairs,
                         const std::set<std::string>& concreteArrays) {
  if (lhs == rhs) return false;
  if (concreteArrays.count(lhs) != 0 &&
      concreteArrays.count(rhs) != 0) {
    return true;
  }
  return distinctPairs.count(parallelAliasPair(lhs, rhs)) != 0;
}

bool vectorDependenceProven(
    const MirStmt& vector, const CanonicalLoop& row,
    const CanonicalLoop& reduction,
    const std::set<std::string>& distinctPairs,
    const std::set<std::string>& concreteArrays) {
  if (vector.kind != MirStmtKind::VectorMulAdd || !vector.address ||
      !vector.sourceAddress || !vector.coefficientAddress || !vector.expr ||
      addressHasSideEffects(*vector.address) ||
      addressHasSideEffects(*vector.sourceAddress) ||
      addressHasSideEffects(*vector.coefficientAddress) ||
      exprHasSideEffects(*vector.expr) ||
      exprHasIndexedLoad(vector.expr.get()) ||
      exprReadsName(vector.expr.get(), row.induction) ||
      exprReadsName(vector.expr.get(), reduction.induction) ||
      !addressPartitionedBy(*vector.address, row.induction,
                            reduction.induction) ||
      addressReadsName(*vector.sourceAddress, row.induction)) {
    return false;
  }

  const std::string& destination = vector.address->name;
  const std::string& source = vector.sourceAddress->name;
  const std::string& coefficient = vector.coefficientAddress->name;
  return rootsProvenDistinct(destination, source, distinctPairs,
                             concreteArrays) &&
         rootsProvenDistinct(destination, coefficient, distinctPairs,
                             concreteArrays);
}

bool matchVectorPayload(const MirStmt& block, const MirStmt*& init,
                        const MirStmt*& vector) {
  if (block.kind != MirStmtKind::Block) return false;
  std::size_t vectorIndex = block.statements.size();
  std::size_t initIndex = block.statements.size();
  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    const MirStmtPtr& statement = block.statements[index];
    if (statement->kind == MirStmtKind::VectorMulAdd) {
      if (vector) return false;
      vector = statement.get();
      vectorIndex = index;
    }
  }
  if (!vector) return false;
  auto inductionMetadata = vector->metadata.find("induction");
  if (inductionMetadata == vector->metadata.end() ||
      inductionMetadata->second.empty()) {
    return false;
  }
  const std::string& induction = inductionMetadata->second;
  for (std::size_t index = 0; index < block.statements.size(); ++index) {
    const MirStmtPtr& statement = block.statements[index];
    if (scalarDefinition(*statement, induction)) {
      if (init) return false;
      init = statement.get();
      initIndex = index;
      continue;
    }
    if (statement.get() == vector || ignoredStatement(*statement)) continue;
    return false;
  }
  return init && initIndex < vectorIndex &&
         scalarZeroDefinition(*init, induction);
}

bool matchSkipGuard(const MirStmt& statement, const MirStmt& rowLatch,
                    const std::string& row) {
  if (statement.kind != MirStmtKind::If || !statement.condition ||
      !statement.thenStmt || statement.elseStmt ||
      statement.thenStmt->kind != MirStmtKind::Block ||
      exprHasSideEffects(*statement.condition)) {
    return false;
  }
  bool sawLatch = false;
  bool sawContinue = false;
  for (const MirStmtPtr& child : statement.thenStmt->statements) {
    if (sameUnitLatch(*child, rowLatch, row)) {
      if (sawLatch || sawContinue) return false;
      sawLatch = true;
      continue;
    }
    if (child->kind == MirStmtKind::Continue) {
      if (!sawLatch || sawContinue) return false;
      sawContinue = true;
      continue;
    }
    if (!ignoredStatement(*child)) return false;
  }
  return sawLatch && sawContinue;
}

bool sameRowSlice(const MirAddress& load, const MirAddress& destination,
                  const std::string& row,
                  const std::string& reduction) {
  if (load.indices.size() != destination.indices.size() ||
      addressReadsName(load, reduction)) {
    return false;
  }
  for (std::size_t dimension = 0; dimension < destination.indices.size();
       ++dimension) {
    std::int64_t coefficient = 0;
    std::int64_t offset = 0;
    if (affineInductionIndex(*destination.indices[dimension], row,
                             coefficient, offset) &&
        coefficient != 0 &&
        sameVectorExpr(*load.indices[dimension],
                       *destination.indices[dimension])) {
      return true;
    }
  }
  return false;
}

bool guardMemoryProven(const MirExpr* guard, const MirStmt& vector,
                       const std::string& row,
                       const std::string& reduction) {
  if (!guard) return true;
  std::vector<const MirAddress*> loads;
  collectIndexedLoads(guard, loads);
  for (const MirAddress* load : loads) {
    if (load->name == vector.sourceAddress->name ||
        load->name == vector.coefficientAddress->name) {
      continue;
    }
    if (load->name == vector.address->name &&
        sameRowSlice(*load, *vector.address, row, reduction)) {
      continue;
    }
    return false;
  }
  return true;
}

bool findInnerRoles(const MirStmt& inner, RowRecurrenceMatch& match) {
  const std::vector<MirStmtPtr>& statements = inner.body->statements;
  std::size_t latchIndex = statements.size();
  for (std::size_t index = 0; index < statements.size(); ++index) {
    if (!isUnitLatch(*statements[index], match.rowLoop.induction)) continue;
    if (match.rowLatch) return false;
    match.rowLatch = statements[index].get();
    latchIndex = index;
  }
  if (!match.rowLatch) return false;

  const MirStmt* skip = nullptr;
  const MirStmt* positive = nullptr;
  std::size_t payloadIndex = statements.size();
  std::size_t initIndex = statements.size();
  std::size_t skipIndex = statements.size();
  for (std::size_t index = 0; index < statements.size(); ++index) {
    const MirStmt& statement = *statements[index];
    if (&statement == match.rowLatch || ignoredStatement(statement)) continue;
    if (statement.kind == MirStmtKind::If &&
        matchSkipGuard(statement, *match.rowLatch,
                       match.rowLoop.induction)) {
      if (skip) return false;
      skip = &statement;
      skipIndex = index;
      continue;
    }
    if (statement.kind == MirStmtKind::If && statement.condition &&
        statement.thenStmt && !statement.elseStmt &&
        !exprHasSideEffects(*statement.condition)) {
      const MirStmt* init = nullptr;
      const MirStmt* vector = nullptr;
      if (matchVectorPayload(*statement.thenStmt, init, vector)) {
        if (positive || match.vector) return false;
        positive = &statement;
        match.vectorInit = init;
        match.vector = vector;
        payloadIndex = index;
        initIndex = index;
        continue;
      }
    }
    if (statement.kind == MirStmtKind::VectorMulAdd) {
      if (match.vector || positive) return false;
      match.vector = &statement;
      payloadIndex = index;
      continue;
    }
  }

  if (!match.vector) return false;
  if (!positive) {
    auto inductionMetadata = match.vector->metadata.find("induction");
    if (inductionMetadata == match.vector->metadata.end() ||
        inductionMetadata->second.empty()) {
      return false;
    }
    const std::string& induction = inductionMetadata->second;
    for (std::size_t index = 0; index < statements.size(); ++index) {
      const MirStmt& statement = *statements[index];
      if (scalarDefinition(statement, induction)) {
        if (match.vectorInit) return false;
        match.vectorInit = &statement;
        initIndex = index;
        if (index >= payloadIndex) return false;
      }
    }
  }
  auto inductionMetadata = match.vector->metadata.find("induction");
  if (!match.vectorInit ||
      inductionMetadata == match.vector->metadata.end() ||
      inductionMetadata->second.empty() ||
      !scalarZeroDefinition(*match.vectorInit,
                            inductionMetadata->second) ||
      (skip && !(skipIndex < initIndex)) ||
      payloadIndex >= latchIndex) {
    return false;
  }

  for (const MirStmtPtr& statement : statements) {
    if (statement.get() == match.rowLatch ||
        statement.get() == match.vectorInit ||
        statement.get() == match.vector || statement.get() == skip ||
        statement.get() == positive || ignoredStatement(*statement)) {
      continue;
    }
    return false;
  }
  if (skip && positive) return false;
  if (positive) {
    match.guard = positive->condition.get();
  } else if (skip) {
    match.guard = skip->condition.get();
    match.negateGuard = true;
  }
  return true;
}

bool proveRowRecurrence(
    MirStmt& outer, RowRecurrenceMatch& match,
    const std::set<std::string>& distinctPairs,
    const std::set<std::string>& concreteArrays) {
  if (!canonicalConstantLowerLoop(outer, match.reductionLoop) ||
      exprHasIndexedLoad(match.reductionLoop.upper)) {
    return false;
  }

  const std::vector<MirStmtPtr>& statements = outer.body->statements;
  std::size_t innerIndex = statements.size();
  std::size_t initIndex = statements.size();
  std::size_t latchIndex = statements.size();
  for (std::size_t index = 0; index < statements.size(); ++index) {
    MirStmt& statement = *statements[index];
    CanonicalLoop candidate;
    if (canonicalConstantLowerLoop(statement, candidate)) {
      if (match.rowLoopStmt) return false;
      match.rowLoopStmt = &statement;
      match.rowLoop = candidate;
      innerIndex = index;
      continue;
    }
    if (isUnitLatch(statement, match.reductionLoop.induction)) {
      if (match.reductionLatch) return false;
      match.reductionLatch = &statement;
      latchIndex = index;
    }
  }
  if (!match.rowLoopStmt || !match.reductionLatch ||
      exprHasIndexedLoad(match.rowLoop.upper) ||
      exprReadsName(match.rowLoop.upper, match.reductionLoop.induction) ||
      exprReadsName(match.reductionLoop.upper, match.rowLoop.induction)) {
    return false;
  }

  for (std::size_t index = 0; index < statements.size(); ++index) {
    const MirStmt& statement = *statements[index];
    if (initializesLoop(statement, match.rowLoop)) {
      if (match.rowInit) return false;
      match.rowInit = &statement;
      initIndex = index;
      continue;
    }
    if (&statement == match.rowLoopStmt ||
        &statement == match.reductionLatch || ignoredStatement(statement)) {
      continue;
    }
    return false;
  }
  if (!match.rowInit || !(initIndex < innerIndex && innerIndex < latchIndex) ||
      !findInnerRoles(*match.rowLoopStmt, match) ||
      exprReadsName(match.guard,
                    match.vector->metadata.find("induction")->second) ||
      exprReadsName(match.reductionLoop.upper,
                    match.vector->metadata.find("induction")->second) ||
      exprReadsName(match.rowLoop.upper,
                    match.vector->metadata.find("induction")->second) ||
      !vectorDependenceProven(*match.vector, match.rowLoop,
                              match.reductionLoop, distinctPairs,
                              concreteArrays) ||
      !guardMemoryProven(match.guard, *match.vector,
                         match.rowLoop.induction,
                         match.reductionLoop.induction)) {
    return false;
  }
  return true;
}

MirStmtPtr makeGuardedPayload(const RowRecurrenceMatch& match) {
  auto payload = std::make_unique<MirStmt>();
  payload->kind = MirStmtKind::Block;
  payload->loc = match.vector->loc;
  payload->statements.push_back(cloneMirStmt(*match.vectorInit));
  payload->statements.push_back(cloneMirStmt(*match.vector));
  if (!match.guard) return payload;

  auto execute = std::make_unique<MirStmt>();
  execute->kind = MirStmtKind::If;
  execute->loc = match.guard->loc;
  execute->condition = cloneMirExpr(*match.guard);
  if (match.negateGuard) {
    auto negated = std::make_unique<MirExpr>();
    negated->kind = MirExprKind::Unary;
    negated->loc = match.guard->loc;
    negated->type = Type::intType();
    negated->op = "!";
    negated->operands.push_back(std::move(execute->condition));
    execute->condition = std::move(negated);
  }
  execute->thenStmt = std::move(payload);
  return execute;
}

bool applyRowRecurrenceInterchange(MirStmt& outer,
                                   const RowRecurrenceMatch& match) {
  MirStmtPtr reductionLoop = cloneMirStmt(outer);
  reductionLoop->body = std::make_unique<MirStmt>();
  reductionLoop->body->kind = MirStmtKind::Block;
  reductionLoop->body->loc = outer.body->loc;
  MirStmtPtr payload = makeGuardedPayload(match);
  if (!match.guard && payload->kind == MirStmtKind::Block) {
    for (MirStmtPtr& statement : payload->statements) {
      reductionLoop->body->statements.push_back(std::move(statement));
    }
  } else {
    reductionLoop->body->statements.push_back(std::move(payload));
  }
  reductionLoop->body->statements.push_back(
      cloneMirStmt(*match.reductionLatch));
  reductionLoop->metadata["row_recurrence_interchange"] =
      "reduction_inner";

  MirStmtPtr rowLoop = cloneMirStmt(*match.rowLoopStmt);
  rowLoop->body = std::make_unique<MirStmt>();
  rowLoop->body->kind = MirStmtKind::Block;
  rowLoop->body->loc = match.rowLoopStmt->body->loc;
  rowLoop->body->statements.push_back(makeScalarStore(
      outer.loc, match.reductionLoop.induction, Type::intType(),
      makeIntConst(outer.loc, match.reductionLoop.lower)));
  rowLoop->body->statements.push_back(std::move(reductionLoop));
  rowLoop->body->statements.push_back(cloneMirStmt(*match.rowLatch));
  rowLoop->metadata["row_recurrence_interchange"] = "row_outer";

  auto executed = std::make_unique<MirStmt>();
  executed->kind = MirStmtKind::If;
  executed->loc = outer.loc;
  executed->condition = cloneMirExpr(*outer.condition);
  executed->thenStmt = std::make_unique<MirStmt>();
  executed->thenStmt->kind = MirStmtKind::Block;
  executed->thenStmt->loc = outer.body->loc;
  executed->thenStmt->statements.push_back(cloneMirStmt(*match.rowInit));
  executed->thenStmt->statements.push_back(std::move(rowLoop));
  executed->thenStmt->statements.push_back(makeScalarStore(
      outer.loc, match.reductionLoop.induction, Type::intType(),
      cloneMirExpr(*match.reductionLoop.upper)));

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = outer.loc;
  replacement.metadata["row_recurrence_interchange"] =
      "affine-row-partition-closed-world-v2";
  replacement.statements.push_back(std::move(executed));
  outer = std::move(replacement);
  return true;
}

bool tryInterchangeRowRecurrence(
    MirStmt& outer, const std::set<std::string>& distinctPairs,
    const std::set<std::string>& concreteArrays) {
  RowRecurrenceMatch match;
  return proveRowRecurrence(outer, match, distinctPairs, concreteArrays) &&
         applyRowRecurrenceInterchange(outer, match);
}

}  // namespace

bool interchangeRowRecurrences(
    MirStmt& stmt, const std::set<std::string>& distinctPairs,
    const std::set<std::string>& concreteArrays) {
  bool changed = false;
  if (stmt.thenStmt) {
    changed |= interchangeRowRecurrences(*stmt.thenStmt, distinctPairs,
                                         concreteArrays);
  }
  if (stmt.elseStmt) {
    changed |= interchangeRowRecurrences(*stmt.elseStmt, distinctPairs,
                                         concreteArrays);
  }
  if (stmt.body) {
    changed |= interchangeRowRecurrences(*stmt.body, distinctPairs,
                                         concreteArrays);
  }
  for (MirStmtPtr& child : stmt.statements) {
    changed |= interchangeRowRecurrences(*child, distinctPairs,
                                         concreteArrays);
  }
  if (stmt.kind == MirStmtKind::While) {
    changed |=
        tryInterchangeRowRecurrence(stmt, distinctPairs, concreteArrays);
  }
  return changed;
}

}  // namespace mc::mir_detail
