#include "integer_range.h"

#include <algorithm>
#include <array>
#include <limits>

namespace mc {
namespace {

using WideInteger = __int128_t;

unsigned normalizedBits(unsigned bits) { return bits <= 1 ? 1 : bits <= 32 ? 32
                                                                           : 64; }

WideInteger wideMinimum(unsigned bits) {
    bits = normalizedBits(bits);
    if (bits == 1) return 0;
    return -(WideInteger{1} << (bits - 1));
}

WideInteger wideMaximum(unsigned bits) {
    bits = normalizedBits(bits);
    if (bits == 1) return 1;
    return (WideInteger{1} << (bits - 1)) - 1;
}

IntegerRange boundedWide(unsigned bits, WideInteger lower, WideInteger upper) {
    bits = normalizedBits(bits);
    lower = std::max(lower, wideMinimum(bits));
    upper = std::min(upper, wideMaximum(bits));
    if (lower > upper) return IntegerRange::empty(bits);
    if (lower == wideMinimum(bits) && upper == wideMaximum(bits)) {
        return IntegerRange::top(bits);
    }
    return IntegerRange::bounded(bits, static_cast<std::int64_t>(lower),
                                 static_cast<std::int64_t>(upper));
}

IntegerRange arithmeticWide(unsigned bits, WideInteger lower, WideInteger upper) {
    bits = normalizedBits(bits);
    if (lower < wideMinimum(bits) || upper > wideMaximum(bits)) {
        return IntegerRange::top(bits);
    }
    return boundedWide(bits, lower, upper);
}

WideInteger lowerBound(const IntegerRange& range) {
    return range.isTop() ? wideMinimum(range.bits) : range.lower;
}

WideInteger upperBound(const IntegerRange& range) {
    return range.isTop() ? wideMaximum(range.bits) : range.upper;
}

bool compatible(const IntegerRange& lhs, const IntegerRange& rhs) {
    return normalizedBits(lhs.bits) == normalizedBits(rhs.bits);
}

IntegerRange bitEnvelope(const IntegerRange& lhs, const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    if (lowerBound(lhs) < 0 || lowerBound(rhs) < 0) return IntegerRange::top(lhs.bits);
    WideInteger maximum = std::max(upperBound(lhs), upperBound(rhs));
    WideInteger envelope = 0;
    while (envelope < maximum) envelope = (envelope << 1) | 1;
    return boundedWide(lhs.bits, 0, envelope);
}

}  // namespace

IntegerRange IntegerRange::empty(unsigned bits) {
    return {IntegerRangeKind::Empty, normalizedBits(bits), 0, 0};
}

IntegerRange IntegerRange::top(unsigned bits) {
    return {IntegerRangeKind::Top, normalizedBits(bits), 0, 0};
}

IntegerRange IntegerRange::bounded(unsigned bits, std::int64_t lower,
                                   std::int64_t upper) {
    bits = normalizedBits(bits);
    if (lower > upper) return empty(bits);
    return {IntegerRangeKind::Bounded, bits, lower, upper};
}

IntegerRange IntegerRange::constant(unsigned bits, std::int64_t value) {
    bits = normalizedBits(bits);
    if (static_cast<WideInteger>(value) < wideMinimum(bits) ||
        static_cast<WideInteger>(value) > wideMaximum(bits)) {
        return empty(bits);
    }
    return bounded(bits, value, value);
}

bool IntegerRange::isEmpty() const { return kind == IntegerRangeKind::Empty; }
bool IntegerRange::isTop() const { return kind == IntegerRangeKind::Top; }
bool IntegerRange::isBounded() const { return kind == IntegerRangeKind::Bounded; }
bool IntegerRange::isConstant() const { return isBounded() && lower == upper; }

bool IntegerRange::contains(std::int64_t value) const {
    if (isEmpty()) return false;
    if (isTop()) {
        return static_cast<WideInteger>(value) >= wideMinimum(bits) &&
               static_cast<WideInteger>(value) <= wideMaximum(bits);
    }
    return value >= lower && value <= upper;
}

bool IntegerRange::excludes(std::int64_t value) const {
    return !isEmpty() && !contains(value);
}

bool IntegerRange::isNonnegative() const {
    return !isEmpty() && lowerBound(*this) >= 0;
}

bool IntegerRange::isPositive() const {
    return !isEmpty() && lowerBound(*this) > 0;
}

std::int64_t integerTypeMinimum(unsigned bits) {
    return static_cast<std::int64_t>(wideMinimum(bits));
}

std::int64_t integerTypeMaximum(unsigned bits) {
    return static_cast<std::int64_t>(wideMaximum(bits));
}

IntegerRange joinIntegerRanges(const IntegerRange& lhs,
                               const IntegerRange& rhs) {
    if (lhs.isEmpty()) return rhs;
    if (rhs.isEmpty()) return lhs;
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    return boundedWide(lhs.bits, std::min(lowerBound(lhs), lowerBound(rhs)),
                       std::max(upperBound(lhs), upperBound(rhs)));
}

IntegerRange intersectIntegerRanges(const IntegerRange& lhs,
                                    const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::empty(std::max(lhs.bits, rhs.bits));
    return boundedWide(lhs.bits, std::max(lowerBound(lhs), lowerBound(rhs)),
                       std::min(upperBound(lhs), upperBound(rhs)));
}

IntegerRange addIntegerRanges(const IntegerRange& lhs,
                              const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    return arithmeticWide(lhs.bits, lowerBound(lhs) + lowerBound(rhs),
                          upperBound(lhs) + upperBound(rhs));
}

IntegerRange subtractIntegerRanges(const IntegerRange& lhs,
                                   const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    return arithmeticWide(lhs.bits, lowerBound(lhs) - upperBound(rhs),
                          upperBound(lhs) - lowerBound(rhs));
}

IntegerRange multiplyIntegerRanges(const IntegerRange& lhs,
                                   const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    const std::array<WideInteger, 4> products = {
        lowerBound(lhs) * lowerBound(rhs), lowerBound(lhs) * upperBound(rhs),
        upperBound(lhs) * lowerBound(rhs), upperBound(lhs) * upperBound(rhs)};
    return arithmeticWide(lhs.bits,
                          *std::min_element(products.begin(), products.end()),
                          *std::max_element(products.begin(), products.end()));
}

IntegerRange negateIntegerRange(const IntegerRange& value) {
    if (value.isEmpty()) return value;
    return arithmeticWide(value.bits, -upperBound(value), -lowerBound(value));
}

IntegerRange divideIntegerRanges(const IntegerRange& dividend,
                                 const IntegerRange& divisor) {
    if (dividend.isEmpty() || divisor.isEmpty()) return IntegerRange::empty(dividend.bits);
    if (!compatible(dividend, divisor)) {
        return IntegerRange::top(std::max(dividend.bits, divisor.bits));
    }
    if (dividend.contains(integerTypeMinimum(dividend.bits)) && divisor.contains(-1)) {
        return IntegerRange::top(dividend.bits);
    }
    std::array<std::pair<WideInteger, WideInteger>, 2> divisorSegments = {
        std::pair<WideInteger, WideInteger>{lowerBound(divisor),
                                            std::min<WideInteger>(-1, upperBound(divisor))},
        std::pair<WideInteger, WideInteger>{std::max<WideInteger>(1, lowerBound(divisor)),
                                            upperBound(divisor)}};
    bool found = false;
    WideInteger minimum = 0;
    WideInteger maximum = 0;
    for (const auto& segment : divisorSegments) {
        if (segment.first > segment.second) continue;
        const std::array<WideInteger, 2> numerators = {lowerBound(dividend),
                                                       upperBound(dividend)};
        const std::array<WideInteger, 2> denominators = {segment.first,
                                                         segment.second};
        for (WideInteger numerator : numerators) {
            for (WideInteger denominator : denominators) {
                const WideInteger quotient = numerator / denominator;
                if (!found) {
                    minimum = maximum = quotient;
                    found = true;
                } else {
                    minimum = std::min(minimum, quotient);
                    maximum = std::max(maximum, quotient);
                }
            }
        }
    }
    return found ? boundedWide(dividend.bits, minimum, maximum)
                 : IntegerRange::empty(dividend.bits);
}

IntegerRange remainderIntegerRanges(const IntegerRange& dividend,
                                    const IntegerRange& divisor) {
    if (dividend.isEmpty() || divisor.isEmpty()) return IntegerRange::empty(dividend.bits);
    if (!compatible(dividend, divisor)) {
        return IntegerRange::top(std::max(dividend.bits, divisor.bits));
    }
    WideInteger magnitude = std::max(-lowerBound(divisor), upperBound(divisor));
    if (magnitude <= 0) return IntegerRange::empty(dividend.bits);
    WideInteger limit = magnitude - 1;
    const WideInteger dividendMagnitude =
        std::max(-lowerBound(dividend), upperBound(dividend));
    limit = std::min(limit, dividendMagnitude);
    WideInteger lower = lowerBound(dividend) < 0 ? -limit : 0;
    WideInteger upper = upperBound(dividend) > 0 ? limit : 0;
    return boundedWide(dividend.bits, lower, upper);
}

IntegerRange shiftLeftIntegerRange(const IntegerRange& value,
                                   const IntegerRange& amount) {
    if (value.isEmpty() || amount.isEmpty()) return IntegerRange::empty(value.bits);
    if (!amount.isConstant() || amount.lower < 0 ||
        amount.lower >= static_cast<std::int64_t>(value.bits)) {
        return IntegerRange::top(value.bits);
    }
    if (lowerBound(value) < 0) return IntegerRange::top(value.bits);
    const WideInteger factor = WideInteger{1} << amount.lower;
    return arithmeticWide(value.bits, lowerBound(value) * factor,
                          upperBound(value) * factor);
}

IntegerRange shiftRightIntegerRange(const IntegerRange& value,
                                    const IntegerRange& amount) {
    if (value.isEmpty() || amount.isEmpty()) return IntegerRange::empty(value.bits);
    if (!amount.isConstant() || amount.lower < 0 ||
        amount.lower >= static_cast<std::int64_t>(value.bits)) {
        return IntegerRange::top(value.bits);
    }
    const unsigned shift = static_cast<unsigned>(amount.lower);
    return boundedWide(value.bits,
                       static_cast<std::int64_t>(lowerBound(value)) >> shift,
                       static_cast<std::int64_t>(upperBound(value)) >> shift);
}

IntegerRange bitAndIntegerRanges(const IntegerRange& lhs,
                                 const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty()) return IntegerRange::empty(lhs.bits);
    if (!compatible(lhs, rhs)) return IntegerRange::top(std::max(lhs.bits, rhs.bits));
    const IntegerRange* mask = rhs.isConstant() && rhs.lower >= 0 ? &rhs : nullptr;
    if (!mask && lhs.isConstant() && lhs.lower >= 0) mask = &lhs;
    if (mask) return boundedWide(lhs.bits, 0, mask->lower);
    return bitEnvelope(lhs, rhs);
}

IntegerRange bitOrIntegerRanges(const IntegerRange& lhs,
                                const IntegerRange& rhs) {
    return bitEnvelope(lhs, rhs);
}

IntegerRange bitXorIntegerRanges(const IntegerRange& lhs,
                                 const IntegerRange& rhs) {
    return bitEnvelope(lhs, rhs);
}

std::optional<bool> compareIntegerRanges(const std::string& predicate,
                                         const IntegerRange& lhs,
                                         const IntegerRange& rhs) {
    if (lhs.isEmpty() || rhs.isEmpty() || !compatible(lhs, rhs)) return std::nullopt;
    const WideInteger lhsLower = lowerBound(lhs);
    const WideInteger lhsUpper = upperBound(lhs);
    const WideInteger rhsLower = lowerBound(rhs);
    const WideInteger rhsUpper = upperBound(rhs);
    if (predicate == "==") {
        if (lhsUpper < rhsLower || rhsUpper < lhsLower) return false;
        if (lhs.isConstant() && rhs.isConstant()) return lhs.lower == rhs.lower;
    } else if (predicate == "!=") {
        if (lhsUpper < rhsLower || rhsUpper < lhsLower) return true;
        if (lhs.isConstant() && rhs.isConstant()) return lhs.lower != rhs.lower;
    } else if (predicate == "<") {
        if (lhsUpper < rhsLower) return true;
        if (lhsLower >= rhsUpper) return false;
    } else if (predicate == "<=") {
        if (lhsUpper <= rhsLower) return true;
        if (lhsLower > rhsUpper) return false;
    } else if (predicate == ">") {
        if (lhsLower > rhsUpper) return true;
        if (lhsUpper <= rhsLower) return false;
    } else if (predicate == ">=") {
        if (lhsLower >= rhsUpper) return true;
        if (lhsUpper < rhsLower) return false;
    }
    return std::nullopt;
}

}  // namespace mc
