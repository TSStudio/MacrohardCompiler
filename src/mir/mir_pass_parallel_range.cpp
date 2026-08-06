#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
    return exprSummary(lhs) == exprSummary(rhs);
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

IntegerRange expressionInterval(const MirExpr& expression,
                                const std::string& induction) {
    MirScalarRanges facts;
    facts[induction] = IntegerRange::bounded(
        32, 0, std::numeric_limits<std::int32_t>::max());
    return integerRangeOf(expression, facts);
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
    IntegerRange lhsRange = expressionInterval(*lhs, induction);
    IntegerRange rhsRange = expressionInterval(*rhs, induction);
    if (!lhsRange.isBounded() || !rhsRange.isBounded()) return changed;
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
