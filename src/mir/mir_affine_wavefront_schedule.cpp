#include "mir_affine_wavefront_schedule.h"

#include <algorithm>
#include <limits>
#include <numeric>
#include <sstream>

namespace mc::mir_detail {
namespace {

using WideInteger = __int128_t;

struct Fraction {
    std::int64_t numerator = 0;
    std::int64_t denominator = 1;
};

int lexicographicDirection(const std::vector<std::int64_t>& dependence) {
    for (std::int64_t distance : dependence) {
        if (distance < 0) return -1;
        if (distance > 0) return 1;
    }
    return 0;
}

std::int64_t floorDivide(std::int64_t value, std::int64_t divisor) {
    std::int64_t quotient = value / divisor;
    const std::int64_t remainder = value % divisor;
    if (remainder != 0 && value < 0) --quotient;
    return quotient;
}

bool pointScheduleIsLegal(
    const std::vector<std::vector<std::int64_t>>& dependences,
    const std::vector<std::size_t>& axes,
    const std::vector<std::int64_t>& weights,
    std::size_t& maximumFrontierDistance) {
    maximumFrontierDistance = 0;
    for (const std::vector<std::int64_t>& dependence : dependences) {
        if (lexicographicDirection(dependence) > 0) continue;
        WideInteger distance = 0;
        bool movesBetweenTasks = false;
        for (std::size_t index = 0; index < axes.size(); ++index) {
            distance += static_cast<WideInteger>(weights[index]) *
                        dependence[axes[index]];
            movesBetweenTasks |= dependence[axes[index]] != 0;
        }
        if (distance > 0 || (distance == 0 && movesBetweenTasks)) return false;
        if (distance < 0) {
            const WideInteger magnitude = -distance;
            if (magnitude >
                static_cast<WideInteger>(
                    std::numeric_limits<std::size_t>::max())) {
                return false;
            }
            maximumFrontierDistance =
                std::max(maximumFrontierDistance,
                         static_cast<std::size_t>(magnitude));
        }
    }
    return true;
}

bool tiledScheduleIsLegal(
    const std::vector<std::vector<std::int64_t>>& dependences,
    const std::vector<std::size_t>& axes,
    const std::vector<std::int64_t>& weights, int tileSize) {
    for (const std::vector<std::int64_t>& dependence : dependences) {
        if (lexicographicDirection(dependence) > 0) continue;
        WideInteger maximumTileDistance = 0;
        bool maximumMovesBetweenTasks = false;
        for (std::size_t index = 0; index < axes.size(); ++index) {
            const std::int64_t pointDistance = dependence[axes[index]];
            const std::int64_t tileDistance = floorDivide(
                static_cast<std::int64_t>(tileSize - 1) + pointDistance, tileSize);
            maximumTileDistance +=
                static_cast<WideInteger>(weights[index]) * tileDistance;
            maximumMovesBetweenTasks |= tileDistance != 0;
        }
        if (maximumTileDistance > 0 ||
            (maximumTileDistance == 0 && maximumMovesBetweenTasks)) {
            return false;
        }
    }
    return true;
}

int largestLegalTile(
    const std::vector<std::vector<std::int64_t>>& dependences,
    const std::vector<std::size_t>& axes,
    const std::vector<std::int64_t>& weights, int preferredTileSize) {
    int tileSize = preferredTileSize;
    while (tileSize > 1 &&
           !tiledScheduleIsLegal(dependences, axes, weights, tileSize)) {
        tileSize /= 2;
    }
    return tiledScheduleIsLegal(dependences, axes, weights, tileSize) ? tileSize
                                                                      : 0;
}

Fraction reducedFraction(std::int64_t numerator, std::int64_t denominator) {
    const std::int64_t divisor = std::gcd(numerator, denominator);
    return {numerator / divisor, denominator / divisor};
}

bool fractionLess(const Fraction& left, const Fraction& right) {
    return static_cast<WideInteger>(left.numerator) * right.denominator <
           static_cast<WideInteger>(right.numerator) * left.denominator;
}

bool pairWeights(const std::vector<std::vector<std::int64_t>>& dependences,
                 std::size_t firstAxis, std::size_t secondAxis,
                 std::vector<std::int64_t>& weights) {
    Fraction lower{0, 1};
    Fraction upper;
    bool hasUpper = false;
    for (const std::vector<std::int64_t>& dependence : dependences) {
        if (lexicographicDirection(dependence) > 0) continue;
        const std::int64_t first = dependence[firstAxis];
        const std::int64_t second = dependence[secondAxis];
        if (first == 0) {
            if (second > 0) return false;
            continue;
        }
        if (first > 0) {
            if (second >= 0) return false;
            const Fraction bound = reducedFraction(-second, first);
            if (!hasUpper || fractionLess(bound, upper)) {
                upper = bound;
                hasUpper = true;
            }
            continue;
        }
        if (second > 0) {
            const Fraction bound = reducedFraction(second, -first);
            if (fractionLess(lower, bound)) lower = bound;
        }
    }
    if (hasUpper && !fractionLess(lower, upper)) return false;

    WideInteger numerator = 0;
    WideInteger denominator = 1;
    if (hasUpper) {
        numerator = static_cast<WideInteger>(lower.numerator) +
                    upper.numerator;
        denominator = static_cast<WideInteger>(lower.denominator) +
                      upper.denominator;
    } else {
        numerator = lower.numerator / lower.denominator + 1;
    }
    if (numerator <= 0 ||
        numerator > std::numeric_limits<std::int64_t>::max() ||
        denominator > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }
    weights = {static_cast<std::int64_t>(numerator),
               static_cast<std::int64_t>(denominator)};
    return true;
}

bool makeSchedule(
    const std::vector<std::vector<std::int64_t>>& dependences,
    std::vector<std::size_t> axes, std::vector<std::int64_t> weights,
    int preferredTileSize, AffineWavefrontSchedule& schedule) {
    std::size_t maximumDistance = 0;
    if (!pointScheduleIsLegal(dependences, axes, weights, maximumDistance)) {
        return false;
    }
    const int tileSize =
        largestLegalTile(dependences, axes, weights, preferredTileSize);
    if (tileSize == 0) return false;
    schedule.axes = std::move(axes);
    schedule.weights = std::move(weights);
    schedule.maximumFrontierDistance = maximumDistance;
    schedule.tileSize = tileSize;
    return true;
}

bool lexicographicWeights(
    const std::vector<std::vector<std::int64_t>>& dependences,
    std::size_t rank, std::vector<std::int64_t>& weights) {
    weights.assign(rank, 1);
    for (std::size_t reversed = rank - 1; reversed-- > 0;) {
        WideInteger required = 1;
        for (const std::vector<std::int64_t>& dependence : dependences) {
            if (lexicographicDirection(dependence) >= 0) continue;
            bool earlierZero = true;
            for (std::size_t axis = 0; axis < reversed; ++axis) {
                earlierZero &= dependence[axis] == 0;
            }
            if (!earlierZero || dependence[reversed] >= 0) continue;
            WideInteger suffix = 0;
            for (std::size_t axis = reversed + 1; axis < rank; ++axis) {
                suffix += static_cast<WideInteger>(weights[axis]) *
                          dependence[axis];
            }
            if (suffix >= 0) {
                required = std::max(
                    required,
                    suffix / static_cast<WideInteger>(-dependence[reversed]) +
                        1);
            }
        }
        if (required > std::numeric_limits<std::int64_t>::max()) return false;
        weights[reversed] = static_cast<std::int64_t>(required);
    }
    return true;
}

std::string encode(const std::vector<std::size_t>& values) {
    std::ostringstream stream;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0) stream << ',';
        stream << values[index];
    }
    return stream.str();
}

std::string encode(const std::vector<std::int64_t>& values) {
    std::ostringstream stream;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0) stream << ',';
        stream << values[index];
    }
    return stream.str();
}

}  // namespace

bool proveAffineWavefrontSchedule(
    const std::vector<std::vector<std::int64_t>>& dependences,
    std::size_t rank, int preferredTileSize,
    AffineWavefrontSchedule& schedule) {
    if (rank < 2 || dependences.empty() || preferredTileSize <= 0 ||
        (preferredTileSize & (preferredTileSize - 1)) != 0) {
        return false;
    }
    for (const std::vector<std::int64_t>& dependence : dependences) {
        if (dependence.size() != rank) return false;
    }

    bool foundPair = false;
    AffineWavefrontSchedule bestPair;
    for (std::size_t first = 0; first < rank; ++first) {
        for (std::size_t second = first + 1; second < rank; ++second) {
            std::vector<std::int64_t> weights;
            if (!pairWeights(dependences, first, second, weights)) continue;
            AffineWavefrontSchedule candidate;
            if (!makeSchedule(dependences, {first, second}, std::move(weights),
                              preferredTileSize, candidate)) {
                continue;
            }
            const auto better = [](const AffineWavefrontSchedule& left,
                                   const AffineWavefrontSchedule& right) {
                const std::int64_t leftMaximum =
                    std::max(left.weights[0], left.weights[1]);
                const std::int64_t rightMaximum =
                    std::max(right.weights[0], right.weights[1]);
                if (leftMaximum != rightMaximum) {
                    return leftMaximum < rightMaximum;
                }
                const WideInteger leftSum =
                    static_cast<WideInteger>(left.weights[0]) +
                    left.weights[1];
                const WideInteger rightSum =
                    static_cast<WideInteger>(right.weights[0]) +
                    right.weights[1];
                if (leftSum != rightSum) return leftSum < rightSum;
                return left.axes < right.axes;
            };
            if (!foundPair || better(candidate, bestPair)) {
                bestPair = std::move(candidate);
                foundPair = true;
            }
        }
    }
    if (foundPair) {
        schedule = std::move(bestPair);
        return true;
    }

    std::vector<std::size_t> axes(rank);
    std::iota(axes.begin(), axes.end(), 0);
    std::vector<std::int64_t> weights;
    return lexicographicWeights(dependences, rank, weights) &&
           makeSchedule(dependences, std::move(axes), std::move(weights),
                        preferredTileSize, schedule);
}

std::string encodeWavefrontAxes(const AffineWavefrontSchedule& schedule) {
    return encode(schedule.axes);
}

std::string encodeWavefrontWeights(const AffineWavefrontSchedule& schedule) {
    return encode(schedule.weights);
}

}  // namespace mc::mir_detail
