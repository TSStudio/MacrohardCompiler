# Official run 09 gap analysis

## Summary

All 60 performance cases pass. For the 48 cases where both reported times are non-zero,
Macrohard's geometric mean time relative to the per-case leader is **1.2130x**. Compared with
official run 08, the 49 cases with positive times in both runs improve by a geometric mean of
**1.2712x**.

The generic modular-stepping summary reduces `conv2d-1/2/3` from `1.99/0.56/0.19` seconds to
`0.11/0.03/0.02` seconds. The generalized stateful-helper pipeline reduces `huffman-01/02/03`
from about 21 seconds to `7.49/7.49/7.51` seconds. Macrohard now leads all conv2d, FFT,
Huffman, knapsack, matmul, transpose and several sorting/shuffle cases.

## Remaining gaps

| Family | Macrohard / best | Finding |
| --- | ---: | --- |
| `many_mat_cal` | `1.90-1.92x` | The parallel k-j kernel repeatedly loads and stores a private accumulator row. Use a register-resident NEON column block. |
| `crypto` | `1.67-1.70x` | Recover bitwise/rotate operations from arithmetic encodings and reduce loop-carried round overhead. |
| `sl` | `1.25-1.31x` | Runtime-invariant integer division remains the stencil bottleneck; preserve exact signed semantics when considering reciprocal lowering. |
| `h-1` | `1.06-1.63x` | The modular reduction is effective; shorter inputs amortize persistent-thread barriers less well. |
| `h-4` / `h-5` | about `1.28-1.31x` | Remaining reduction, triangular-loop and strict floating-order costs. |
| `h-8` | `1.06-1.08x` | Small MemorySSA/range-alias and DP-cell promotion gap. |

## Next checkpoint

The first follow-up replaces the integer private-row AXPY kernel with a general eight-column
NEON dot-row pseudo operation. It requires a complete `sum += coefficient[k] * source[k][j]`
reduction, column-independent output, contiguous coefficient/source dimensions, known row stride,
and no coefficient read from the destination object. It does not inspect function or object names.

Five alternating local samples improve the minimum internal timer from `46.598 ms` to `1.958 ms`
(`23.80x`) while all three many-matrix outputs and a separate dynamic in-place alias fixture match.
