#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail::recurrence_detail {

namespace {

void appendSemanticStatements(const MirStmt& stmt,
                              std::vector<StatementRef>& statements) {
  if (stmt.kind == MirStmtKind::Nop) return;
  if (stmt.kind == MirStmtKind::Block) {
    for (const MirStmtPtr& child : stmt.statements) {
      if (child) appendSemanticStatements(*child, statements);
    }
    return;
  }
  statements.push_back({&stmt, statements.size()});
}

}  // namespace

std::vector<StatementRef> semanticStatements(const MirStmt& stmt) {
  std::vector<StatementRef> result;
  appendSemanticStatements(stmt, result);
  return result;
}

const MirExpr* returnedExpr(const MirStmt* stmt) {
  if (!stmt) return nullptr;
  std::vector<StatementRef> statements = semanticStatements(*stmt);
  if (statements.size() != 1 ||
      statements.front().stmt->kind != MirStmtKind::Return) {
    return nullptr;
  }
  return statements.front().stmt->expr.get();
}

bool isSemanticallyEmpty(const MirStmt* stmt) {
  return !stmt || semanticStatements(*stmt).empty();
}

bool matchLoadPairBinary(const MirExpr* expr, const std::string& op,
                         const std::string& lhsName,
                         const std::string& rhsName) {
  if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
      expr->operands.size() != 2) {
    return false;
  }
  const std::string* lhs = scalarLoadName(expr->operands[0].get());
  const std::string* rhs = scalarLoadName(expr->operands[1].get());
  return lhs && rhs && *lhs == lhsName && *rhs == rhsName;
}

bool matchLowBitExpr(const MirExpr* expr, const std::string& value) {
  return matchLoadConstBinary(expr, "%", value, 2) ||
         matchCommutativeLoadConstBinary(expr, "&", value, 1);
}

bool matchHalfExpr(const MirExpr* expr, const std::string& value) {
  return matchLoadConstBinary(expr, "/", value, 2) ||
         matchLoadConstBinary(expr, ">>", value, 1);
}

bool matchDoubleExpr(const MirExpr* expr, const std::string& value) {
  return matchLoadPairBinary(expr, "+", value, value) ||
         matchCommutativeLoadConstBinary(expr, "*", value, 2);
}

bool classifyOddTest(const MirExpr* expr, const std::string& value,
                     bool& trueMeansOdd) {
  if (matchLowBitExpr(expr, value)) {
    trueMeansOdd = true;
    return true;
  }
  if (!expr || expr->kind != MirExprKind::Binary ||
      (expr->op != "==" && expr->op != "!=") ||
      expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* remainder = nullptr;
  const MirExpr* constant = nullptr;
  if (expr->operands[0]->kind == MirExprKind::Binary) {
    remainder = expr->operands[0].get();
    constant = expr->operands[1].get();
  } else if (expr->operands[1]->kind == MirExprKind::Binary) {
    remainder = expr->operands[1].get();
    constant = expr->operands[0].get();
  }
  if (!remainder || !constant || !matchLowBitExpr(remainder, value) ||
      (!isIntegerConstant(constant, 0) &&
       !isIntegerConstant(constant, 1))) {
    return false;
  }
  bool comparesWithOne = isIntegerConstant(constant, 1);
  trueMeansOdd = (expr->op == "==") == comparesWithOne;
  return true;
}

bool matchNonzeroTest(const MirExpr* expr, const std::string& value) {
  if (const std::string* loaded = scalarLoadName(expr)) {
    return *loaded == value;
  }
  return matchCommutativeLoadConstBinary(expr, "!=", value, 0);
}

const MirExpr* assignedScalarExpr(const MirStmt& stmt, std::string& target) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.init &&
      stmt.local.init->kind == MirInitKind::Expr &&
      stmt.local.init->expr) {
    target = stmt.local.name;
    return stmt.local.init->expr.get();
  }
  if (stmt.kind == MirStmtKind::Store && stmt.address &&
      stmt.address->indices.empty() && stmt.expr) {
    target = stmt.address->name;
    return stmt.expr.get();
  }
  return nullptr;
}

bool collectIntegerLocals(
    const std::vector<StatementRef>& statements,
    const std::set<std::string>& parameters,
    std::unordered_map<std::string, std::size_t>& declarations) {
  for (const StatementRef& item : statements) {
    if (item.stmt->kind != MirStmtKind::Local) continue;
    const MirDecl& local = item.stmt->local;
    if (!local.type.isScalar() || local.type.scalar != ScalarKind::Int ||
        parameters.count(local.name) != 0 ||
        !declarations.emplace(local.name, item.order).second) {
      return false;
    }
  }
  return true;
}

bool isUninitializedLocal(const MirStmt& stmt) {
  return stmt.kind == MirStmtKind::Local && !stmt.local.init;
}

std::size_t parameterIndex(const MirFunction& function,
                           const std::string& name) {
  for (std::size_t index = 0; index < function.params.size(); ++index) {
    if (function.params[index].name == name) return index;
  }
  return function.params.size();
}

}  // namespace mc::mir_detail::recurrence_detail
