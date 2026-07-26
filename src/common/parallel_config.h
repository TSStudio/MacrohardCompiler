#pragma once

namespace mc {

// The contest runner schedules each submission on two participating cores.
inline constexpr int kParallelThreadCount = 2;
inline constexpr int kParallelWorkerCount = kParallelThreadCount - 1;

static_assert(kParallelThreadCount >= 2);
static_assert((kParallelThreadCount & (kParallelThreadCount - 1)) == 0);

}  // namespace mc
