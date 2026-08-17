#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

std::int64_t wrapInteger(const Type& type, __int128 value) {
    const unsigned width = type.scalar == ScalarKind::Int64 ? 64 : 32;
    const __int128 modulus = __int128{1} << width;
    const __int128 sign = __int128{1} << (width - 1);
    value %= modulus;
    if (value < 0) value += modulus;
    if (value >= sign) value -= modulus;
    return static_cast<std::int64_t>(value);
}

MirExprPtr makeIntegerResult(SourceLocation loc, const Type& type,
                             __int128 value) {
    return makeConst(loc, type, std::to_string(wrapInteger(type, value)));
}

MirExprPtr makeFloatResult(SourceLocation loc, const Type& type, float value) {
    return makeConst(loc, type, formatFloat(static_cast<double>(value)));
}

bool signedDivisionOverflows(const Type& type, std::int64_t lhs,
                             std::int64_t rhs) {
    if (rhs != -1) return false;
    if (type.scalar == ScalarKind::Int64) {
        return lhs == std::numeric_limits<std::int64_t>::min();
    }
    return lhs == std::numeric_limits<std::int32_t>::min();
}

}  // namespace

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
            expr = makeFloatResult(
                expr->loc, value.type,
                -static_cast<float>(parseFloat(value.value)));
        } else {
            expr = makeIntegerResult(expr->loc, value.type,
                                     -static_cast<__int128>(intValue(value)));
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
    float lf = static_cast<float>(numericValue(lhs));
    float rf = static_cast<float>(numericValue(rhs));
    std::int64_t li = intValue(lhs);
    std::int64_t ri = intValue(rhs);

    if (op == "+") {
        expr = useFloat ? makeFloatResult(expr->loc, expr->type, lf + rf)
                        : makeIntegerResult(expr->loc, expr->type,
                                            static_cast<__int128>(li) + ri);
    } else if (op == "-") {
        expr = useFloat ? makeFloatResult(expr->loc, expr->type, lf - rf)
                        : makeIntegerResult(expr->loc, expr->type,
                                            static_cast<__int128>(li) - ri);
    } else if (op == "*") {
        expr = useFloat ? makeFloatResult(expr->loc, expr->type, lf * rf)
                        : makeIntegerResult(expr->loc, expr->type,
                                            static_cast<__int128>(li) * ri);
    } else if (op == "/") {
        if ((useFloat && rf == 0.0) || (!useFloat && ri == 0)) {
            return false;
        }
        if (!useFloat && signedDivisionOverflows(lhs.type, li, ri)) return false;
        expr = useFloat ? makeFloatResult(expr->loc, expr->type, lf / rf)
                        : makeIntegerResult(expr->loc, expr->type, li / ri);
    } else if (op == "%") {
        if (ri == 0 || signedDivisionOverflows(lhs.type, li, ri)) {
            return false;
        }
        expr = makeIntegerResult(expr->loc, expr->type, li % ri);
    } else if (op == "<") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf < rf : li < ri) ? 1 : 0);
    } else if (op == ">") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf > rf : li > ri) ? 1 : 0);
    } else if (op == "<=") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf <= rf : li <= ri) ? 1 : 0);
    } else if (op == ">=") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf >= rf : li >= ri) ? 1 : 0);
    } else if (op == "==") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf == rf : li == ri) ? 1 : 0);
    } else if (op == "!=") {
        expr = makeIntConst(expr->loc,
                            (useFloat ? lf != rf : li != ri) ? 1 : 0);
    } else if (op == "&&") {
        expr = makeIntConst(
            expr->loc,
            (useFloat ? lf != 0.0F && rf != 0.0F : li != 0 && ri != 0) ? 1
                                                                       : 0);
    } else if (op == "||") {
        expr = makeIntConst(
            expr->loc,
            (useFloat ? lf != 0.0F || rf != 0.0F : li != 0 || ri != 0) ? 1
                                                                       : 0);
    } else {
        return false;
    }
    return true;
}

bool cloneConstantVectorLanes(const MirExpr& expression,
                              std::vector<MirExprPtr>& lanes) {
    if (!expression.type.isVector()) return false;
    const std::size_t laneCount = expression.type.vectorLanes;
    if (expression.kind == MirExprKind::VectorSplat &&
        expression.operands.size() == 1 &&
        isScalarConst(*expression.operands.front())) {
        for (std::size_t lane = 0; lane < laneCount; ++lane) {
            lanes.push_back(cloneMirExpr(*expression.operands.front()));
        }
        return true;
    }
    if (expression.kind != MirExprKind::VectorConstruct ||
        expression.operands.size() != laneCount) {
        return false;
    }
    for (const MirExprPtr& lane : expression.operands) {
        if (!lane || !isScalarConst(*lane)) return false;
        lanes.push_back(cloneMirExpr(*lane));
    }
    return true;
}

MirExprPtr makeConstantVector(SourceLocation location, const Type& type,
                              std::vector<MirExprPtr> lanes,
                              const char* proof) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::VectorConstruct;
    result->loc = location;
    result->type = type;
    result->operands = std::move(lanes);
    result->metadata["const_fold"] = proof;
    return result;
}

bool foldVectorUnary(MirExprPtr& expression) {
    if (!expression->type.isVector() || expression->operands.size() != 1 ||
        (expression->op != "+" && expression->op != "-")) {
        return false;
    }
    std::vector<MirExprPtr> inputLanes;
    if (!cloneConstantVectorLanes(*expression->operands.front(), inputLanes)) {
        return false;
    }

    std::vector<MirExprPtr> resultLanes;
    resultLanes.reserve(inputLanes.size());
    const Type elementType = expression->type.vectorElement();
    for (MirExprPtr& input : inputLanes) {
        auto lane = std::make_unique<MirExpr>();
        lane->kind = MirExprKind::Unary;
        lane->loc = expression->loc;
        lane->type = elementType;
        lane->op = expression->op;
        lane->operands.push_back(std::move(input));
        if (!foldUnary(lane) || !isScalarConst(*lane) ||
            lane->type != elementType) {
            return false;
        }
        resultLanes.push_back(std::move(lane));
    }
    expression = makeConstantVector(expression->loc, expression->type,
                                    std::move(resultLanes),
                                    "vector-unary-lanewise-v1");
    return true;
}

bool foldVectorBinary(MirExprPtr& expression) {
    if (!expression->type.isVector() || expression->operands.size() != 2 ||
        (expression->op != "+" && expression->op != "-" &&
         expression->op != "*" && expression->op != "/")) {
        return false;
    }
    std::vector<MirExprPtr> lhsLanes;
    std::vector<MirExprPtr> rhsLanes;
    if (!cloneConstantVectorLanes(*expression->operands[0], lhsLanes) ||
        !cloneConstantVectorLanes(*expression->operands[1], rhsLanes) ||
        lhsLanes.size() != rhsLanes.size() ||
        lhsLanes.size() != expression->type.vectorLanes) {
        return false;
    }

    std::vector<MirExprPtr> resultLanes;
    resultLanes.reserve(lhsLanes.size());
    const Type elementType = expression->type.vectorElement();
    for (std::size_t laneIndex = 0; laneIndex < lhsLanes.size(); ++laneIndex) {
        auto lane = std::make_unique<MirExpr>();
        lane->kind = MirExprKind::Binary;
        lane->loc = expression->loc;
        lane->type = elementType;
        lane->op = expression->op;
        lane->operands.push_back(std::move(lhsLanes[laneIndex]));
        lane->operands.push_back(std::move(rhsLanes[laneIndex]));
        if (!foldBinary(lane) || !isScalarConst(*lane) ||
            lane->type != elementType) {
            return false;
        }
        resultLanes.push_back(std::move(lane));
    }
    expression = makeConstantVector(expression->loc, expression->type,
                                    std::move(resultLanes),
                                    "vector-binary-lanewise-v1");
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
        changed |= expr->type.isVector() ? foldVectorUnary(expr) : foldUnary(expr);
    } else if (expr->kind == MirExprKind::Binary) {
        changed |= expr->type.isVector() ? foldVectorBinary(expr) : foldBinary(expr);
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
