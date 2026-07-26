#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

bool scalarLoadMatches(const MirExpr* expr, const std::string& name) {
  const std::string* loaded = scalarLoadName(expr);
  return loaded && *loaded == name;
}

bool conditionConstantOnDivisibleNonzeroState(
    const MirExpr* condition, const std::string& value,
    std::int64_t divisor, bool& result) {
  if (!condition || condition->kind != MirExprKind::Binary ||
      (condition->op != "==" && condition->op != "!=") ||
      condition->operands.size() != 2) {
    return false;
  }
  const MirExpr* constant = nullptr;
  if (scalarLoadMatches(condition->operands[0].get(), value)) {
    constant = condition->operands[1].get();
  } else if (scalarLoadMatches(condition->operands[1].get(), value)) {
    constant = condition->operands[0].get();
  }
  if (!constant || !isScalarConst(*constant)) return false;
  const std::int64_t compared = intValue(*constant);
  if (compared != 0 && compared % divisor == 0) return false;
  result = condition->op == "!=";
  return true;
}

bool containsStatement(const MirStmt* root, const MirStmt* target) {
  if (!root) return false;
  if (root == target) return true;
  if (containsStatement(root->thenStmt.get(), target) ||
      containsStatement(root->elseStmt.get(), target) ||
      containsStatement(root->body.get(), target)) {
    return true;
  }
  for (const MirStmtPtr& child : root->statements) {
    if (containsStatement(child.get(), target)) return true;
  }
  return false;
}

bool pathIsSemanticallyEmpty(const MirStmt* stmt) {
  if (!stmt || stmt->kind == MirStmtKind::Nop) return true;
  if (stmt->kind != MirStmtKind::Block) return false;
  return std::all_of(
      stmt->statements.begin(), stmt->statements.end(),
      [](const MirStmtPtr& child) {
        return pathIsSemanticallyEmpty(child.get());
      });
}

bool prefixFallsThroughWithoutEffects(const MirStmt& stmt,
                                      const std::string& value,
                                      std::int64_t divisor) {
  if (stmt.kind == MirStmtKind::Nop) return true;
  if (stmt.kind == MirStmtKind::Block) {
    return std::all_of(
        stmt.statements.begin(), stmt.statements.end(),
        [&](const MirStmtPtr& child) {
          return prefixFallsThroughWithoutEffects(*child, value, divisor);
        });
  }
  if (stmt.kind != MirStmtKind::If || !stmt.condition) return false;
  bool conditionValue = false;
  if (!conditionConstantOnDivisibleNonzeroState(
          stmt.condition.get(), value, divisor, conditionValue)) {
    return false;
  }
  const MirStmt* selected =
      conditionValue ? stmt.thenStmt.get() : stmt.elseStmt.get();
  return pathIsSemanticallyEmpty(selected);
}

enum class PathProof {
  Absent,
  Safe,
  Unsafe,
};

PathProof provePathToGuard(const MirStmt& stmt, const MirStmt& target,
                           const std::string& value,
                           std::int64_t divisor) {
  if (&stmt == &target) return PathProof::Safe;
  if (stmt.kind == MirStmtKind::Block) {
    for (const MirStmtPtr& child : stmt.statements) {
      if (containsStatement(child.get(), &target)) {
        return provePathToGuard(*child, target, value, divisor);
      }
      if (!prefixFallsThroughWithoutEffects(*child, value, divisor)) {
        return PathProof::Unsafe;
      }
    }
    return PathProof::Absent;
  }
  if (stmt.kind != MirStmtKind::If || !stmt.condition) {
    return PathProof::Absent;
  }

  const bool inThen = containsStatement(stmt.thenStmt.get(), &target);
  const bool inElse = containsStatement(stmt.elseStmt.get(), &target);
  if (inThen == inElse) return inThen ? PathProof::Unsafe : PathProof::Absent;

  bool conditionValue = false;
  if (!conditionConstantOnDivisibleNonzeroState(
          stmt.condition.get(), value, divisor, conditionValue) ||
      conditionValue != inThen) {
    return PathProof::Unsafe;
  }
  const MirStmt* selected =
      conditionValue ? stmt.thenStmt.get() : stmt.elseStmt.get();
  return selected ? provePathToGuard(*selected, target, value, divisor)
                  : PathProof::Unsafe;
}

}  // namespace

bool proveGuardedRecurrencePath(const MirStmt& stateLoopBody,
                                const MirStmt& targetGuard,
                                const std::string& shiftedValue,
                                std::int64_t divisor) {
  return divisor > 1 &&
         provePathToGuard(stateLoopBody, targetGuard, shiftedValue,
                          divisor) == PathProof::Safe;
}

}  // namespace mc::mir_detail
