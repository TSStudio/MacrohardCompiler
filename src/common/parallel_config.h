#pragma once

namespace mc {

// Four static partitions are the best-performing configuration on the contest
// runner. Small loops still use the sequential fallback.
inline constexpr int kParallelThreadCount = 4;
inline constexpr int kParallelWorkerCount = kParallelThreadCount - 1;

static_assert(kParallelThreadCount >= 2);
static_assert((kParallelThreadCount & (kParallelThreadCount - 1)) == 0);

}  // namespace mc
