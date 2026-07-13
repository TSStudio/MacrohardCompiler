# Round 14: rejected-loop-optimization recheck

Date: 2026-07-13

This round rechecks optimizations that were rejected before the loop-aware register
allocation, load/store pairing, and post-RA Cortex-A53 scheduler landed.

## Factor-4 division-loop unroll

The retained guarded factor-2 `partial-unroll` was compared with a guarded factor-4
variant. Each executable used the current backend. Runs were interleaved in alternating
order; the minimum of eight samples is reported, as requested for local ablation.

| Case | Factor-2 min | Factor-4 min | Speedup | Assembly lines |
| --- | ---: | ---: | ---: | ---: |
| `sl1` | 0.81 s | 0.69 s | 1.1739x | 331 -> 413 |
| `sl2` | 0.24 s | 0.20 s | 1.2000x | 331 -> 413 |
| `sl3` | 0.10 s | 0.09 s | 1.1111x | 331 -> 413 |

All three cases were output-correct. The factor-4 version grows these functions by
24.8%, but the speedup is consistent and the pass remains restricted to canonical,
call-free, innermost integer-division loops. The default `partial-unroll` therefore now
uses factor 4.

Raw samples: `round_14_factor4_new_backend_timing.csv`.

## Generalized pointer induction

The rejected implementation introduced additional pointer phis inside the loop. Its
previous regression came from longer loop-carried live ranges and a larger callee-saved
register set. The new live-range splitter only removes values that are live through but
untouched by a loop; it intentionally does not split pointer inductions used on every
iteration. Post-RA scheduling also preserves the selected allocation.

The root cause is therefore not fixed, so generalized pointer induction remains disabled.
A future version should use pressure-aware candidate selection and limit the number of
simultaneous pointer phis per loop.

## Split reduction accumulators

The archived guarded factor-2 reduction transform grew `h-5-01` assembly by 33.0% and
`matmul1` by 42.3%. Its old speedups were 0.7793x and 0.8530x respectively. The current
post-RA scheduler can interleave independent arithmetic, but it cannot remove the extra
guard CFG responsible for much of this cost.

That implementation remains disabled. The appropriate replacement is counted unrolling
with a scalar cleanup loop, followed by reassociation into independent accumulators; it
should not clone a condition branch between every pair of iterations.

## Validation

- O1 performance after enabling factor 4: 60/60 passed, 0 failed, 0 timeout.
- O0 functional result from the immediately preceding backend checkpoint: 140/140 passed.
