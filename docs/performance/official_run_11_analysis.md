# Official run 11 analysis

## Summary

The remote report contains 57 accepted cases and three failed cases: `h-9-01`, `h-9-02`, and
`h-9-03`. The failures were introduced by post-register-allocation copy retargeting in commit
`866dfcb`; they are correctness regressions, not performance measurements. Commit `a66f999`
adds the missing destructive-update guard, and the fixed compiler passes all three `h-9` cases
locally as part of the complete test suite.

Across the 48 cases accepted in both runs with positive times, run 11 is **1.1095x** faster
geometrically than run 10. The failed and zero-time cases are excluded. Across the 47 accepted
cases where both Macrohard and the reported leader have positive times, Macrohard's geometric
mean time ratio is **1.2586x**.

## Main changes

- `many_mat_cal-1/2/3` recover from `8.98/9.15/8.85` seconds to `1.96/1.97/1.99` seconds. The
  A53 contiguous-row implementation is **4.58x/4.64x/4.45x** faster than the rejected
  register-resident strided traversal.
- `fft0/1` improve by **1.074x/1.066x**, and Huffman improves by about **1.03x**.
- `sl1/2/3` improve by **1.015x/1.015x/1.025x** at official-report precision.
- `matmul1/2/3` regress to **0.950x/0.922x/0.961x** of run 10. This is now the largest clear
  performance regression among long-running accepted cases and should be isolated before more
  backend changes are enabled by default.
- `h-8` is effectively flat at report precision. The current guarded post-RA retargeting removes
  one hot copy but needs a corrected remote run before its A53 effect can be measured reliably.

## Correctness regression

The unsafe transform rewrote a destructive state update followed by a copy, for example
`sub w23, w23, w24; mov w25, w23`, into `sub w25, w23, w24`. The virtual temporary had one use,
but the allocated destination register also carried loop state over the phi edge. The fixed
transform now requires a single-definition/single-use virtual intermediate and rejects a producer
whose allocated destination aliases any producer input.

The earlier statement that pre-allocation retargeting made a parallel worker a stackless leaf was
about an experimental implementation that was rejected during ablation. The retained optimization
is only guarded post-RA retargeting; it does not alter register allocation or worker frame shape.

## Fixed-version validation

`scripts/run_full_tests.sh` on `a66f999` reports:

- static optimizer compliance: passed;
- O1 optimizer compliance fixtures: 10/10;
- O0 functional and hidden-functional corpus: 140/140;
- O1 performance corpus: 60/60, including all three `h-9` cases.

The local performance report is an Apple Silicon regression signal only and is not mixed into the
official Cortex-A53 metrics above.
