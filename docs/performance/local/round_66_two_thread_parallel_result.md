# Round 66: Two-thread Parallel Runtime

## Change

The generated pthread runtime now matches the contest runner's two participating cores:

- tid 0 runs on the calling thread;
- one persistent pthread runs tid 1;
- static chunks divide the iteration space by two;
- cyclic scheduling uses `lower + tid + 2*k`;
- failed worker creation is repaired by running tid 1 on the calling thread;
- sequential fallback uses tid 2 as the common thunk's full-range sentinel.

`src/common/parallel_config.h` is the single source of truth for the execution width. Four-lane
NEON operations, loop unrolling, and the functional test harness's four concurrent jobs are
independent and remain unchanged.

## Validation

- Build: passed.
- Static optimization compliance audit: passed.
- O1 optimization compliance: 36/36.
- O0 functional and h_functional: 140/140 with four test jobs.
- O1 performance correctness: 60/60, serial test execution.
- Generated AArch64 inspection: one `pthread_create`, chunk division by `asr #1`, cyclic stride
  two, no tid 2/3 worker creation.

## Local Comparison

Compared with the four-thread
[`round_65_guarded_recurrence_full.csv`](round_65_guarded_recurrence_full.csv), the Apple local
geometric speed is `0.8281x`. This is an execution-budget change rather than an optimization
ablation: the local machine can run all four old threads, while the target grants only two
participating cores. The largest expected local changes are:

- `h-1`: `0.650x` to `0.671x`;
- `many_mat_cal`: `0.544x` to `0.670x`.

Raw results are in
[`round_66_two_thread_parallel_full.csv`](round_66_two_thread_parallel_full.csv), with the
case-by-case comparison in [`round_66_vs_round_65.csv`](round_66_vs_round_65.csv).
