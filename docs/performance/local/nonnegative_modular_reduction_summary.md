# Nonnegative Modular Reduction Checkpoint

Date: 2026-07-21

Implementation checkpoint: `88ae153`

## Change

- Recognize pure i32 reductions of the structural form
  `acc = (acc + contribution) % M` without using source names or benchmark identity.
- Require `0 < M <= INT32_MAX / 2` and version execution on a valid initial accumulator.
- Compute each worker contribution once and guard that it is in `[0, M)`.
- Use four static pthread chunks and combine valid partials modulo `M` in fixed tid order.
- On a failed range check, restore the pre-loop accumulator and induction snapshots and run the
  original sequential loop.
- Preserve nested-loop-local break/continue while rejecting control that escapes the candidate
  loop.
- Keep scalar globals in memory when an outlined worker and another function both access them.

## Correctness

- Optimizer compliance audit: passed.
- O1 optimizer compliance assembly: 4/4 passed.
- O1 optimizer compliance LLVM validation: 4/4 passed.
- O0 functional and h_functional: 140/140 passed with four test jobs.
- O1 performance: 60/60 passed, no timeout, single test job, 30 second limit.

The modular-reduction regression covers the parallel fast path, a negative contribution,
a contribution greater than or equal to the modulus, and an invalid initial accumulator.

## Local Performance

Baseline: `a53_hardware_sdiv_checkpoint.csv`.

Two complete post-change runs are preserved. `nonnegative_modular_reduction_min2.csv` selects
the lower program timer for each case, matching the project's min-based local analysis policy.

| Group | Cases | Geometric speedup |
| --- | ---: | ---: |
| h-1 | 3 | 1.9014x |
| Baseline >= 0.01s | 42 | 1.0948x |
| Baseline >= 0.1s | 32 | 1.0703x |
| Non-h-1, baseline >= 0.1s | 29 | 1.0086x |
| All positive-time cases | 60 | 1.0839x |

Per h-1 case using min-of-two post-change measurements:

| Case | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| h-1-01 | 7.495029s | 3.959754s | 1.8928x |
| h-1-02 | 0.699323s | 0.371810s | 1.8809x |
| h-1-03 | 3.650521s | 1.890477s | 1.9310x |

Sub-millisecond cases remain dominated by timer quantization. The meaningful non-h-1 group is
geometrically neutral to slightly positive, which supports attributing the h-1 gain to the new
reduction transform rather than a broad unrelated tradeoff.
