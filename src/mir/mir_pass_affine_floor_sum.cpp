#include "mir_pass_support.h"

#include <cstdlib>
#include <limits>
#include <optional>

namespace mc::mir_detail {
namespace {

struct FloorSumPattern {
    std::string induction;
    std::string accumulator;
    MirExprPtr begin;
    MirExprPtr end;
    MirExprPtr step;
    MirExprPtr initialAccumulator;
    std::int64_t complement = 0;
    std::int64_t multiply = 0;
    std::int64_t divisor = 0;
    std::int64_t scale = 0;
    std::int64_t innerModulus = 0;
    std::int64_t bias = 0;
    std::int64_t outerModulus = 0;
};

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
    return exprSummary(lhs) == exprSummary(rhs);
}

bool matchMaximum(const MirExpr& expression, const MirExpr*& lhs,
                  const MirExpr*& rhs) {
    if (expression.kind != MirExprKind::Select ||
        expression.operands.size() != 3) {
        return false;
    }
    const MirExpr& condition = *expression.operands[0];
    if (condition.kind != MirExprKind::Binary ||
        condition.operands.size() != 2) {
        return false;
    }
    const MirExpr* first = condition.operands[0].get();
    const MirExpr* second = condition.operands[1].get();
    const MirExpr* selected = expression.operands[1].get();
    const MirExpr* rejected = expression.operands[2].get();
    const bool maximumOnTrue = condition.op == "<" || condition.op == "<=";
    const bool maximumOnFalse = condition.op == ">" || condition.op == ">=";
    if (maximumOnTrue && sameExpr(*selected, *second) &&
        sameExpr(*rejected, *first)) {
        lhs = first;
        rhs = second;
        return true;
    }
    if (maximumOnFalse && sameExpr(*selected, *first) &&
        sameExpr(*rejected, *second)) {
        lhs = first;
        rhs = second;
        return true;
    }
    return false;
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

bool matchComplementaryMaximum(const MirExpr& expression,
                               const std::string& induction,
                               std::int64_t& complement,
                               std::int64_t& lowerBound) {
    const MirExpr* lhs = nullptr;
    const MirExpr* rhs = nullptr;
    if (!matchMaximum(expression, lhs, rhs)) return false;

    const std::string* lhsName = scalarLoadName(lhs);
    const std::string* rhsName = scalarLoadName(rhs);
    std::int64_t constant = 0;
    if (lhsName && *lhsName == induction &&
        matchConstMinus(*rhs, *lhs, constant)) {
        complement = constant;
        lowerBound = (constant + 1) / 2;
        return constant >= 0;
    }
    if (rhsName && *rhsName == induction &&
        matchConstMinus(*lhs, *rhs, constant)) {
        complement = constant;
        lowerBound = (constant + 1) / 2;
        return constant >= 0;
    }

    const MirExpr* nested = nullptr;
    const MirExpr* other = nullptr;
    std::int64_t nestedConstant = 0;
    if (matchConstMinus(*rhs, *lhs, nestedConstant)) {
        nested = lhs;
        other = rhs;
    } else if (matchConstMinus(*lhs, *rhs, nestedConstant)) {
        nested = rhs;
        other = lhs;
    }
    if (!nested || !other) return false;
    std::int64_t nestedLower = 0;
    if (!matchComplementaryMaximum(*nested, induction, complement,
                                   nestedLower)) {
        return false;
    }
    // max(y, K-y) is y whenever analysis has y >= ceil(K/2).
    if (nestedLower < (nestedConstant + 1) / 2) return false;
    lowerBound = nestedLower;
    return true;
}

bool matchConstMultiply(const MirExpr& expression, const MirExpr*& value,
                        std::int64_t& constant) {
    if (expression.kind != MirExprKind::Binary || expression.op != "*" ||
        expression.operands.size() != 2) {
        return false;
    }
    if (isScalarConst(*expression.operands[0])) {
        constant = intValue(*expression.operands[0]);
        value = expression.operands[1].get();
        return true;
    }
    if (isScalarConst(*expression.operands[1])) {
        constant = intValue(*expression.operands[1]);
        value = expression.operands[0].get();
        return true;
    }
    return false;
}

bool matchMappedValue(const MirExpr& expression, const std::string& induction,
                      FloorSumPattern& pattern) {
    if (expression.kind != MirExprKind::Binary || expression.op != "+" ||
        expression.operands.size() != 2) {
        return false;
    }
    for (std::size_t selectedSide = 0; selectedSide < 2; ++selectedSide) {
        const MirExpr& selected = *expression.operands[selectedSide];
        const MirExpr& scaled = *expression.operands[1 - selectedSide];
        std::int64_t complement = 0;
        std::int64_t lowerBound = 0;
        if (!matchComplementaryMaximum(selected, induction, complement,
                                       lowerBound)) {
            continue;
        }
        const MirExpr* quotient = nullptr;
        std::int64_t scale = 0;
        if (!matchConstMultiply(scaled, quotient, scale) || !quotient ||
            quotient->kind != MirExprKind::Binary || quotient->op != "/" ||
            quotient->operands.size() != 2 ||
            !isScalarConst(*quotient->operands[1])) {
            continue;
        }
        const MirExpr* multiplied = nullptr;
        std::int64_t multiply = 0;
        if (!matchConstMultiply(*quotient->operands[0], multiplied, multiply) ||
            !multiplied) {
            continue;
        }
        std::int64_t repeatedComplement = 0;
        std::int64_t repeatedLowerBound = 0;
        if (!matchComplementaryMaximum(*multiplied, induction,
                                       repeatedComplement,
                                       repeatedLowerBound) ||
            repeatedComplement != complement) {
            continue;
        }
        pattern.complement = complement;
        pattern.multiply = multiply;
        pattern.divisor = intValue(*quotient->operands[1]);
        pattern.scale = scale;
        return true;
    }
    return false;
}

bool flattenAdditiveTerms(const MirExpr& expression, std::int64_t sign,
                          std::vector<const MirExpr*>& positiveTerms,
                          std::int64_t& constant) {
    if (expression.kind == MirExprKind::Binary &&
        expression.operands.size() == 2 &&
        (expression.op == "+" || expression.op == "-")) {
        if (!flattenAdditiveTerms(*expression.operands[0], sign, positiveTerms,
                                  constant)) {
            return false;
        }
        const std::int64_t rhsSign = expression.op == "+" ? sign : -sign;
        return flattenAdditiveTerms(*expression.operands[1], rhsSign,
                                    positiveTerms, constant);
    }
    if (isScalarConst(expression)) {
        constant += sign * intValue(expression);
        return true;
    }
    if (sign != 1) return false;
    positiveTerms.push_back(&expression);
    return true;
}

bool matchReductionStore(const MirStmt& statement,
                         const std::string& induction,
                         FloorSumPattern& pattern) {
    if (statement.kind != MirStmtKind::Store || !statement.address ||
        !statement.address->indices.empty() || !statement.expr ||
        statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "%" || statement.expr->operands.size() != 2 ||
        !isScalarConst(*statement.expr->operands[1])) {
        return false;
    }
    const std::int64_t outer = intValue(*statement.expr->operands[1]);
    if (outer <= 1) return false;

    std::vector<const MirExpr*> terms;
    std::int64_t bias = 0;
    if (!flattenAdditiveTerms(*statement.expr->operands[0], 1, terms, bias)) {
        return false;
    }
    const MirExpr* inner = nullptr;
    std::size_t accumulatorLoads = 0;
    for (const MirExpr* term : terms) {
        if (isLoadOf(term, statement.address->name)) {
            ++accumulatorLoads;
        } else if (!inner) {
            inner = term;
        } else {
            return false;
        }
    }
    if (accumulatorLoads != 1 || !inner ||
        inner->kind != MirExprKind::Binary || inner->op != "%" ||
        inner->operands.size() != 2 ||
        !isScalarConst(*inner->operands[1])) {
        return false;
    }
    const std::int64_t innerModulus = intValue(*inner->operands[1]);
    if (innerModulus <= 1 ||
        !matchMappedValue(*inner->operands[0], induction, pattern)) {
        return false;
    }
    pattern.accumulator = statement.address->name;
    pattern.innerModulus = innerModulus;
    pattern.bias = bias;
    pattern.outerModulus = outer;
    return true;
}

bool matchInductionStore(const MirStmt& statement,
                         const std::string& induction, MirExprPtr& step) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), induction) ||
        !statement.expr || statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "+" || statement.expr->operands.size() != 2) {
        return false;
    }
    for (std::size_t side = 0; side < 2; ++side) {
        if (isLoadOf(statement.expr->operands[side].get(), induction)) {
            step = cloneMirExpr(*statement.expr->operands[1 - side]);
            return !exprHasSideEffects(*step);
        }
    }
    return false;
}

bool collectLoopLeaves(const MirStmt& statement,
                       std::vector<const MirStmt*>& leaves) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            if (!collectLoopLeaves(*child, leaves)) return false;
        }
        return true;
    }
    if (statement.kind != MirStmtKind::Store) return false;
    leaves.push_back(&statement);
    return true;
}

const MirExpr* precedingInitialization(const MirStmt& block,
                                       std::size_t loopIndex,
                                       const std::string& name) {
    for (std::size_t index = loopIndex; index > 0; --index) {
        const MirStmt& statement = *block.statements[index - 1];
        if (statement.kind == MirStmtKind::Local &&
            statement.local.name == name && statement.local.init &&
            statement.local.init->kind == MirInitKind::Expr) {
            return statement.local.init->expr.get();
        }
        if (stmtStoresScalarName(statement, name)) return nullptr;
    }
    return nullptr;
}

bool readAfter(const MirStmt& block, std::size_t loopIndex,
               const std::string& name) {
    for (std::size_t index = loopIndex + 1; index < block.statements.size();
         ++index) {
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*block.statements[index], reads, writes);
        if (reads.count(name)) return true;
    }
    return false;
}

bool staticallySafeConstants(const FloorSumPattern& pattern) {
    using Limits = std::numeric_limits<std::int32_t>;
    if (pattern.complement < 0 || pattern.complement > Limits::max() ||
        pattern.multiply <= 0 || pattern.multiply > 4096 ||
        pattern.divisor <= 1 || pattern.divisor > 4096 || pattern.scale < 0 ||
        pattern.scale > pattern.divisor + 1 || pattern.innerModulus < (1 << 20) ||
        pattern.innerModulus > Limits::max() || pattern.outerModulus <= 1 ||
        pattern.outerModulus > Limits::max() ||
        std::llabs(pattern.bias) >= pattern.innerModulus) {
        return false;
    }
    const std::int64_t maximumStepSum =
        (pattern.outerModulus - 1) + (pattern.innerModulus - 1) +
        std::llabs(pattern.bias);
    return maximumStepSum <= Limits::max();
}

bool matchLoop(const MirStmt& block, std::size_t loopIndex,
               FloorSumPattern& pattern) {
    const MirStmt& loop = *block.statements[loopIndex];
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2) {
        return false;
    }
    const auto induction = loop.metadata.find("induction");
    if (induction == loop.metadata.end()) return false;
    pattern.induction = induction->second;
    if (pattern.induction.empty() ||
        !isLoadOf(loop.condition->operands[0].get(), pattern.induction)) {
        return false;
    }

    std::vector<const MirStmt*> leaves;
    if (!collectLoopLeaves(*loop.body, leaves)) return false;
    const MirStmt* reduction = nullptr;
    MirExprPtr step;
    for (const MirStmt* leaf : leaves) {
        MirExprPtr candidateStep;
        if (matchInductionStore(*leaf, pattern.induction, candidateStep)) {
            if (step) return false;
            step = std::move(candidateStep);
        } else if (!reduction) {
            reduction = leaf;
        } else {
            return false;
        }
    }
    if (!reduction || !step ||
        !matchReductionStore(*reduction, pattern.induction, pattern) ||
        readAfter(block, loopIndex, pattern.induction)) {
        return false;
    }
    const MirExpr* begin =
        precedingInitialization(block, loopIndex, pattern.induction);
    const MirExpr* initialAccumulator =
        precedingInitialization(block, loopIndex, pattern.accumulator);
    if (!begin || !initialAccumulator ||
        exprHasSideEffects(*loop.condition->operands[1])) {
        return false;
    }
    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
    for (const MirExpr* invariant : {loop.condition->operands[1].get(),
                                     step.get()}) {
        std::set<std::string> reads;
        collectExprReads(*invariant, reads);
        for (const std::string& read : reads) {
            if (bodyWrites.count(read)) return false;
        }
    }
    pattern.begin =
        makeScalarLoad(loop.loc, pattern.induction, Type::intType());
    pattern.end = cloneMirExpr(*loop.condition->operands[1]);
    pattern.step = std::move(step);
    pattern.initialAccumulator =
        makeScalarLoad(loop.loc, pattern.accumulator, Type::intType());
    return staticallySafeConstants(pattern);
}

MirExprPtr i64(SourceLocation loc, MirExprPtr expression) {
    return makeCastExpr(loc, "sext", Type::int64Type(), std::move(expression));
}

MirExprPtr buildGuard(const FloorSumPattern& pattern, SourceLocation loc) {
    MirExprPtr initialAboveLowerBound = makeBinaryExpr(
        loc, ">", cloneMirExpr(*pattern.initialAccumulator),
        makeIntConst(loc, -pattern.outerModulus));
    MirExprPtr initialBelowUpperBound = makeBinaryExpr(
        loc, "<", cloneMirExpr(*pattern.initialAccumulator),
        makeIntConst(loc, pattern.outerModulus));
    MirExprPtr initialIsRemainder =
        makeBinaryExpr(loc, "&&", std::move(initialAboveLowerBound),
                       std::move(initialBelowUpperBound));
    MirExprPtr beginNonnegative = makeBinaryExpr(
        loc, ">=", cloneMirExpr(*pattern.begin), makeIntConst(loc, 0));
    MirExprPtr positiveStep = makeBinaryExpr(
        loc, ">", cloneMirExpr(*pattern.step), makeIntConst(loc, 0));
    MirExprPtr nonempty = makeBinaryExpr(
        loc, "<", cloneMirExpr(*pattern.begin), cloneMirExpr(*pattern.end));
    MirExprPtr finalIncrement = makeBinaryExpr(
        loc, "-",
        makeBinaryExpr(loc, "+", i64(loc, cloneMirExpr(*pattern.end)),
                       i64(loc, cloneMirExpr(*pattern.step))),
        makeInt64Const(loc, 1));
    MirExprPtr noInductionOverflow = makeBinaryExpr(
        loc, "<=", std::move(finalIncrement),
        makeInt64Const(loc, std::numeric_limits<std::int32_t>::max()));
    return makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(
            loc, "&&", std::move(initialIsRemainder),
            makeBinaryExpr(loc, "&&", std::move(beginNonnegative),
                           std::move(positiveStep))),
        makeBinaryExpr(loc, "&&", std::move(nonempty),
                       std::move(noInductionOverflow)));
}

MirExprPtr buildRecurrence(const FloorSumPattern& pattern,
                           SourceLocation loc) {
    auto recurrence = std::make_unique<MirExpr>();
    recurrence->kind = MirExprKind::ArithmeticRecurrence;
    recurrence->loc = loc;
    recurrence->type = Type::intType();
    recurrence->op = "piecewise-affine-signed-mod-sum";
    recurrence->metadata["proof_kind"] =
        "canonical-ap;complementary-max;exact-signed-transition";
    recurrence->operands.push_back(cloneMirExpr(*pattern.initialAccumulator));
    recurrence->operands.push_back(cloneMirExpr(*pattern.begin));
    recurrence->operands.push_back(cloneMirExpr(*pattern.end));
    recurrence->operands.push_back(cloneMirExpr(*pattern.step));
    recurrence->operands.push_back(makeIntConst(loc, pattern.complement));
    recurrence->operands.push_back(makeIntConst(loc, pattern.multiply));
    recurrence->operands.push_back(makeIntConst(loc, pattern.divisor));
    recurrence->operands.push_back(makeIntConst(loc, pattern.scale));
    recurrence->operands.push_back(makeIntConst(loc, pattern.innerModulus));
    recurrence->operands.push_back(makeIntConst(loc, pattern.bias));
    recurrence->operands.push_back(makeIntConst(loc, pattern.outerModulus));
    return recurrence;
}

bool transformBlock(MirStmt& block) {
    if (block.kind != MirStmtKind::Block) return false;
    bool changed = false;
    for (std::size_t index = 0; index < block.statements.size(); ++index) {
        MirStmtPtr& statement = block.statements[index];
        if (statement->kind == MirStmtKind::While) {
            FloorSumPattern pattern;
            if (matchLoop(block, index, pattern)) {
                auto version = std::make_unique<MirStmt>();
                version->kind = MirStmtKind::If;
                version->loc = statement->loc;
                version->condition = buildGuard(pattern, statement->loc);
                version->thenStmt = makeScalarStore(
                    statement->loc, pattern.accumulator, Type::intType(),
                    buildRecurrence(pattern, statement->loc));
                version->thenStmt->metadata["piecewise_affine_floor_sum"] = "fast";
                version->elseStmt = std::move(statement);
                version->elseStmt->metadata["piecewise_affine_floor_sum"] = "fallback";
                version->metadata["piecewise_affine_floor_sum"] =
                    "runtime-versioned";
                statement = std::move(version);
                changed = true;
            }
        }
        if (statement->thenStmt) changed |= transformBlock(*statement->thenStmt);
        const auto fallback =
            statement->elseStmt
                ? statement->elseStmt->metadata.find(
                      "piecewise_affine_floor_sum")
                : statement->metadata.end();
        if (statement->elseStmt &&
            (fallback == statement->elseStmt->metadata.end() ||
             fallback->second != "fallback")) {
            changed |= transformBlock(*statement->elseStmt);
        }
        if (statement->body) changed |= transformBlock(*statement->body);
        for (MirStmtPtr& child : statement->statements) {
            changed |= transformBlock(*child);
        }
    }
    return changed;
}

class PiecewiseAffineFloorSumPass final : public MirPass {
public:
    std::string name() const override { return "piecewise-affine-floor-sum"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body) changed |= transformBlock(*function.body);
        }
        if (changed) {
            module.metadata["piecewise_affine_floor_sum"] =
                "exact-signed-transition-v1";
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(PiecewiseAffineFloorSumPass)

}  // namespace mc::mir_detail
