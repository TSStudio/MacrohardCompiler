#include "mir_pass_arithmetic_recurrence_internal.h"
#include "mir_piecewise_affine.h"

namespace mc::mir_detail::recurrence_detail {
namespace {

bool exactIntegerValue(const MirExpr* expression, std::int64_t& value) {
    if (!expression || !expression->type.isScalar() ||
        (expression->type.scalar != ScalarKind::Int &&
         expression->type.scalar != ScalarKind::Int64)) {
        return false;
    }
    if (isScalarConst(*expression)) {
        value = intValue(*expression);
        return true;
    }
    const IntegerRange range = integerRangeOf(*expression);
    if (!range.isBounded() || range.lower != range.upper) return false;
    value = range.lower;
    return true;
}

const MirExpr* canonicalBoundExpression(const MirStmt& loop,
                                        const std::string& induction) {
    if (!loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2) {
        return nullptr;
    }
    if (isLoadOf(loop.condition->operands[0].get(), induction)) {
        return loop.condition->operands[1].get();
    }
    if (isLoadOf(loop.condition->operands[1].get(), induction)) {
        return loop.condition->operands[0].get();
    }
    return nullptr;
}

bool constantCanonicalTripCount(const MirStmt& loop,
                                const ArithmeticRecurrenceProof& proof,
                                std::int64_t& lower, std::int64_t& step,
                                std::int64_t& count,
                                std::int64_t& finalInduction) {
    auto canonical = loop.metadata.find("canonical");
    auto lowerText = loop.metadata.find("lower");
    auto upperText = loop.metadata.find("upper");
    auto stepText = loop.metadata.find("step");
    auto boundOp = loop.metadata.find("bound_op");
    std::int64_t upper = 0;
    const std::string* induction = proof.state("induction");
    if (canonical == loop.metadata.end() || canonical->second != "true" ||
        lowerText == loop.metadata.end() || upperText == loop.metadata.end() ||
        stepText == loop.metadata.end() || boundOp == loop.metadata.end() ||
        !induction) {
        return false;
    }
    if (!parseExactInt(stepText->second, step)) {
        if (!exactIntegerValue(proof.expression("step_value"), step)) {
            return false;
        }
        auto sign = proof.facts.find("step_sign");
        if (sign != proof.facts.end() && sign->second == "-") {
            if (step == std::numeric_limits<std::int64_t>::min()) return false;
            step = -step;
        }
    }
    if (step == 0) return false;
    if (!parseExactInt(lowerText->second, lower) &&
        !exactIntegerValue(proof.expression("initial_induction"), lower)) {
        return false;
    }
    if (!parseExactInt(upperText->second, upper) &&
        !exactIntegerValue(canonicalBoundExpression(loop, *induction), upper)) {
        return false;
    }

    const std::string& op = boundOp->second;
    __int128 trips = 0;
    if (op == "<" || op == "<=") {
        if (step < 0) return false;
        const __int128 distance = static_cast<__int128>(upper) - lower;
        if (op == "<") {
            if (distance > 0) trips = (distance + step - 1) / step;
        } else if (distance >= 0) {
            trips = distance / step + 1;
        }
    } else if (op == ">" || op == ">=") {
        if (step > 0) return false;
        const __int128 magnitude = -static_cast<__int128>(step);
        const __int128 distance = static_cast<__int128>(lower) - upper;
        if (op == ">") {
            if (distance > 0) trips = (distance + magnitude - 1) / magnitude;
        } else if (distance >= 0) {
            trips = distance / magnitude + 1;
        }
    } else {
        return false;
    }
    if (trips < 0 || trips > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }

    const __int128 final = static_cast<__int128>(lower) + trips * step;
    if (final < std::numeric_limits<std::int32_t>::min() ||
        final > std::numeric_limits<std::int32_t>::max()) {
        return false;
    }
    count = static_cast<std::int64_t>(trips);
    finalInduction = static_cast<std::int64_t>(final);
    return true;
}

std::int32_t wrapI32(__int128 value) {
    constexpr __int128 kModulus = __int128{1} << 32;
    value %= kModulus;
    if (value < 0) value += kModulus;
    const std::uint32_t bits = static_cast<std::uint32_t>(value);
    if (bits <= static_cast<std::uint32_t>(
                    std::numeric_limits<std::int32_t>::max())) {
        return static_cast<std::int32_t>(bits);
    }
    return static_cast<std::int32_t>(
        static_cast<std::int64_t>(bits) - (std::int64_t{1} << 32));
}

std::uint32_t multiplyModuloI32(std::uint32_t lhs, std::uint32_t rhs) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(lhs) * rhs);
}

std::uint32_t triangularModuloI32(std::uint64_t count) {
    std::uint64_t lhs = count;
    std::uint64_t rhs = count - 1;
    if ((lhs & 1U) == 0) {
        lhs /= 2;
    } else {
        rhs /= 2;
    }
    return multiplyModuloI32(static_cast<std::uint32_t>(lhs),
                             static_cast<std::uint32_t>(rhs));
}

}  // namespace

MirStmtPtr buildConstantAffineReductionClosedForm(
    const MirStmt& loop, const ArithmeticRecurrenceProof& proof) {
    const std::string* accumulator = proof.state("accumulator");
    const std::string* induction = proof.state("induction");
    const MirExpr* contribution = proof.expression("contribution");
    auto operation = proof.facts.find("operation");
    if (proof.kind != ArithmeticRecurrenceKind::ChecksumReduction ||
        !accumulator || !induction || !contribution ||
        operation == proof.facts.end() || operation->second != "+" ||
        contribution->type != Type::intType()) {
        return nullptr;
    }
    const MirExpr* bound = canonicalBoundExpression(loop, *induction);
    const MirExpr* stepValue = proof.expression("step_value");
    if (!bound || exprHasSideEffects(*bound) ||
        exprReadsName(bound, *accumulator) ||
        exprReadsName(bound, *induction) ||
        (stepValue &&
         (exprHasSideEffects(*stepValue) ||
          exprReadsName(stepValue, *accumulator) ||
          exprReadsName(stepValue, *induction)))) {
        return nullptr;
    }

    AffineForm affine;
    std::int64_t lower = 0;
    std::int64_t step = 0;
    std::int64_t count = 0;
    std::int64_t finalInduction = 0;
    if (!matchAffineExpression(*contribution, *induction, affine) ||
        !constantCanonicalTripCount(loop, proof, lower, step, count,
                                    finalInduction)) {
        return nullptr;
    }

    // Sum f(lower + k*step) in Z/(2^32), matching each sequential i32 add.
    const __int128 first =
        static_cast<__int128>(affine.slope) * lower + affine.intercept;
    const __int128 delta = static_cast<__int128>(affine.slope) * step;
    const std::uint32_t firstBits =
        static_cast<std::uint32_t>(wrapI32(first));
    const std::uint32_t deltaBits =
        static_cast<std::uint32_t>(wrapI32(delta));
    const std::uint32_t linearBits = multiplyModuloI32(
        static_cast<std::uint32_t>(count), firstBits);
    const std::uint32_t progressionBits = multiplyModuloI32(
        triangularModuloI32(static_cast<std::uint64_t>(count)), deltaBits);
    const std::int32_t wrappedSum = wrapI32(
        static_cast<std::uint32_t>(linearBits + progressionBits));

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loop.loc;
    replacement->metadata = loop.metadata;
    replacement->metadata["arithmetic_recurrence_collapsed"] = "true";
    replacement->metadata["recurrence_closed_form"] =
        "constant-trip-affine-additive-reduction";
    replacement->metadata["recurrence_affine_slope"] =
        std::to_string(affine.slope);
    replacement->metadata["recurrence_affine_intercept"] =
        std::to_string(affine.intercept);
    replacement->metadata["recurrence_trip_count"] = std::to_string(count);

    MirExprPtr finalAccumulator = makeBinaryExpr(
        loop.loc, "+",
        makeScalarLoad(loop.loc, *accumulator, Type::intType()),
        makeIntConst(loop.loc, wrappedSum));
    replacement->statements.push_back(makeScalarStore(
        loop.loc, *accumulator, Type::intType(),
        std::move(finalAccumulator)));
    replacement->statements.push_back(
        makeScalarStore(loop.loc, *induction, Type::intType(),
                        makeIntConst(loop.loc, finalInduction)));
    return replacement;
}

}  // namespace mc::mir_detail::recurrence_detail
