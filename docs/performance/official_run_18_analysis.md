# Official run 18: guarded modular versioning

## Provenance

This result was returned on 2026-07-27 for commit `f6fab58`. Relative to
official run 17, it includes synchronized shadow-cell promotion and enables
`parallel-modular-versioning` in the O1 preset. It predates the affine
recurrence summary work in `39eeafc`.

## Decision

The guarded signed modular reduction is a clear Cortex-A53 regression:

| Case | Run 17 | Run 18 | Speedup |
|---|---:|---:|---:|
| h-4-01 | 6.49 s | 10.41 s | 0.6234x |
| h-4-02 | 21.48 s | 36.42 s | 0.5898x |
| h-4-03 | 39.79 s | 58.01 s | 0.6859x |

The geometric speedup is about **0.6318x**. Runtime contribution checks,
four-way partial reduction and the failure-capable sequential fallback cost
more than the parallel throughput saves. `parallel-modular-versioning` must
therefore remain available only as an explicit experimental pass and is removed
from the O1 preset. Statically proven nonnegative modular reductions are
unaffected.

## Shadow-cell result

The synchronized logical-cell promotion remains worthwhile:

| Case | Run 17 | Run 18 | Speedup |
|---|---:|---:|---:|
| h-8-01 | 4.32 s | 4.41 s | 0.9796x |
| h-8-02 | 5.63 s | 3.95 s | 1.4253x |
| h-8-03 | 6.08 s | 4.13 s | 1.4722x |

Its geometric speedup is about **1.2715x**. The improvement is largest when
the conditional DP update succeeds frequently, which is consistent with
eliminating repeated table and shadow stores inside the reduction loop.

The next h-8 step remains affine wavefront scheduling; the shadow-cell
promotion itself should stay enabled.
