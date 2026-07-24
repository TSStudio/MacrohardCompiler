#include "mir_pass_support.h"

namespace mc::mir_detail {

bool replaceWithOperand(MirExprPtr& expr, std::size_t index) {
  expr = std::move(expr->operands.at(index));
  return true;
}

bool simplifyBinary(MirExprPtr& expr) {
  if (expr->kind != MirExprKind::Binary || expr->operands.size() != 2) {
    return false;
  }
  MirExpr& lhs = *expr->operands[0];
  MirExpr& rhs = *expr->operands[1];
  const std::string& op = expr->op;

  if ((op == "+" || op == "||") && isZero(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "+" || op == "||") && isZero(lhs) && !exprHasSideEffects(lhs)) {
    return replaceWithOperand(expr, 1);
  }
  if (op == "-" && isZero(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "*" || op == "&&") && isOne(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if ((op == "*" || op == "&&") && isOne(lhs) && !exprHasSideEffects(lhs)) {
    return replaceWithOperand(expr, 1);
  }
  if (op == "/" && isOne(rhs) && !exprHasSideEffects(rhs)) {
    return replaceWithOperand(expr, 0);
  }
  if (op == "*" && isZero(rhs) && !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
    expr = makeConst(expr->loc, expr->type, "0");
    return true;
  }
  if (op == "*" && isZero(lhs) && !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
    expr = makeConst(expr->loc, expr->type, "0");
    return true;
  }
  return false;
}

bool simplifyExpr(MirExprPtr& expr) {
  if (!expr) {
    return false;
  }
  bool changed = false;
  if (expr->address) {
    for (auto& index : expr->address->indices) {
      changed |= simplifyExpr(index);
    }
  }
  for (auto& operand : expr->operands) {
    changed |= simplifyExpr(operand);
  }
  if (expr->kind == MirExprKind::Unary && expr->op == "!" && expr->operands.size() == 1) {
    MirExpr& inner = *expr->operands.front();
    if (inner.kind == MirExprKind::Unary && inner.op == "!" && inner.operands.size() == 1) {
      expr = std::move(inner.operands.front());
      return true;
    }
  }
  if (expr->kind == MirExprKind::Binary) {
    changed |= simplifyBinary(expr);
  }
  return changed;
}

bool simplifyInit(MirInit& init) {
  bool changed = false;
  if (init.expr) {
    changed |= simplifyExpr(init.expr);
  }
  for (auto& child : init.children) {
    changed |= simplifyInit(*child);
  }
  return changed;
}

bool simplifyStmtExprs(MirStmt& stmt) {
  bool changed = false;
  if (stmt.local.init) {
    changed |= simplifyInit(*stmt.local.init);
  }
  if (stmt.address) {
    for (auto& index : stmt.address->indices) {
      changed |= simplifyExpr(index);
    }
  }
  if (stmt.expr) {
    changed |= simplifyExpr(stmt.expr);
  }
  if (stmt.condition) {
    changed |= simplifyExpr(stmt.condition);
  }
  if (stmt.thenStmt) {
    changed |= simplifyStmtExprs(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= simplifyStmtExprs(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= simplifyStmtExprs(*stmt.body);
  }
  for (auto& child : stmt.statements) {
    changed |= simplifyStmtExprs(*child);
  }
  return changed;
}

class AlgebraicSimplifyPass final : public MirPass {
 public:
  std::string name() const override { return "algebraic-simplify"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirDecl& global : module.globals) {
      if (global.init) {
        changed |= simplifyInit(*global.init);
      }
    }
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= simplifyStmtExprs(*fn.body);
      }
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(AlgebraicSimplifyPass)

}  // namespace mc::mir_detail
