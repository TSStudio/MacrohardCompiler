#include "mir_pass_support.h"

namespace mc::mir_detail {

bool foldUnary(MirExprPtr& expr) {
  if (expr->operands.empty() || !isScalarConst(*expr->operands.front())) {
    return false;
  }
  const MirExpr& value = *expr->operands.front();
  if (expr->op == "+") {
    expr = cloneMirExpr(value);
    return true;
  }
  if (expr->op == "-") {
    if (isFloatType(value.type)) {
      expr = makeTypedConst(expr->loc, value.type, -parseFloat(value.value));
    } else {
      expr = makeConst(expr->loc, value.type, std::to_string(-parseInt(value.value)));
    }
    return true;
  }
  if (expr->op == "!") {
    expr = makeIntConst(expr->loc, numericValue(value) == 0.0 ? 1 : 0);
    return true;
  }
  return false;
}

bool foldBinary(MirExprPtr& expr) {
  if (expr->operands.size() != 2 || !isScalarConst(*expr->operands[0]) ||
      !isScalarConst(*expr->operands[1])) {
    return false;
  }

  const MirExpr& lhs = *expr->operands[0];
  const MirExpr& rhs = *expr->operands[1];
  const std::string& op = expr->op;
  bool useFloat = isFloatType(lhs.type) || isFloatType(rhs.type);
  double lf = numericValue(lhs);
  double rf = numericValue(rhs);
  std::int64_t li = intValue(lhs);
  std::int64_t ri = intValue(rhs);

  if (op == "+") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf + rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li + ri));
  } else if (op == "-") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf - rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li - ri));
  } else if (op == "*") {
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf * rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li * ri));
  } else if (op == "/") {
    if ((useFloat && rf == 0.0) || (!useFloat && ri == 0)) {
      return false;
    }
    expr = useFloat ? makeTypedConst(expr->loc, expr->type, lf / rf)
                    : makeConst(expr->loc, expr->type, std::to_string(li / ri));
  } else if (op == "%") {
    if (ri == 0) {
      return false;
    }
    expr = makeConst(expr->loc, expr->type, std::to_string(li % ri));
  } else if (op == "<") {
    expr = makeIntConst(expr->loc, lf < rf ? 1 : 0);
  } else if (op == ">") {
    expr = makeIntConst(expr->loc, lf > rf ? 1 : 0);
  } else if (op == "<=") {
    expr = makeIntConst(expr->loc, lf <= rf ? 1 : 0);
  } else if (op == ">=") {
    expr = makeIntConst(expr->loc, lf >= rf ? 1 : 0);
  } else if (op == "==") {
    expr = makeIntConst(expr->loc, lf == rf ? 1 : 0);
  } else if (op == "!=") {
    expr = makeIntConst(expr->loc, lf != rf ? 1 : 0);
  } else if (op == "&&") {
    expr = makeIntConst(expr->loc, (lf != 0.0 && rf != 0.0) ? 1 : 0);
  } else if (op == "||") {
    expr = makeIntConst(expr->loc, (lf != 0.0 || rf != 0.0) ? 1 : 0);
  } else {
    return false;
  }
  return true;
}

bool foldAddress(MirAddress& address) {
  bool changed = false;
  for (auto& index : address.indices) {
    changed |= foldExpr(index);
  }
  return changed;
}

bool foldExpr(MirExprPtr& expr) {
  if (!expr) {
    return false;
  }
  bool changed = false;
  if (expr->address) {
    changed |= foldAddress(*expr->address);
  }
  for (auto& operand : expr->operands) {
    changed |= foldExpr(operand);
  }
  if (expr->kind == MirExprKind::Unary) {
    changed |= foldUnary(expr);
  } else if (expr->kind == MirExprKind::Binary) {
    changed |= foldBinary(expr);
  } else if (expr->kind == MirExprKind::Select && expr->operands.size() == 3) {
    bool condition = false;
    if (constBool(*expr->operands[0], condition)) {
      expr = std::move(expr->operands[condition ? 1 : 2]);
      changed = true;
    }
  }
  return changed;
}

bool foldInit(MirInit& init) {
  bool changed = false;
  if (init.expr) {
    changed |= foldExpr(init.expr);
  }
  for (auto& child : init.children) {
    changed |= foldInit(*child);
  }
  return changed;
}

bool foldStmt(MirStmt& stmt) {
  bool changed = false;
  if (stmt.local.init) {
    changed |= foldInit(*stmt.local.init);
  }
  if (stmt.address) {
    changed |= foldAddress(*stmt.address);
  }
  if (stmt.expr) {
    changed |= foldExpr(stmt.expr);
  }
  if (stmt.condition) {
    changed |= foldExpr(stmt.condition);
  }
  if (stmt.thenStmt) {
    changed |= foldStmt(*stmt.thenStmt);
  }
  if (stmt.elseStmt) {
    changed |= foldStmt(*stmt.elseStmt);
  }
  if (stmt.body) {
    changed |= foldStmt(*stmt.body);
  }
  for (auto& child : stmt.statements) {
    changed |= foldStmt(*child);
  }
  return changed;
}

class ConstFoldPass final : public MirPass {
 public:
  std::string name() const override { return "const-fold"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirDecl& global : module.globals) {
      if (global.init) {
        changed |= foldInit(*global.init);
      }
    }
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= foldStmt(*fn.body);
      }
    }
    return changed;
  }
};

bool simplifyExpr(MirExprPtr& expr);


MC_DEFINE_MIR_PASS_FACTORY(ConstFoldPass)

}  // namespace mc::mir_detail
