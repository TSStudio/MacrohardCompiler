# Round 11-12 Clang Oracle Follow-ups

`base / experiment > 1` means the experiment is faster.

## Generalized pointer induction

The experiment promoted a multidimensional GEP with one loop-varying index to a
pointer phi. Samples from run 1 were excluded because each baseline executable
incurred a one-time cold-start delay.

| Case | Speedup |
| --- | ---: |
| `01_mm1` | 0.9802x |
| `03_sort1` | 1.0000x |
| `h-5-01` | 1.0320x |
| `h-8-01` | 1.0065x |
| `matmul1` | 0.9776x |
| `sl1` | 0.9971x |
| `transpose1` | 0.9847x |

The geometric mean over 28 warm pairs is 0.9967x. In `matmul1`, the additional
pointer phis expanded live ranges and increased the saved GPR set from four to
seven. The implementation was rejected. Revisit it after live-range splitting or
stronger register-allocation cost modeling is available.

Raw samples: `round_11_pointer_induction_timing.csv`.

## Factor-4 division-loop unroll

The experiment replaced the retained guarded factor-2 expansion with a factor-4
main loop and scalar cleanup, matching the broad shape of Clang's Cortex-A53
output for `sl`.

| Case | Speedup |
| --- | ---: |
| `sl1` | 0.9779x |
| `sl2` | 0.9865x |
| `sl3` | 0.9236x |

Code size grew from 341 to 484 assembly lines for `sl1`. The implementation was
rejected and the factor-2 pass retained.

Raw samples: `round_12_division_unroll_factor4_timing.csv`.
