# Official run 16: four-thread isolation

## Provenance

This official result was returned on 2026-07-27 for commit `6cef68a`.
Relative to the preceding submitted compiler, the only intended source change
is `kParallelThreadCount: 2 -> 4`. The result is therefore the clean baseline
for evaluating later MIR and backend changes.

## Main observation

Four-way static partitioning is clearly beneficial for the h-1 family:

| Case | Previous official | Four threads | Speedup |
|---|---:|---:|---:|
| h-1-01 | 43.51 s | 30.07 s | 1.4476x |
| h-1-02 | 3.76 s | 2.54 s | 1.4803x |
| h-1-03 | 20.87 s | 15.99 s | 1.3052x |

The geometric speedup over these three cases is about **1.407x**. This confirms
that the contest runner gives useful throughput to four participating threads,
even though earlier runner information suggested only two cores.

`many_mat_cal` remains approximately 4.2 seconds, so restoring four workers did
not address its remaining bottleneck. Its next improvement must come from the
sequential memory/kernel representation rather than thread-count tuning.

This run predates the worktree implementations of append-only aggregate
deforestation, affine recurrence summaries, and axis-swapped shadow layouts.
