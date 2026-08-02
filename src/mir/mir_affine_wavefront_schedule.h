#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc::mir_detail {

struct AffineWavefrontSchedule {
    std::vector<std::size_t> axes;
    std::vector<std::int64_t> weights;
    std::size_t maximumFrontierDistance = 0;
    int tileSize = 1;
};

bool proveAffineWavefrontSchedule(
    const std::vector<std::vector<std::int64_t>>& dependences,
    std::size_t rank, int preferredTileSize,
    AffineWavefrontSchedule& schedule);

std::string encodeWavefrontAxes(const AffineWavefrontSchedule& schedule);
std::string encodeWavefrontWeights(const AffineWavefrontSchedule& schedule);

}  // namespace mc::mir_detail
