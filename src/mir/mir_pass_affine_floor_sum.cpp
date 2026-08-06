#include "mir_pass_support.h"

#include "mir_piecewise_affine.h"

#include <algorithm>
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
    std::vector<AffineSegment> segments;
    std::int64_t multiply = 0;
    std::int64_t divisor = 0;
    std::int64_t scale = 0;
    std::int64_t innerModulus = 0;
    std::int64_t bias = 0;
    std::int64_t outerModulus = 0;
};

struct AffineQuotientPattern {
    std::string induction;
    std::string accumulator;
    MirExprPtr begin;
    MirExprPtr end;
    MirExprPtr step;
    MirExprPtr initialAccumulator;
    AffineForm numerator;
    std::vector<AffineForm> arithmeticValues;
    std::int64_t divisor = 0;
};

struct CanonicalReductionLoop {
    std::string induction;
    const MirStmt* reduction = nullptr;
    MirExprPtr step;
    SourceLocation loc;
};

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
        std::vector<AffineSegment> segments;
        if (!matchPiecewiseAffine(selected, induction, segments)) {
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
        std::vector<AffineSegment> repeatedSegments;
        if (!matchPiecewiseAffine(*multiplied, induction, repeatedSegments) ||
            !sameAffineSegments(segments, repeatedSegments)) {
            continue;
        }
        pattern.segments = std::move(segments);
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

bool matchCanonicalReductionLoop(const MirStmt& block, std::size_t loopIndex,
                                 CanonicalReductionLoop& match) {
    const MirStmt& loop = *block.statements[loopIndex];
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2) {
        return false;
    }
    const auto induction = loop.metadata.find("induction");
    if (induction == loop.metadata.end() || induction->second.empty() ||
        !isLoadOf(loop.condition->operands[0].get(), induction->second)) {
        return false;
    }
    match.induction = induction->second;
    match.loc = loop.loc;

    std::vector<const MirStmt*> leaves;
    if (!collectLoopLeaves(*loop.body, leaves)) return false;
    for (const MirStmt* leaf : leaves) {
        MirExprPtr candidateStep;
        if (matchInductionStore(*leaf, match.induction, candidateStep)) {
            if (match.step) return false;
            match.step = std::move(candidateStep);
        } else if (!match.reduction) {
            match.reduction = leaf;
        } else {
            return false;
        }
    }
    if (!match.reduction || !match.step ||
        readAfter(block, loopIndex, match.induction) ||
        !precedingInitialization(block, loopIndex, match.induction) ||
        exprHasSideEffects(*loop.condition->operands[1])) {
        return false;
    }

    std::set<std::string> bodyReads;
    std::set<std::string> bodyWrites;
    collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
    for (const MirExpr* invariant : {loop.condition->operands[1].get(),
                                     match.step.get()}) {
        std::set<std::string> reads;
        collectExprReads(*invariant, reads);
        for (const std::string& read : reads) {
            if (bodyWrites.count(read)) return false;
        }
    }
    return true;
}

bool staticallySafeConstants(const FloorSumPattern& pattern) {
    using Limits = std::numeric_limits<std::int32_t>;
    if (pattern.segments.empty() || pattern.segments.size() > 16 ||
        pattern.multiply <= 0 || pattern.multiply > 4096 ||
        pattern.divisor <= 1 || pattern.divisor > 4096 || pattern.scale < 0 ||
        pattern.scale > pattern.divisor + 1 || pattern.innerModulus < (1 << 20) ||
        pattern.innerModulus > Limits::max() || pattern.outerModulus <= 1 ||
        pattern.outerModulus > Limits::max() ||
        std::llabs(pattern.bias) >= pattern.innerModulus) {
        return false;
    }
    std::int64_t expectedLower = pattern.segments.front().lowerInclusive;
    if (expectedLower < 0) return false;
    for (const AffineSegment& segment : pattern.segments) {
        if (segment.lowerInclusive != expectedLower ||
            segment.lowerInclusive >= segment.upperExclusive) {
            return false;
        }
        expectedLower = segment.upperExclusive;
    }
    if (expectedLower > static_cast<std::int64_t>(Limits::max()) + 1) {
        return false;
    }
    const std::int64_t maximumStepSum =
        (pattern.outerModulus - 1) + (pattern.innerModulus - 1) +
        std::llabs(pattern.bias);
    return maximumStepSum <= Limits::max();
}

bool matchLoop(const MirStmt& block, std::size_t loopIndex,
               FloorSumPattern& pattern) {
    CanonicalReductionLoop match;
    if (!matchCanonicalReductionLoop(block, loopIndex, match)) return false;
    const MirStmt& loop = *block.statements[loopIndex];
    pattern.induction = match.induction;
    if (!matchReductionStore(*match.reduction, pattern.induction, pattern)) {
        return false;
    }
    const MirExpr* initialAccumulator =
        precedingInitialization(block, loopIndex, pattern.accumulator);
    if (!initialAccumulator) return false;
    pattern.begin =
        makeScalarLoad(loop.loc, pattern.induction, Type::intType());
    pattern.end = cloneMirExpr(*loop.condition->operands[1]);
    pattern.step = std::move(match.step);
    pattern.initialAccumulator =
        makeScalarLoad(loop.loc, pattern.accumulator, Type::intType());
    return staticallySafeConstants(pattern);
}

bool affineEvaluationFitsI64(const AffineForm& affine) {
    using WideInteger = __int128_t;
    const WideInteger first = affine.intercept;
    const WideInteger last =
        static_cast<WideInteger>(affine.slope) *
            std::numeric_limits<std::int32_t>::max() +
        affine.intercept;
    const WideInteger minimum = std::min(first, last);
    const WideInteger maximum = std::max(first, last);
    return minimum >= std::numeric_limits<std::int64_t>::min() &&
           maximum <= std::numeric_limits<std::int64_t>::max();
}

bool collectAffineArithmeticValues(const MirExpr& expression,
                                   const std::string& induction,
                                   std::vector<AffineForm>& values,
                                   AffineForm& affine) {
    if (!matchAffineExpression(expression, induction, affine) ||
        !affineEvaluationFitsI64(affine)) {
        return false;
    }
    if (isScalarConst(expression) || scalarLoadName(&expression)) return true;

    if (expression.kind == MirExprKind::Unary && expression.op == "-" &&
        expression.operands.size() == 1) {
        AffineForm operand;
        if (!collectAffineArithmeticValues(*expression.operands[0], induction,
                                           values, operand)) {
            return false;
        }
    } else if (expression.kind == MirExprKind::Binary &&
               expression.operands.size() == 2 &&
               (expression.op == "+" || expression.op == "-")) {
        AffineForm lhs;
        AffineForm rhs;
        if (!collectAffineArithmeticValues(*expression.operands[0], induction,
                                           values, lhs) ||
            !collectAffineArithmeticValues(*expression.operands[1], induction,
                                           values, rhs)) {
            return false;
        }
    } else if (expression.kind == MirExprKind::Binary &&
               expression.operands.size() == 2 && expression.op == "*") {
        const MirExpr* variable = nullptr;
        if (isScalarConst(*expression.operands[0])) {
            variable = expression.operands[1].get();
        } else if (isScalarConst(*expression.operands[1])) {
            variable = expression.operands[0].get();
        }
        AffineForm operand;
        if (!variable || !collectAffineArithmeticValues(
                             *variable, induction, values, operand)) {
            return false;
        }
    } else {
        return false;
    }
    values.push_back(affine);
    return true;
}

bool matchAffineQuotientReduction(const MirStmt& statement,
                                  const std::string& induction,
                                  AffineQuotientPattern& pattern) {
    if (statement.kind != MirStmtKind::Store || !statement.address ||
        !statement.address->indices.empty() || !statement.expr ||
        statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "+" || statement.expr->operands.size() != 2) {
        return false;
    }
    const MirExpr* quotient = nullptr;
    for (std::size_t side = 0; side < 2; ++side) {
        if (isLoadOf(statement.expr->operands[side].get(),
                     statement.address->name)) {
            quotient = statement.expr->operands[1 - side].get();
            break;
        }
    }
    if (!quotient || quotient->kind != MirExprKind::Binary ||
        quotient->op != "/" || quotient->operands.size() != 2 ||
        !isScalarConst(*quotient->operands[1])) {
        return false;
    }
    const std::int64_t divisor = intValue(*quotient->operands[1]);
    AffineForm numerator;
    std::vector<AffineForm> arithmeticValues;
    if (divisor <= 0 ||
        !collectAffineArithmeticValues(*quotient->operands[0], induction,
                                       arithmeticValues, numerator)) {
        return false;
    }
    pattern.accumulator = statement.address->name;
    pattern.numerator = numerator;
    pattern.arithmeticValues = std::move(arithmeticValues);
    pattern.divisor = divisor;
    return true;
}

bool matchAffineQuotientLoop(const MirStmt& block, std::size_t loopIndex,
                             AffineQuotientPattern& pattern) {
    CanonicalReductionLoop match;
    if (!matchCanonicalReductionLoop(block, loopIndex, match) ||
        !matchAffineQuotientReduction(*match.reduction, match.induction,
                                      pattern)) {
        return false;
    }
    const MirStmt& loop = *block.statements[loopIndex];
    const MirExpr* initialAccumulator =
        precedingInitialization(block, loopIndex, pattern.accumulator);
    if (!initialAccumulator) return false;
    pattern.induction = match.induction;
    pattern.begin =
        makeScalarLoad(loop.loc, pattern.induction, Type::intType());
    pattern.end = cloneMirExpr(*loop.condition->operands[1]);
    pattern.step = std::move(match.step);
    pattern.initialAccumulator =
        makeScalarLoad(loop.loc, pattern.accumulator, Type::intType());
    return true;
}

MirExprPtr i64(SourceLocation loc, MirExprPtr expression) {
    return makeCastExpr(loc, "sext", Type::int64Type(), std::move(expression));
}

MirExprPtr buildProgressionGuard(const MirExpr& begin, const MirExpr& end,
                                 const MirExpr& step, SourceLocation loc) {
    MirExprPtr beginNonnegative = makeBinaryExpr(
        loc, ">=", cloneMirExpr(begin), makeIntConst(loc, 0));
    MirExprPtr positiveStep = makeBinaryExpr(
        loc, ">", cloneMirExpr(step), makeIntConst(loc, 0));
    MirExprPtr nonempty = makeBinaryExpr(
        loc, "<", cloneMirExpr(begin), cloneMirExpr(end));
    MirExprPtr finalIncrement = makeBinaryExpr(
        loc, "-",
        makeBinaryExpr(loc, "+", i64(loc, cloneMirExpr(end)),
                       i64(loc, cloneMirExpr(step))),
        makeInt64Const(loc, 1));
    MirExprPtr noInductionOverflow = makeBinaryExpr(
        loc, "<=", std::move(finalIncrement),
        makeInt64Const(loc, std::numeric_limits<std::int32_t>::max()));
    return makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, "&&", std::move(beginNonnegative),
                       std::move(positiveStep)),
        makeBinaryExpr(loc, "&&", std::move(nonempty),
                       std::move(noInductionOverflow)));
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

MirExprPtr affineValue64(SourceLocation loc, const AffineForm& affine,
                         MirExprPtr induction) {
    return makeBinaryExpr(
        loc, "+",
        makeBinaryExpr(loc, "*", makeInt64Const(loc, affine.slope),
                       i64(loc, std::move(induction))),
        makeInt64Const(loc, affine.intercept));
}

MirExprPtr affineInI32Range(SourceLocation loc, const AffineForm& affine,
                            const MirExpr& firstInduction,
                            const MirExpr& lastInduction,
                            bool requireNonnegative) {
    MirExprPtr first =
        affineValue64(loc, affine, cloneMirExpr(firstInduction));
    MirExprPtr last = affineValue64(loc, affine, cloneMirExpr(lastInduction));
    const std::int64_t lower =
        requireNonnegative ? 0 : std::numeric_limits<std::int32_t>::min();
    const std::int64_t upper = std::numeric_limits<std::int32_t>::max();
    return makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(
            loc, "&&",
            makeBinaryExpr(loc, ">=", cloneMirExpr(*first),
                           makeInt64Const(loc, lower)),
            makeBinaryExpr(loc, "<=", std::move(first),
                           makeInt64Const(loc, upper))),
        makeBinaryExpr(
            loc, "&&",
            makeBinaryExpr(loc, ">=", cloneMirExpr(*last),
                           makeInt64Const(loc, lower)),
            makeBinaryExpr(loc, "<=", std::move(last),
                           makeInt64Const(loc, upper))));
}

MirExprPtr buildAffineQuotientGuard(const AffineQuotientPattern& pattern,
                                    SourceLocation loc) {
    MirExprPtr count = makeBinaryExpr(
        loc, "/",
        makeBinaryExpr(
            loc, "-",
            makeBinaryExpr(
                loc, "+",
                makeBinaryExpr(loc, "-", i64(loc, cloneMirExpr(*pattern.end)),
                               i64(loc, cloneMirExpr(*pattern.begin))),
                i64(loc, cloneMirExpr(*pattern.step))),
            makeInt64Const(loc, 1)),
        i64(loc, cloneMirExpr(*pattern.step)));
    MirExprPtr lastInduction = makeBinaryExpr(
        loc, "+", i64(loc, cloneMirExpr(*pattern.begin)),
        makeBinaryExpr(
            loc, "*",
            makeBinaryExpr(loc, "-", cloneMirExpr(*count),
                           makeInt64Const(loc, 1)),
            i64(loc, cloneMirExpr(*pattern.step))));
    MirExprPtr arithmeticInRange = makeIntConst(loc, 1);
    for (const AffineForm& value : pattern.arithmeticValues) {
        arithmeticInRange = makeBinaryExpr(
            loc, "&&", std::move(arithmeticInRange),
            affineInI32Range(loc, value, *pattern.begin, *lastInduction,
                             false));
    }
    MirExprPtr numeratorInRange = affineInI32Range(
        loc, pattern.numerator, *pattern.begin, *lastInduction, true);
    return makeBinaryExpr(
        loc, "&&",
        buildProgressionGuard(*pattern.begin, *pattern.end, *pattern.step, loc),
        makeBinaryExpr(loc, "&&", std::move(arithmeticInRange),
                       std::move(numeratorInRange)));
}

MirExprPtr buildRecurrence(const FloorSumPattern& pattern,
                           SourceLocation loc) {
    auto recurrence = std::make_unique<MirExpr>();
    recurrence->kind = MirExprKind::ArithmeticRecurrence;
    recurrence->loc = loc;
    recurrence->type = Type::intType();
    recurrence->op = "piecewise-affine-signed-mod-sum";
    recurrence->metadata["proof_kind"] =
        "canonical-ap;piecewise-affine-segments;exact-signed-transition";
    recurrence->metadata["affine_segment_count"] =
        std::to_string(pattern.segments.size());
    recurrence->operands.push_back(cloneMirExpr(*pattern.initialAccumulator));
    recurrence->operands.push_back(cloneMirExpr(*pattern.begin));
    recurrence->operands.push_back(cloneMirExpr(*pattern.end));
    recurrence->operands.push_back(cloneMirExpr(*pattern.step));
    for (const AffineSegment& segment : pattern.segments) {
        recurrence->operands.push_back(
            makeInt64Const(loc, segment.lowerInclusive));
        recurrence->operands.push_back(
            makeInt64Const(loc, segment.upperExclusive));
        recurrence->operands.push_back(makeInt64Const(loc, segment.value.slope));
        recurrence->operands.push_back(
            makeInt64Const(loc, segment.value.intercept));
    }
    recurrence->operands.push_back(makeIntConst(loc, pattern.multiply));
    recurrence->operands.push_back(makeIntConst(loc, pattern.divisor));
    recurrence->operands.push_back(makeIntConst(loc, pattern.scale));
    recurrence->operands.push_back(makeIntConst(loc, pattern.innerModulus));
    recurrence->operands.push_back(makeIntConst(loc, pattern.bias));
    recurrence->operands.push_back(makeIntConst(loc, pattern.outerModulus));
    return recurrence;
}

MirExprPtr buildAffineQuotientRecurrence(
    const AffineQuotientPattern& pattern, SourceLocation loc) {
    auto recurrence = std::make_unique<MirExpr>();
    recurrence->kind = MirExprKind::ArithmeticRecurrence;
    recurrence->loc = loc;
    recurrence->type = Type::intType();
    recurrence->op = "affine-floor-sum";
    recurrence->metadata["proof_kind"] =
        "canonical-ap;range-proven-nonnegative-affine-numerator;exact-floor-sum";
    recurrence->operands.push_back(cloneMirExpr(*pattern.initialAccumulator));
    recurrence->operands.push_back(cloneMirExpr(*pattern.begin));
    recurrence->operands.push_back(cloneMirExpr(*pattern.end));
    recurrence->operands.push_back(cloneMirExpr(*pattern.step));
    recurrence->operands.push_back(makeInt64Const(loc, pattern.numerator.slope));
    recurrence->operands.push_back(
        makeInt64Const(loc, pattern.numerator.intercept));
    recurrence->operands.push_back(makeInt64Const(loc, pattern.divisor));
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
            } else {
                AffineQuotientPattern affinePattern;
                if (matchAffineQuotientLoop(block, index, affinePattern)) {
                    auto version = std::make_unique<MirStmt>();
                    version->kind = MirStmtKind::If;
                    version->loc = statement->loc;
                    version->condition =
                        buildAffineQuotientGuard(affinePattern, statement->loc);
                    version->thenStmt = makeScalarStore(
                        statement->loc, affinePattern.accumulator,
                        Type::intType(), buildAffineQuotientRecurrence(affinePattern, statement->loc));
                    version->thenStmt
                        ->metadata["piecewise_affine_floor_sum"] = "fast";
                    version->elseStmt = std::move(statement);
                    version->elseStmt
                        ->metadata["piecewise_affine_floor_sum"] = "fallback";
                    version->metadata["piecewise_affine_floor_sum"] =
                        "runtime-versioned";
                    statement = std::move(version);
                    changed = true;
                }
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
                "piecewise-affine-and-floor-sum-v2";
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(PiecewiseAffineFloorSumPass)

}  // namespace mc::mir_detail
