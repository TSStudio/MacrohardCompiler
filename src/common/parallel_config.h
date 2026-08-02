#pragma once

#include <cstdint>

namespace mc {

// Four static partitions are the best-performing configuration on the contest
// runner. Small loops still use the sequential fallback.
inline constexpr int kParallelThreadCount = 4;
inline constexpr int kParallelWorkerCount = kParallelThreadCount - 1;

// Keep barrier-capable regions on the same four-way pool. Transform-specific
// metadata selects either a pure spin barrier or a bounded-spin cooperative
// barrier without changing the proven static partition count.
inline constexpr int kBarrierParallelThreadCount = kParallelThreadCount;

// Affine wavefronts execute a square tile in source order before the next
// barrier. The ring proof scales the proven frontier dependence distance by
// this width and rounds strictly upward, so an aliased producer cannot share a
// frontier with the last consumer of the previous ring value.
inline constexpr int kAffineWavefrontTileSize = 4;

// Interval dynamic programs use a tile-distance wavefront. Each tile retains
// the source row-descending/column-ascending order, which discharges all
// same-tile dependences while reducing barrier frequency by this factor.
inline constexpr int kIntervalDpWavefrontTileSize = 16;

// Ordered parallel maps materialize one i32 contribution per iteration before
// the main thread consumes them in source order. The contest environment is
// provisioned for 128 MiB of contribution storage per participating thread.
inline constexpr std::int64_t kOrderedMapBytesPerThread =
    128LL * 1024 * 1024;

static_assert(kParallelThreadCount >= 2);
static_assert((kParallelThreadCount & (kParallelThreadCount - 1)) == 0);
static_assert(kBarrierParallelThreadCount >= 2);
static_assert(kBarrierParallelThreadCount <= kParallelThreadCount);
static_assert((kBarrierParallelThreadCount &
               (kBarrierParallelThreadCount - 1)) == 0);
static_assert(kAffineWavefrontTileSize > 0);
static_assert((kAffineWavefrontTileSize &
               (kAffineWavefrontTileSize - 1)) == 0);
static_assert(kIntervalDpWavefrontTileSize > 0);
static_assert((kIntervalDpWavefrontTileSize &
               (kIntervalDpWavefrontTileSize - 1)) == 0);
static_assert(kOrderedMapBytesPerThread > 0);

}  // namespace mc
