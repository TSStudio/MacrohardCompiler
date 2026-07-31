#include "mir_pass_support.h"

#include <array>

namespace mc::mir_detail {

struct IntegerRange {
    std::int64_t lower = std::numeric_limits<std::int32_t>::min();
    std::int64_t upper = std::numeric_limits<std::int32_t>::max();
    bool known = false;
};

IntegerRange fullIntegerRange() {
    return {std::numeric_limits<std::int32_t>::min(),
            std::numeric_limits<std::int32_t>::max(), true};
}

IntegerRange unionRange(const IntegerRange& lhs, const IntegerRange& rhs) {
    if (!lhs.known || !rhs.known) return {};
    return {std::min(lhs.lower, rhs.lower), std::max(lhs.upper, rhs.upper),
            true};
}

bool int32Range(std::int64_t lower, std::int64_t upper) {
    return lower >= std::numeric_limits<std::int32_t>::min() &&
           upper <= std::numeric_limits<std::int32_t>::max();
}

IntegerRange complementarySelectionRange(std::int64_t constant,
                                         const IntegerRange& input,
                                         bool maximum) {
    if (!input.known) return {};
    constexpr std::int64_t kMin = std::numeric_limits<std::int32_t>::min();
    constexpr std::int64_t kMax = std::numeric_limits<std::int32_t>::max();
    constexpr std::int64_t kWidth = std::int64_t{1} << 32;
    IntegerRange result;

    auto includeSegment = [&](std::int64_t lower, std::int64_t upper,
                              std::int64_t wrapAdjustment) {
        lower = std::max(lower, input.lower);
        upper = std::min(upper, input.upper);
        if (lower > upper) return;
        const std::int64_t affineConstant = constant + wrapAdjustment;
        std::vector<std::int64_t> candidates = {lower, upper};
        const std::int64_t floorHalf =
            affineConstant >= 0 ? affineConstant / 2
                                : -((-affineConstant + 1) / 2);
        candidates.push_back(std::clamp(floorHalf, lower, upper));
        candidates.push_back(std::clamp(floorHalf + 1, lower, upper));
        for (std::int64_t value : candidates) {
            const std::int64_t complement = affineConstant - value;
            const std::int64_t selected =
                maximum ? std::max(value, complement)
                        : std::min(value, complement);
            if (!result.known) {
                result = {selected, selected, true};
            } else {
                result.lower = std::min(result.lower, selected);
                result.upper = std::max(result.upper, selected);
            }
        }
    };

    includeSegment(kMin, constant - kMax - 1, -kWidth);
    includeSegment(constant - kMax, constant - kMin, 0);
    includeSegment(constant - kMin + 1, kMax, kWidth);
    return result;
}

bool matchComplement(const MirExpr& candidate, const MirExpr& input,
                     std::int64_t& constant) {
    if (candidate.kind != MirExprKind::Binary || candidate.op != "-" ||
        candidate.operands.size() != 2 ||
        !isScalarConst(*candidate.operands[0]) ||
        candidate.operands[0]->type.scalar != ScalarKind::Int ||
        !sameVectorExpr(*candidate.operands[1], input)) {
        return false;
    }
    constant = intValue(*candidate.operands[0]);
    return int32Range(constant, constant);
}

bool matchMinMaxSelect(const MirExpr& expr, const MirExpr*& input,
                       std::int64_t& constant, bool& maximum) {
    if (expr.kind != MirExprKind::Select || expr.operands.size() != 3) {
        return false;
    }
    const MirExpr& condition = *expr.operands[0];
    if (condition.kind != MirExprKind::Binary ||
        condition.operands.size() != 2) {
        return false;
    }
    const MirExpr& lhs = *condition.operands[0];
    const MirExpr& rhs = *condition.operands[1];
    if (!sameVectorExpr(*expr.operands[1], rhs) ||
        !sameVectorExpr(*expr.operands[2], lhs) ||
        !matchComplement(rhs, lhs, constant)) {
        return false;
    }
    if (condition.op == "<" || condition.op == "<=") {
        input = &lhs;
        maximum = true;
        return true;
    }
    if (condition.op == ">" || condition.op == ">=") {
        input = &lhs;
        maximum = false;
        return true;
    }
    return false;
}

IntegerRange integerRange(const MirExpr& expr) {
    if (expr.type.scalar != ScalarKind::Int || !expr.type.dims.empty()) return {};
    if (isScalarConst(expr)) {
        const std::int64_t value = intValue(expr);
        return int32Range(value, value) ? IntegerRange{value, value, true}
                                        : IntegerRange{};
    }
    if (expr.kind == MirExprKind::Load || expr.kind == MirExprKind::Call) {
        return fullIntegerRange();
    }
    if (expr.kind == MirExprKind::Unary && expr.operands.size() == 1) {
        IntegerRange operand = integerRange(*expr.operands[0]);
        if (!operand.known) return {};
        if (expr.op == "+") return operand;
        if (expr.op == "!") return {0, 1, true};
        if (expr.op == "-" && operand.lower != std::numeric_limits<std::int32_t>::min()) {
            return {-operand.upper, -operand.lower, true};
        }
        return fullIntegerRange();
    }
    const MirExpr* selectedInput = nullptr;
    std::int64_t complement = 0;
    bool maximum = false;
    if (matchMinMaxSelect(expr, selectedInput, complement, maximum)) {
        return complementarySelectionRange(
            complement, integerRange(*selectedInput), maximum);
    }
    if (expr.kind == MirExprKind::Select && expr.operands.size() == 3) {
        return unionRange(integerRange(*expr.operands[1]),
                          integerRange(*expr.operands[2]));
    }
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) {
        return fullIntegerRange();
    }
    if (expr.op == "==" || expr.op == "!=" || expr.op == "<" ||
        expr.op == ">" || expr.op == "<=" || expr.op == ">=" ||
        expr.op == "&&" || expr.op == "||") {
        return {0, 1, true};
    }
    if (expr.op == "%" && isScalarConst(*expr.operands[1])) {
        const std::int64_t modulus = std::abs(intValue(*expr.operands[1]));
        if (modulus == 0) return fullIntegerRange();
        return {-modulus + 1, modulus - 1, true};
    }
    IntegerRange lhs = integerRange(*expr.operands[0]);
    IntegerRange rhs = integerRange(*expr.operands[1]);
    if (!lhs.known || !rhs.known) return {};
    std::int64_t lower = 0;
    std::int64_t upper = 0;
    if (expr.op == "+") {
        lower = lhs.lower + rhs.lower;
        upper = lhs.upper + rhs.upper;
    } else if (expr.op == "-") {
        lower = lhs.lower - rhs.upper;
        upper = lhs.upper - rhs.lower;
    } else if (expr.op == "*") {
        const std::array<std::int64_t, 4> products = {
            lhs.lower * rhs.lower, lhs.lower * rhs.upper,
            lhs.upper * rhs.lower, lhs.upper * rhs.upper};
        lower = *std::min_element(products.begin(), products.end());
        upper = *std::max_element(products.begin(), products.end());
    } else {
        return fullIntegerRange();
    }
    return int32Range(lower, upper) ? IntegerRange{lower, upper, true}
                                    : fullIntegerRange();
}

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
  if (expr->kind == MirExprKind::Select && expr->operands.size() == 3 &&
      expr->operands[0]->kind == MirExprKind::Binary &&
      expr->operands[0]->operands.size() == 2 &&
      !exprHasSideEffects(*expr->operands[0])) {
      const MirExpr& condition = *expr->operands[0];
      IntegerRange lhs = integerRange(*condition.operands[0]);
      IntegerRange rhs = integerRange(*condition.operands[1]);
      bool alwaysTrue = false;
      bool alwaysFalse = false;
      if (lhs.known && rhs.known) {
          if (condition.op == "<") {
              alwaysTrue = lhs.upper < rhs.lower;
              alwaysFalse = lhs.lower >= rhs.upper;
          } else if (condition.op == "<=") {
              alwaysTrue = lhs.upper <= rhs.lower;
              alwaysFalse = lhs.lower > rhs.upper;
          } else if (condition.op == ">") {
              alwaysTrue = lhs.lower > rhs.upper;
              alwaysFalse = lhs.upper <= rhs.lower;
          } else if (condition.op == ">=") {
              alwaysTrue = lhs.lower >= rhs.upper;
              alwaysFalse = lhs.upper < rhs.lower;
          }
      }
      if (alwaysTrue || alwaysFalse) {
          expr = std::move(expr->operands[alwaysTrue ? 1 : 2]);
          return true;
      }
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
