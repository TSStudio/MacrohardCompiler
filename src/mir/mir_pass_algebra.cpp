#include "mir_pass_support.h"

#include <limits>

namespace mc::mir_detail {
namespace {

bool replaceWithOperand(MirExprPtr& expression, std::size_t index) {
    expression = std::move(expression->operands.at(index));
    return true;
}

bool powerOfTwoMinusOne(std::int64_t value) {
    if (value <= 0) return false;
    const std::uint64_t successor = static_cast<std::uint64_t>(value) + 1;
    return (successor & (successor - 1)) == 0;
}

bool simplifyWithRanges(MirExprPtr& expression) {
    if (expression->kind == MirExprKind::Select &&
        expression->operands.size() == 3) {
        IntegerRange condition = integerRangeOf(*expression->operands[0]);
        if (condition.isConstant()) {
            return replaceWithOperand(expression, condition.lower != 0 ? 1 : 2);
        }
        if (sameVectorExpr(*expression->operands[1],
                           *expression->operands[2]) &&
            !exprHasSideEffects(*expression->operands[0])) {
            return replaceWithOperand(expression, 1);
        }
        return false;
    }
    if (expression->kind != MirExprKind::Binary ||
        expression->operands.size() != 2) {
        return false;
    }

    MirExpr& lhs = *expression->operands[0];
    MirExpr& rhs = *expression->operands[1];
    const std::string& op = expression->op;
    if (op == "==" || op == "!=" || op == "<" || op == "<=" ||
        op == ">" || op == ">=") {
        std::optional<bool> result =
            compareIntegerRanges(op, integerRangeOf(lhs), integerRangeOf(rhs));
        if (result && !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
            expression = makeIntConst(expression->loc, *result ? 1 : 0);
            return true;
        }
    }

    if ((op == "%" || op == "/" || op == "&") && isScalarConst(rhs) &&
        rhs.type.scalar != ScalarKind::Float) {
        const std::int64_t constant = intValue(rhs);
        IntegerRange dividend = integerRangeOf(lhs);
        if (op == "%" && constant != 0 &&
            constant != std::numeric_limits<std::int64_t>::min() &&
            !dividend.isEmpty() &&
            !dividend.isTop()) {
            const std::int64_t modulus = std::abs(constant);
            if (modulus == 1 && !exprHasSideEffects(lhs)) {
                expression = makeIntConst(expression->loc, 0);
                return true;
            }
            if (dividend.lower > -modulus && dividend.upper < modulus &&
                !exprHasSideEffects(rhs)) {
                return replaceWithOperand(expression, 0);
            }
        }
        if (op == "/" && constant > 0 && dividend.isBounded() &&
            dividend.lower >= 0 && dividend.upper < constant &&
            !exprHasSideEffects(rhs)) {
            expression = makeIntConst(expression->loc, 0);
            return true;
        }
        if (op == "&" && powerOfTwoMinusOne(constant) &&
            dividend.isBounded() && dividend.lower >= 0 &&
            dividend.upper <= constant && !exprHasSideEffects(rhs)) {
            return replaceWithOperand(expression, 0);
        }
    }
    return false;
}

bool simplifyBinary(MirExprPtr& expression) {
    if (expression->kind != MirExprKind::Binary ||
        expression->operands.size() != 2) {
        return false;
    }
    MirExpr& lhs = *expression->operands[0];
    MirExpr& rhs = *expression->operands[1];
    const std::string& op = expression->op;

    if ((op == "+" || op == "||") && isZero(rhs) &&
        !exprHasSideEffects(rhs)) {
        return replaceWithOperand(expression, 0);
    }
    if ((op == "+" || op == "||") && isZero(lhs) &&
        !exprHasSideEffects(lhs)) {
        return replaceWithOperand(expression, 1);
    }
    if (op == "-" && isZero(rhs) && !exprHasSideEffects(rhs)) {
        return replaceWithOperand(expression, 0);
    }
    if ((op == "*" || op == "&&") && isOne(rhs) &&
        !exprHasSideEffects(rhs)) {
        return replaceWithOperand(expression, 0);
    }
    if ((op == "*" || op == "&&") && isOne(lhs) &&
        !exprHasSideEffects(lhs)) {
        return replaceWithOperand(expression, 1);
    }
    if (op == "/" && isOne(rhs) && !exprHasSideEffects(rhs)) {
        return replaceWithOperand(expression, 0);
    }
    if (op == "*" && isZero(rhs) && !exprHasSideEffects(lhs) &&
        !exprHasSideEffects(rhs)) {
        expression = makeConst(expression->loc, expression->type, "0");
        return true;
    }
    if (op == "*" && isZero(lhs) && !exprHasSideEffects(lhs) &&
        !exprHasSideEffects(rhs)) {
        expression = makeConst(expression->loc, expression->type, "0");
        return true;
    }
    return false;
}

bool simplifyExpr(MirExprPtr& expression, bool simplifyRootWithRanges = true) {
    if (!expression) return false;
    bool changed = false;
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            changed |= simplifyExpr(index);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        changed |= simplifyExpr(operand);
    }
    if (expression->kind == MirExprKind::Unary && expression->op == "!" &&
        expression->operands.size() == 1) {
        MirExpr& inner = *expression->operands.front();
        if (inner.kind == MirExprKind::Unary && inner.op == "!" &&
            inner.operands.size() == 1) {
            expression = std::move(inner.operands.front());
            return true;
        }
    }
    if (expression->kind == MirExprKind::Binary) {
        changed |= simplifyBinary(expression);
    }
    // A child rewrite invalidates the range attached to its parent. The next
    // algebraic-simplify round recomputes all ranges before consuming it.
    if (!changed && simplifyRootWithRanges) {
        changed |= simplifyWithRanges(expression);
    }
    return changed;
}

bool simplifyInit(MirInit& init) {
    bool changed = false;
    if (init.expr) changed |= simplifyExpr(init.expr);
    for (MirInitPtr& child : init.children) changed |= simplifyInit(*child);
    return changed;
}

bool simplifyAddress(std::unique_ptr<MirAddress>& address) {
    if (!address) return false;
    bool changed = false;
    for (MirExprPtr& index : address->indices) changed |= simplifyExpr(index);
    return changed;
}

bool simplifyStmtExprs(MirStmt& statement) {
    bool changed = false;
    if (statement.local.init) changed |= simplifyInit(*statement.local.init);
    changed |= simplifyAddress(statement.address);
    changed |= simplifyAddress(statement.sourceAddress);
    changed |= simplifyAddress(statement.coefficientAddress);
    changed |= simplifyExpr(statement.expr);
    changed |= simplifyExpr(statement.secondaryExpr);
    changed |= simplifyExpr(statement.condition,
                            statement.kind != MirStmtKind::While);
    for (MirExprPtr& operand : statement.operands) changed |= simplifyExpr(operand);
    if (statement.thenStmt) changed |= simplifyStmtExprs(*statement.thenStmt);
    if (statement.elseStmt) changed |= simplifyStmtExprs(*statement.elseStmt);
    if (statement.body) changed |= simplifyStmtExprs(*statement.body);
    for (MirStmtPtr& child : statement.statements) {
        changed |= simplifyStmtExprs(*child);
    }
    return changed;
}

class AlgebraicSimplifyPass final : public MirPass {
public:
    std::string name() const override { return "algebraic-simplify"; }

    bool run(MirModule& module) override {
        // Consume a fresh snapshot so pass ordering cannot expose stale metadata.
        (void)annotateMirIntegerRanges(module);
        bool changed = false;
        for (MirDecl& global : module.globals) {
            if (global.init) changed |= simplifyInit(*global.init);
        }
        for (MirFunction& function : module.functions) {
            if (function.body) changed |= simplifyStmtExprs(*function.body);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AlgebraicSimplifyPass)

}  // namespace mc::mir_detail
