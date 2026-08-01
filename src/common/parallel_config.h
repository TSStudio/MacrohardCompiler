#pragma once

#include <cstdint>

namespace mc {

// Four static partitions are the best-performing configuration on the contest
// runner. Small loops still use the sequential fallback.
inline constexpr int kParallelThreadCount = 4;
inline constexpr int kParallelWorkerCount = kParallelThreadCount - 1;

// Keep barrier-capable regions on the same four-way pool. Profitability decides
// whether a synchronized transform is enabled; it must not silently change the
// global static partition count.
inline constexpr int kBarrierParallelThreadCount = kParallelThreadCount;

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
static_assert(kOrderedMapBytesPerThread > 0);

}  // namespace mc
