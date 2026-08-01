#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct Interval {
    std::int64_t lower = 0;
    std::int64_t upper = 0;
    bool known = false;
};

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
    return exprSummary(lhs) == exprSummary(rhs);
}

bool matchConstMinus(const MirExpr& expression, const MirExpr& value,
                     std::int64_t& constant) {
    if (expression.kind != MirExprKind::Binary || expression.op != "-" ||
        expression.operands.size() != 2 ||
        !isScalarConst(*expression.operands[0]) ||
        !sameExpr(*expression.operands[1], value)) {
        return false;
    }
    constant = intValue(*expression.operands[0]);
    return true;
}

bool maxSelect(const MirExpr& expression, const MirExpr*& lhs,
               const MirExpr*& rhs) {
    if (expression.kind != MirExprKind::Select ||
        expression.operands.size() != 3) {
        return false;
    }
    const MirExpr& condition = *expression.operands[0];
    if (condition.kind != MirExprKind::Binary || condition.op != "<" ||
        condition.operands.size() != 2 ||
        !sameExpr(*condition.operands[0], *expression.operands[2]) ||
        !sameExpr(*condition.operands[1], *expression.operands[1])) {
        return false;
    }
    lhs = expression.operands[2].get();
    rhs = expression.operands[1].get();
    return true;
}

Interval expressionInterval(const MirExpr& expression,
                            const std::string& induction) {
    if (isScalarConst(expression) &&
        expression.type.scalar == ScalarKind::Int) {
        const std::int64_t value = intValue(expression);
        return {value, value, true};
    }
    if (isLoadOf(&expression, induction)) {
        return {0, std::numeric_limits<std::int32_t>::max(), true};
    }
    const MirExpr* maxLhs = nullptr;
    const MirExpr* maxRhs = nullptr;
    if (maxSelect(expression, maxLhs, maxRhs)) {
        Interval lhs = expressionInterval(*maxLhs, induction);
        Interval rhs = expressionInterval(*maxRhs, induction);
        if (!lhs.known || !rhs.known) return {};
        std::int64_t lower = std::max(lhs.lower, rhs.lower);
        std::int64_t complement = 0;
        if (matchConstMinus(*maxRhs, *maxLhs, complement) ||
            matchConstMinus(*maxLhs, *maxRhs, complement)) {
            const std::int64_t half = complement >= 0
                                          ? (complement + 1) / 2
                                          : complement / 2;
            lower = std::max(lower, half);
        }
        return {lower, std::max(lhs.upper, rhs.upper), true};
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2 ||
        (expression.op != "+" && expression.op != "-")) {
        return {};
    }
    Interval lhs = expressionInterval(*expression.operands[0], induction);
    Interval rhs = expressionInterval(*expression.operands[1], induction);
    if (!lhs.known || !rhs.known) return {};
    const std::int64_t lower =
        expression.op == "+" ? lhs.lower + rhs.lower : lhs.lower - rhs.upper;
    const std::int64_t upper =
        expression.op == "+" ? lhs.upper + rhs.upper : lhs.upper - rhs.lower;
    if (lower < std::numeric_limits<std::int32_t>::min() ||
        upper > std::numeric_limits<std::int32_t>::max()) {
        return {};
    }
    return {lower, upper, true};
}

bool simplifyExpression(MirExprPtr& expression,
                        const std::string& induction) {
    if (!expression) return false;
    bool changed = false;
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            changed |= simplifyExpression(index, induction);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        changed |= simplifyExpression(operand, induction);
    }
    const MirExpr* lhs = nullptr;
    const MirExpr* rhs = nullptr;
    if (!maxSelect(*expression, lhs, rhs)) return changed;
    Interval lhsRange = expressionInterval(*lhs, induction);
    Interval rhsRange = expressionInterval(*rhs, induction);
    if (!lhsRange.known || !rhsRange.known) return changed;
    if (lhsRange.lower >= rhsRange.upper) {
        expression = cloneMirExpr(*lhs);
        return true;
    }
    if (rhsRange.lower >= lhsRange.upper) {
        expression = cloneMirExpr(*rhs);
        return true;
    }
    return changed;
}

bool simplifyStatement(MirStmtPtr& statement,
                       const std::string& induction) {
    if (!statement) return false;
    bool changed = false;
    if (statement->local.init && statement->local.init->expr) {
        changed |= simplifyExpression(statement->local.init->expr, induction);
    }
    changed |= simplifyExpression(statement->expr, induction);
    changed |= simplifyExpression(statement->secondaryExpr, induction);
    changed |= simplifyExpression(statement->condition, induction);
    if (statement->address) {
        for (MirExprPtr& index : statement->address->indices) {
            changed |= simplifyExpression(index, induction);
        }
    }
    changed |= simplifyStatement(statement->thenStmt, induction);
    changed |= simplifyStatement(statement->elseStmt, induction);
    changed |= simplifyStatement(statement->body, induction);
    for (MirStmtPtr& child : statement->statements) {
        changed |= simplifyStatement(child, induction);
    }
    return changed;
}

}  // namespace

bool simplifyNonnegativeInductionSelects(MirStmtPtr& statement,
                                         const std::string& induction) {
    return simplifyStatement(statement, induction);
}

}  // namespace mc::mir_detail
