#include "mir_pass_support.h"

namespace mc::mir_detail {

void collectLocalArrayObjects(const MirStmt& stmt, std::set<std::string>& objects) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.type.isArray()) {
    objects.insert(stmt.local.name);
  }
  if (stmt.thenStmt) collectLocalArrayObjects(*stmt.thenStmt, objects);
  if (stmt.elseStmt) collectLocalArrayObjects(*stmt.elseStmt, objects);
  if (stmt.body) collectLocalArrayObjects(*stmt.body, objects);
  for (const MirStmtPtr& child : stmt.statements) {
    collectLocalArrayObjects(*child, objects);
  }
}

void collectCallExpressions(const MirExpr* expr, std::vector<const MirExpr*>& calls) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Call) calls.push_back(expr);
  if (expr->address) {
    for (const MirExprPtr& index : expr->address->indices) {
      collectCallExpressions(index.get(), calls);
    }
  }
  for (const MirExprPtr& operand : expr->operands) {
    collectCallExpressions(operand.get(), calls);
  }
}

void collectCallExpressions(const MirInit& init, std::vector<const MirExpr*>& calls) {
  collectCallExpressions(init.expr.get(), calls);
  for (const MirInitPtr& child : init.children) {
    collectCallExpressions(*child, calls);
  }
}

void collectCallExpressions(const MirStmt& stmt, std::vector<const MirExpr*>& calls) {
  if (stmt.local.init) collectCallExpressions(*stmt.local.init, calls);
  collectCallExpressions(stmt.expr.get(), calls);
  collectCallExpressions(stmt.secondaryExpr.get(), calls);
  collectCallExpressions(stmt.condition.get(), calls);
  for (const MirExprPtr& operand : stmt.operands) {
    collectCallExpressions(operand.get(), calls);
  }
  if (stmt.thenStmt) collectCallExpressions(*stmt.thenStmt, calls);
  if (stmt.elseStmt) collectCallExpressions(*stmt.elseStmt, calls);
  if (stmt.body) collectCallExpressions(*stmt.body, calls);
  for (const MirStmtPtr& child : stmt.statements) {
    collectCallExpressions(*child, calls);
  }
}

std::unordered_map<std::string, std::set<std::string>>
computeDistinctArrayParameterPairs(const MirModule& module) {
  struct CallerInfo {
    std::set<std::string> concreteArrays;
    std::vector<const MirExpr*> calls;
  };
  std::set<std::string> globalArrays;
  for (const MirDecl& global : module.globals) {
    if (global.type.isArray()) globalArrays.insert(global.name);
  }
  std::vector<CallerInfo> callers(module.functions.size());
  for (std::size_t index = 0; index < module.functions.size(); ++index) {
    callers[index].concreteArrays = globalArrays;
    if (module.functions[index].body) {
      collectLocalArrayObjects(*module.functions[index].body,
                               callers[index].concreteArrays);
      collectCallExpressions(*module.functions[index].body, callers[index].calls);
    }
  }

  std::unordered_map<std::string, std::set<std::string>> result;
  for (const MirFunction& target : module.functions) {
    std::vector<std::size_t> arrayParameters;
    for (std::size_t index = 0; index < target.params.size(); ++index) {
      if (target.params[index].type.isArray()) arrayParameters.push_back(index);
    }
    if (arrayParameters.size() < 2) continue;
    std::set<std::string> candidates;
    for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
      for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
        candidates.insert(parallelAliasPair(target.params[arrayParameters[lhs]].name,
                                            target.params[arrayParameters[rhs]].name));
      }
    }
    bool sawCall = false;
    for (const CallerInfo& caller : callers) {
      for (const MirExpr* call : caller.calls) {
        if (call->callee != target.name || call->operands.size() != target.params.size()) {
          continue;
        }
        sawCall = true;
        for (std::size_t lhs = 0; lhs < arrayParameters.size(); ++lhs) {
          for (std::size_t rhs = lhs + 1; rhs < arrayParameters.size(); ++rhs) {
            const std::size_t lhsIndex = arrayParameters[lhs];
            const std::size_t rhsIndex = arrayParameters[rhs];
            const MirExpr& lhsExpr = *call->operands[lhsIndex];
            const MirExpr& rhsExpr = *call->operands[rhsIndex];
            const bool directObjects =
                lhsExpr.kind == MirExprKind::Address && lhsExpr.address &&
                lhsExpr.address->indices.empty() && rhsExpr.kind == MirExprKind::Address &&
                rhsExpr.address && rhsExpr.address->indices.empty() &&
                lhsExpr.address->name != rhsExpr.address->name &&
                caller.concreteArrays.find(lhsExpr.address->name) !=
                    caller.concreteArrays.end() &&
                caller.concreteArrays.find(rhsExpr.address->name) !=
                    caller.concreteArrays.end();
            if (!directObjects) {
              candidates.erase(parallelAliasPair(target.params[lhsIndex].name,
                                                 target.params[rhsIndex].name));
            }
          }
        }
      }
    }
    if (sawCall) result[target.name] = std::move(candidates);
  }
  return result;
}

bool canonicalZeroBasedUnitLoop(const MirStmt& loop, std::string& induction) {
  const auto canonical = loop.metadata.find("canonical");
  const auto bound = loop.metadata.find("bound_op");
  const auto step = loop.metadata.find("step");
  const auto lower = loop.metadata.find("lower");
  const auto inductionName = loop.metadata.find("induction");
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block ||
      canonical == loop.metadata.end() || bound == loop.metadata.end() ||
      step == loop.metadata.end() || lower == loop.metadata.end() ||
      inductionName == loop.metadata.end() || canonical->second != "true" ||
      bound->second != "<" || step->second != "1" || lower->second != "0") {
    return false;
  }
  induction = inductionName->second;
  return !induction.empty();
}

bool scalarZeroStore(const MirStmt& stmt, const std::string& name) {
  return stmt.kind == MirStmtKind::Store && isScalarAddressOf(stmt.address.get(), name) &&
         stmt.expr && isScalarConst(*stmt.expr) && intValue(*stmt.expr) == 0;
}

bool scalarZeroDefinition(const MirStmt& stmt, const std::string& name) {
  if (scalarZeroStore(stmt, name)) return true;
  return stmt.kind == MirStmtKind::Local && stmt.local.name == name &&
         stmt.local.init && stmt.local.init->kind == MirInitKind::Expr &&
         stmt.local.init->expr && isScalarConst(*stmt.local.init->expr) &&
         intValue(*stmt.local.init->expr) == 0;
}

bool sameScalarUpdate(const MirStmt& lhs, const MirStmt& rhs,
                      const std::string& induction) {
  return lhs.kind == MirStmtKind::Store && rhs.kind == MirStmtKind::Store &&
         isScalarAddressOf(lhs.address.get(), induction) &&
         isScalarAddressOf(rhs.address.get(), induction) && lhs.expr && rhs.expr &&
         sameVectorExpr(*lhs.expr, *rhs.expr);
}

bool pairProvenDistinct(const std::set<std::string>& pairs, const std::string& lhs,
                        const std::string& rhs) {
  return lhs == rhs ||
         pairs.find(parallelAliasPair(lhs, rhs)) != pairs.end();
}

bool vectorRowRecurrenceShape(const MirStmt& vector, const std::string& row,
                              const std::string& reduction,
                              const std::set<std::string>& distinctPairs) {
  if (vector.kind != MirStmtKind::VectorMulAdd || !vector.address ||
      !vector.sourceAddress || !vector.coefficientAddress ||
      vector.address->indices.size() < 2 || vector.sourceAddress->indices.size() < 2 ||
      vector.coefficientAddress->indices.size() < 2 ||
      !isLoadOf(vector.address->indices[0].get(), row) ||
      !isLoadOf(vector.sourceAddress->indices[0].get(), reduction) ||
      !isLoadOf(vector.coefficientAddress->indices[0].get(), row) ||
      !isLoadOf(vector.coefficientAddress->indices[1].get(), reduction)) {
    return false;
  }
  const std::string& destination = vector.address->name;
  const std::string& source = vector.sourceAddress->name;
  const std::string& coefficient = vector.coefficientAddress->name;
  return destination != source && destination != coefficient && source != coefficient &&
         pairProvenDistinct(distinctPairs, destination, source) &&
         pairProvenDistinct(distinctPairs, destination, coefficient) &&
         pairProvenDistinct(distinctPairs, source, coefficient);
}

bool tryInterchangeRowRecurrence(MirStmt& outer,
                                 const std::set<std::string>& distinctPairs) {
  std::string reduction;
  if (!canonicalZeroBasedUnitLoop(outer, reduction) ||
      outer.body->statements.size() != 3) {
    return false;
  }
  MirStmt& rowInit = *outer.body->statements[0];
  MirStmt& inner = *outer.body->statements[1];
  MirStmt& reductionUpdate = *outer.body->statements[2];
  std::string row;
  if (!canonicalZeroBasedUnitLoop(inner, row) || !scalarZeroStore(rowInit, row) ||
      scalarStoreCount(reductionUpdate, reduction) != 1 ||
      inner.body->statements.size() != 4 || !outer.condition || !inner.condition ||
      outer.condition->operands.size() != 2 || inner.condition->operands.size() != 2 ||
      !sameVectorExpr(*outer.condition->operands[1], *inner.condition->operands[1])) {
    return false;
  }

  MirStmt& skip = *inner.body->statements[0];
  MirStmt& columnInit = *inner.body->statements[1];
  MirStmt& vector = *inner.body->statements[2];
  MirStmt& rowUpdate = *inner.body->statements[3];
  if (skip.kind != MirStmtKind::If || !skip.condition || !skip.thenStmt ||
      skip.elseStmt || skip.thenStmt->kind != MirStmtKind::Block ||
      skip.thenStmt->statements.size() != 2 ||
      skip.thenStmt->statements[1]->kind != MirStmtKind::Continue ||
      !sameScalarUpdate(*skip.thenStmt->statements[0], rowUpdate, row) ||
      !scalarZeroDefinition(columnInit, vector.metadata["induction"]) ||
      !vectorRowRecurrenceShape(vector, row, reduction, distinctPairs) ||
      exprHasSideEffects(*skip.condition)) {
    return false;
  }
  std::string rowStep;
  std::string reductionStep;
  if (!matchStepExpr(rowUpdate.expr.get(), row, rowStep) || rowStep != "1" ||
      !matchStepExpr(reductionUpdate.expr.get(), reduction, reductionStep) ||
      reductionStep != "1") {
    return false;
  }

  auto guardedBody = std::make_unique<MirStmt>();
  guardedBody->kind = MirStmtKind::Block;
  guardedBody->loc = vector.loc;
  guardedBody->statements.push_back(cloneMirStmt(columnInit));
  guardedBody->statements.push_back(cloneMirStmt(vector));

  auto execute = std::make_unique<MirStmt>();
  execute->kind = MirStmtKind::If;
  execute->loc = skip.loc;
  execute->condition = std::make_unique<MirExpr>();
  execute->condition->kind = MirExprKind::Unary;
  execute->condition->loc = skip.condition->loc;
  execute->condition->type = Type::intType();
  execute->condition->op = "!";
  execute->condition->operands.push_back(cloneMirExpr(*skip.condition));
  execute->thenStmt = std::move(guardedBody);

  MirStmtPtr newReductionLoop = cloneMirStmt(outer);
  newReductionLoop->body = std::make_unique<MirStmt>();
  newReductionLoop->body->kind = MirStmtKind::Block;
  newReductionLoop->body->loc = outer.body->loc;
  newReductionLoop->body->statements.push_back(std::move(execute));
  newReductionLoop->body->statements.push_back(cloneMirStmt(reductionUpdate));
  newReductionLoop->metadata["row_recurrence_interchange"] = "reduction_inner";

  MirStmtPtr newRowLoop = cloneMirStmt(inner);
  newRowLoop->body = std::make_unique<MirStmt>();
  newRowLoop->body->kind = MirStmtKind::Block;
  newRowLoop->body->loc = inner.body->loc;
  newRowLoop->body->statements.push_back(
      makeScalarStore(outer.loc, reduction, Type::intType(),
                      makeIntConst(outer.loc, 0)));
  newRowLoop->body->statements.push_back(std::move(newReductionLoop));
  newRowLoop->body->statements.push_back(cloneMirStmt(rowUpdate));
  newRowLoop->metadata["row_recurrence_interchange"] = "row_outer";

  MirStmt replacement;
  replacement.kind = MirStmtKind::Block;
  replacement.loc = outer.loc;
  replacement.metadata["row_recurrence_interchange"] =
      "closed_world_distinct_arrays";
  replacement.statements.push_back(cloneMirStmt(rowInit));
  replacement.statements.push_back(std::move(newRowLoop));
  outer = std::move(replacement);
  return true;
}

bool interchangeRowRecurrences(MirStmt& stmt,
                               const std::set<std::string>& distinctPairs) {
  bool changed = false;
  if (stmt.thenStmt) changed |= interchangeRowRecurrences(*stmt.thenStmt, distinctPairs);
  if (stmt.elseStmt) changed |= interchangeRowRecurrences(*stmt.elseStmt, distinctPairs);
  if (stmt.body) changed |= interchangeRowRecurrences(*stmt.body, distinctPairs);
  for (MirStmtPtr& child : stmt.statements) {
    changed |= interchangeRowRecurrences(*child, distinctPairs);
  }
  if (stmt.kind == MirStmtKind::While) {
    changed |= tryInterchangeRowRecurrence(stmt, distinctPairs);
  }
  return changed;
}


}  // namespace mc::mir_detail
