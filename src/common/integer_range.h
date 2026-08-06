#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace mc {

enum class IntegerRangeKind {
    Empty,
    Bounded,
    Top,
};

struct IntegerRange {
    IntegerRangeKind kind = IntegerRangeKind::Empty;
    unsigned bits = 32;
    std::int64_t lower = 0;
    std::int64_t upper = 0;

    static IntegerRange empty(unsigned bits = 32);
    static IntegerRange top(unsigned bits = 32);
    static IntegerRange bounded(unsigned bits, std::int64_t lower,
                                std::int64_t upper);
    static IntegerRange constant(unsigned bits, std::int64_t value);

    bool isEmpty() const;
    bool isTop() const;
    bool isBounded() const;
    bool isConstant() const;
    bool contains(std::int64_t value) const;
    bool excludes(std::int64_t value) const;
    bool isNonnegative() const;
    bool isPositive() const;
};

std::int64_t integerTypeMinimum(unsigned bits);
std::int64_t integerTypeMaximum(unsigned bits);

IntegerRange joinIntegerRanges(const IntegerRange& lhs,
                               const IntegerRange& rhs);
IntegerRange intersectIntegerRanges(const IntegerRange& lhs,
                                    const IntegerRange& rhs);
IntegerRange addIntegerRanges(const IntegerRange& lhs,
                              const IntegerRange& rhs);
IntegerRange subtractIntegerRanges(const IntegerRange& lhs,
                                   const IntegerRange& rhs);
IntegerRange multiplyIntegerRanges(const IntegerRange& lhs,
                                   const IntegerRange& rhs);
IntegerRange negateIntegerRange(const IntegerRange& value);
IntegerRange divideIntegerRanges(const IntegerRange& dividend,
                                 const IntegerRange& divisor);
IntegerRange remainderIntegerRanges(const IntegerRange& dividend,
                                    const IntegerRange& divisor);
IntegerRange shiftLeftIntegerRange(const IntegerRange& value,
                                   const IntegerRange& amount);
IntegerRange shiftRightIntegerRange(const IntegerRange& value,
                                    const IntegerRange& amount);
IntegerRange bitAndIntegerRanges(const IntegerRange& lhs,
                                 const IntegerRange& rhs);
IntegerRange bitOrIntegerRanges(const IntegerRange& lhs,
                                const IntegerRange& rhs);
IntegerRange bitXorIntegerRanges(const IntegerRange& lhs,
                                 const IntegerRange& rhs);

std::optional<bool> compareIntegerRanges(const std::string& predicate,
                                         const IntegerRange& lhs,
                                         const IntegerRange& rhs);

}  // namespace mc
