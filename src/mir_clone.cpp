#include "ir.h"

#include <utility>

namespace mc {

namespace {

MirExprPtr makeExpr(MirExprKind kind, SourceLocation loc, Type type) {
  auto expr = std::make_unique<MirExpr>();
  expr->kind = kind;
  expr->loc = loc;
  expr->type = std::move(type);
  return expr;
}

MirStmtPtr makeStmt(MirStmtKind kind, SourceLocation loc) {
  auto stmt = std::make_unique<MirStmt>();
  stmt->kind = kind;
  stmt->loc = loc;
  return stmt;
}

}  // namespace

std::unique_ptr<MirAddress> cloneMirAddress(const MirAddress& address) {
  auto result = std::make_unique<MirAddress>();
  result->loc = address.loc;
  result->name = address.name;
  result->type = address.type;
  result->metadata = address.metadata;
  for (const auto& index : address.indices) {
    result->indices.push_back(cloneMirExpr(*index));
  }
  return result;
}

MirExprPtr cloneMirExpr(const MirExpr& expr) {
  MirExprPtr result = makeExpr(expr.kind, expr.loc, expr.type);
  result->value = expr.value;
  result->op = expr.op;
  result->callee = expr.callee;
  result->metadata = expr.metadata;
  if (expr.address) {
    result->address = cloneMirAddress(*expr.address);
  }
  for (const auto& operand : expr.operands) {
    result->operands.push_back(cloneMirExpr(*operand));
  }
  return result;
}

MirInitPtr cloneMirInit(const MirInit& init) {
  auto result = std::make_unique<MirInit>();
  result->kind = init.kind;
  result->loc = init.loc;
  result->metadata = init.metadata;
  if (init.expr) {
    result->expr = cloneMirExpr(*init.expr);
  }
  for (const auto& child : init.children) {
    result->children.push_back(cloneMirInit(*child));
  }
  return result;
}

MirStmtPtr cloneMirStmt(const MirStmt& stmt) {
  MirStmtPtr result = makeStmt(stmt.kind, stmt.loc);
  result->metadata = stmt.metadata;
  result->local.loc = stmt.local.loc;
  result->local.name = stmt.local.name;
  result->local.type = stmt.local.type;
  result->local.isConst = stmt.local.isConst;
  result->local.metadata = stmt.local.metadata;
  if (stmt.local.init) {
    result->local.init = cloneMirInit(*stmt.local.init);
  }
  if (stmt.address) {
    result->address = cloneMirAddress(*stmt.address);
  }
  if (stmt.sourceAddress) {
    result->sourceAddress = cloneMirAddress(*stmt.sourceAddress);
  }
  if (stmt.coefficientAddress) {
    result->coefficientAddress = cloneMirAddress(*stmt.coefficientAddress);
  }
  if (stmt.expr) {
    result->expr = cloneMirExpr(*stmt.expr);
  }
  if (stmt.secondaryExpr) {
    result->secondaryExpr = cloneMirExpr(*stmt.secondaryExpr);
  }
  if (stmt.condition) {
    result->condition = cloneMirExpr(*stmt.condition);
  }
  for (const MirExprPtr& operand : stmt.operands) {
    result->operands.push_back(cloneMirExpr(*operand));
  }
  result->captures = stmt.captures;
  if (stmt.thenStmt) {
    result->thenStmt = cloneMirStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    result->elseStmt = cloneMirStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    result->body = cloneMirStmt(*stmt.body);
  }
  for (const auto& child : stmt.statements) {
    result->statements.push_back(cloneMirStmt(*child));
  }
  return result;
}

}  // namespace mc
