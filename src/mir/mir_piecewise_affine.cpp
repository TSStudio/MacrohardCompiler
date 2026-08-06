#include "mir_piecewise_affine.h"

#include <algorithm>
#include <limits>

#include "mir_pass_support.h"
#include "mir_range_analysis.h"

namespace mc::mir_detail {
namespace {

using WideInteger = __int128_t;

constexpr std::int64_t kDomainLower = 0;
constexpr std::int64_t kDomainUpper =
    static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) + 1;

bool checkedNarrow(WideInteger value, std::int64_t& result) {
    if (value < std::numeric_limits<std::int64_t>::min() ||
        value > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }
    result = static_cast<std::int64_t>(value);
    return true;
}

bool combineAffine(const AffineForm& lhs, const AffineForm& rhs,
                   std::int64_t rhsSign, AffineForm& result) {
    return checkedNarrow(static_cast<WideInteger>(lhs.slope) +
                             static_cast<WideInteger>(rhsSign) * rhs.slope,
                         result.slope) &&
           checkedNarrow(static_cast<WideInteger>(lhs.intercept) +
                             static_cast<WideInteger>(rhsSign) * rhs.intercept,
                         result.intercept);
}

bool scaleAffine(const AffineForm& input, std::int64_t factor,
                 AffineForm& result) {
    return checkedNarrow(static_cast<WideInteger>(input.slope) * factor,
                         result.slope) &&
           checkedNarrow(static_cast<WideInteger>(input.intercept) * factor,
                         result.intercept);
}

WideInteger evaluate(const AffineForm& affine, std::int64_t induction) {
    return static_cast<WideInteger>(affine.slope) * induction +
           affine.intercept;
}

bool globallySafeI32(const AffineForm& affine, std::int64_t domainLower,
                     std::int64_t domainUpper) {
    const WideInteger first = evaluate(affine, domainLower);
    const WideInteger last = evaluate(affine, domainUpper - 1);
    const WideInteger minimum = std::min(first, last);
    const WideInteger maximum = std::max(first, last);
    return minimum >= std::numeric_limits<std::int32_t>::min() &&
           maximum <= std::numeric_limits<std::int32_t>::max();
}

bool matchGloballySafeAffine(const MirExpr& expression,
                             const std::string& induction,
                             std::int64_t domainLower,
                             std::int64_t domainUpper,
                             AffineForm& affine) {
    if (!matchAffineExpression(expression, induction, affine) ||
        !globallySafeI32(affine, domainLower, domainUpper)) {
        return false;
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2) {
        return true;
    }
    AffineForm ignored;
    if (expression.op == "+" || expression.op == "-") {
        return matchGloballySafeAffine(*expression.operands[0], induction,
                                       domainLower, domainUpper, ignored) &&
               matchGloballySafeAffine(*expression.operands[1], induction,
                                       domainLower, domainUpper, ignored);
    }
    if (expression.op != "*") return true;
    const MirExpr* variable = nullptr;
    if (isScalarConst(*expression.operands[0])) {
        variable = expression.operands[1].get();
    } else if (isScalarConst(*expression.operands[1])) {
        variable = expression.operands[0].get();
    }
    return variable &&
           matchGloballySafeAffine(*variable, induction, domainLower,
                                   domainUpper, ignored);
}

bool sameExpression(const MirExpr& lhs, const MirExpr& rhs) {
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
    if (maximumOnTrue && sameExpression(*selected, *second) &&
        sameExpression(*rejected, *first)) {
        lhs = first;
        rhs = second;
        return true;
    }
    if (maximumOnFalse && sameExpression(*selected, *first) &&
        sameExpression(*rejected, *second)) {
        lhs = first;
        rhs = second;
        return true;
    }
    return false;
}

void appendSegment(std::vector<AffineSegment>& segments,
                   std::int64_t lower, std::int64_t upper,
                   const AffineForm& value) {
    if (lower >= upper) return;
    if (!segments.empty() &&
        segments.back().upperExclusive == lower &&
        segments.back().value.slope == value.slope &&
        segments.back().value.intercept == value.intercept) {
        segments.back().upperExclusive = upper;
        return;
    }
    segments.push_back({lower, upper, value});
}

void appendMaximumOnInterval(std::vector<AffineSegment>& result,
                             std::int64_t lower, std::int64_t upper,
                             const AffineForm& lhs,
                             const AffineForm& rhs) {
    const auto lhsWins = [&](std::int64_t induction) {
        return evaluate(lhs, induction) >= evaluate(rhs, induction);
    };
    const bool firstWins = lhsWins(lower);
    const bool lastWins = lhsWins(upper - 1);
    if (firstWins == lastWins) {
        appendSegment(result, lower, upper, firstWins ? lhs : rhs);
        return;
    }

    std::int64_t low = lower;
    std::int64_t high = upper;
    if (!firstWins && lastWins) {
        while (low < high) {
            const std::int64_t middle = low + (high - low) / 2;
            if (lhsWins(middle)) {
                high = middle;
            } else {
                low = middle + 1;
            }
        }
        appendSegment(result, lower, low, rhs);
        appendSegment(result, low, upper, lhs);
        return;
    }

    while (low < high) {
        const std::int64_t middle = low + (high - low) / 2;
        if (!lhsWins(middle)) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    appendSegment(result, lower, low, lhs);
    appendSegment(result, low, upper, rhs);
}

bool mergeMaximum(const std::vector<AffineSegment>& lhs,
                  const std::vector<AffineSegment>& rhs,
                  std::int64_t domainLower, std::int64_t domainUpper,
                  std::vector<AffineSegment>& result) {
    std::size_t left = 0;
    std::size_t right = 0;
    while (left < lhs.size() && right < rhs.size()) {
        const std::int64_t lower =
            std::max(lhs[left].lowerInclusive, rhs[right].lowerInclusive);
        const std::int64_t upper =
            std::min(lhs[left].upperExclusive, rhs[right].upperExclusive);
        appendMaximumOnInterval(result, lower, upper, lhs[left].value,
                                rhs[right].value);
        if (lhs[left].upperExclusive == upper) ++left;
        if (rhs[right].upperExclusive == upper) ++right;
    }
    return !result.empty() && result.front().lowerInclusive == domainLower &&
           result.back().upperExclusive == domainUpper;
}

bool transformSegments(const std::vector<AffineSegment>& input,
                       std::int64_t scale, std::int64_t offset,
                       std::vector<AffineSegment>& output) {
    output.clear();
    for (const AffineSegment& segment : input) {
        AffineForm transformed;
        if (!checkedNarrow(
                static_cast<WideInteger>(scale) * segment.value.slope,
                transformed.slope) ||
            !checkedNarrow(
                static_cast<WideInteger>(scale) * segment.value.intercept +
                    offset,
                transformed.intercept)) {
            return false;
        }
        const WideInteger first =
            evaluate(transformed, segment.lowerInclusive);
        const WideInteger last =
            evaluate(transformed, segment.upperExclusive - 1);
        if (std::min(first, last) <
                std::numeric_limits<std::int32_t>::min() ||
            std::max(first, last) >
                std::numeric_limits<std::int32_t>::max()) {
            return false;
        }
        appendSegment(output, segment.lowerInclusive, segment.upperExclusive,
                      transformed);
    }
    return !output.empty();
}

bool matchPiecewiseAffineInDomain(const MirExpr& expression,
                                  const std::string& induction,
                                  std::int64_t domainLower,
                                  std::int64_t domainUpper,
                                  std::vector<AffineSegment>& segments);

bool matchPiecewiseTransform(const MirExpr& expression,
                             const std::string& induction,
                             std::int64_t domainLower,
                             std::int64_t domainUpper,
                             std::vector<AffineSegment>& segments) {
    const MirExpr* source = nullptr;
    std::int64_t scale = 1;
    std::int64_t offset = 0;
    if (expression.kind == MirExprKind::Unary && expression.op == "-" &&
        expression.operands.size() == 1) {
        source = expression.operands[0].get();
        scale = -1;
    } else if (expression.kind == MirExprKind::Binary &&
               expression.operands.size() == 2) {
        const MirExpr& lhs = *expression.operands[0];
        const MirExpr& rhs = *expression.operands[1];
        if (expression.op == "+" && isScalarConst(lhs)) {
            source = &rhs;
            offset = intValue(lhs);
        } else if (expression.op == "+" && isScalarConst(rhs)) {
            source = &lhs;
            offset = intValue(rhs);
        } else if (expression.op == "-" && isScalarConst(lhs)) {
            source = &rhs;
            scale = -1;
            offset = intValue(lhs);
        } else if (expression.op == "-" && isScalarConst(rhs)) {
            source = &lhs;
            offset = -intValue(rhs);
        } else if (expression.op == "*" && isScalarConst(lhs)) {
            source = &rhs;
            scale = intValue(lhs);
        } else if (expression.op == "*" && isScalarConst(rhs)) {
            source = &lhs;
            scale = intValue(rhs);
        }
    }
    if (!source) return false;
    std::vector<AffineSegment> sourceSegments;
    return matchPiecewiseAffineInDomain(*source, induction, domainLower,
                                        domainUpper, sourceSegments) &&
           transformSegments(sourceSegments, scale, offset, segments);
}

void collectInductionRange(const MirExpr& expression,
                           const std::string& induction,
                           IntegerRange& range, bool& found) {
    const std::string* scalar = scalarLoadName(&expression);
    if (scalar && *scalar == induction) {
        IntegerRange loadRange = integerRangeFromMetadata(expression);
        if (!loadRange.isEmpty() && !loadRange.isTop()) {
            range = found ? intersectIntegerRanges(range, loadRange)
                          : loadRange;
            found = true;
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        collectInductionRange(*operand, induction, range, found);
    }
}

bool inductionDomain(const MirExpr& expression, const std::string& induction,
                     std::int64_t& lower, std::int64_t& upper) {
    IntegerRange range = IntegerRange::top(32);
    bool found = false;
    collectInductionRange(expression, induction, range, found);
    range = intersectIntegerRanges(
        range, IntegerRange::bounded(32, kDomainLower, kDomainUpper - 1));
    if (range.isEmpty()) return false;
    lower = range.lower;
    upper = range.upper + 1;
    return upper > lower;
}

bool matchPiecewiseAffineInDomain(const MirExpr& expression,
                                  const std::string& induction,
                                  std::int64_t domainLower,
                                  std::int64_t domainUpper,
                                  std::vector<AffineSegment>& segments) {
    AffineForm affine;
    if (matchGloballySafeAffine(expression, induction, domainLower,
                                domainUpper, affine)) {
        segments = {{domainLower, domainUpper, affine}};
        return true;
    }
    if (matchPiecewiseTransform(expression, induction, domainLower,
                                domainUpper, segments)) {
        return true;
    }

    const MirExpr* lhs = nullptr;
    const MirExpr* rhs = nullptr;
    if (!matchMaximum(expression, lhs, rhs)) return false;
    std::vector<AffineSegment> leftSegments;
    std::vector<AffineSegment> rightSegments;
    if (!matchPiecewiseAffineInDomain(*lhs, induction, domainLower,
                                      domainUpper, leftSegments) ||
        !matchPiecewiseAffineInDomain(*rhs, induction, domainLower,
                                      domainUpper, rightSegments)) {
        return false;
    }
    std::vector<AffineSegment> merged;
    if (!mergeMaximum(leftSegments, rightSegments, domainLower, domainUpper,
                      merged)) {
        return false;
    }
    segments = std::move(merged);
    return true;
}

}  // namespace

bool matchAffineExpression(const MirExpr& expression,
                           const std::string& induction,
                           AffineForm& affine) {
    if (isScalarConst(expression)) {
        affine = {0, intValue(expression)};
        return true;
    }
    const std::string* scalar = scalarLoadName(&expression);
    if (scalar) {
        if (*scalar != induction) return false;
        affine = {1, 0};
        return true;
    }
    if (expression.kind == MirExprKind::Unary && expression.op == "-" &&
        expression.operands.size() == 1) {
        AffineForm operand;
        return matchAffineExpression(*expression.operands[0], induction,
                                     operand) &&
               scaleAffine(operand, -1, affine);
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2) {
        return false;
    }
    if (expression.op == "+" || expression.op == "-") {
        AffineForm lhs;
        AffineForm rhs;
        return matchAffineExpression(*expression.operands[0], induction,
                                     lhs) &&
               matchAffineExpression(*expression.operands[1], induction,
                                     rhs) &&
               combineAffine(lhs, rhs, expression.op == "+" ? 1 : -1,
                             affine);
    }
    if (expression.op != "*") return false;
    if (isScalarConst(*expression.operands[0])) {
        AffineForm value;
        return matchAffineExpression(*expression.operands[1], induction,
                                     value) &&
               scaleAffine(value, intValue(*expression.operands[0]), affine);
    }
    if (isScalarConst(*expression.operands[1])) {
        AffineForm value;
        return matchAffineExpression(*expression.operands[0], induction,
                                     value) &&
               scaleAffine(value, intValue(*expression.operands[1]), affine);
    }
    return false;
}

bool matchPiecewiseAffine(const MirExpr& expression,
                          const std::string& induction,
                          std::vector<AffineSegment>& segments) {
    std::int64_t domainLower = kDomainLower;
    std::int64_t domainUpper = kDomainUpper;
    if (!inductionDomain(expression, induction, domainLower, domainUpper)) {
        return false;
    }
    return matchPiecewiseAffineInDomain(expression, induction, domainLower,
                                        domainUpper, segments);
}

bool sameAffineSegments(const std::vector<AffineSegment>& lhs,
                        const std::vector<AffineSegment>& rhs) {
    if (lhs.size() != rhs.size()) return false;
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].lowerInclusive != rhs[index].lowerInclusive ||
            lhs[index].upperExclusive != rhs[index].upperExclusive ||
            lhs[index].value.slope != rhs[index].value.slope ||
            lhs[index].value.intercept != rhs[index].value.intercept) {
            return false;
        }
    }
    return true;
}

}  // namespace mc::mir_detail
