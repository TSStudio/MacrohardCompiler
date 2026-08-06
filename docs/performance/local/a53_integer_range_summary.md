# A53 Unified Integer Range Validation

## Method

- Baseline compiler: commit `cff1c60`.
- Target: the local Cortex-A53 machine used by the competition workflow.
- Every performance batch waits 5 seconds before its first case and 1 second between executions.
- Every reported value is the minimum of three correct runs. Output and exit status are checked against the supplied `.out` file.
- The final short-call cost adjustment does not change the A53 assembly hashes of the six measured performance cases.

## Paired Results

| Case | Baseline (s) | Unified range (s) | Speedup |
| --- | ---: | ---: | ---: |
| `fft0` | 0.321967 | 0.330145 | 0.9752x |
| `h-1-02` | 0.573790 | 0.565433 | 1.0148x |
| `h-4-01` | 0.001575 | 0.001579 | 0.9975x |
| `h-4-03` | 0.002711 | 0.002706 | 1.0018x |
| `h-8-01` | 2.151903 | 2.113621 | 1.0181x |

The inverse-time geometric mean over the five paired cases is **1.0014x**. No case regresses by 5% or more. `many_mat_cal-1` is also AC at 1.147396 seconds; it is recorded separately because the strict paired baseline batch did not include it.

The weighted partial-unroll model removes accidental expansion of expensive `%` and wide-modular-multiply bodies. In the FFT check, assembly size fell from an intermediate 1988 lines to 1428 lines and A53 time improved from 0.339110 seconds to 0.330145 seconds. A medium cost for ordinary direct calls preserves the existing eight-way ordered-call unroll; FFT and many-matrix assembly remain byte-identical after that adjustment.

Raw measurements are retained in the neighboring `a53_integer_range_*.csv` files.
