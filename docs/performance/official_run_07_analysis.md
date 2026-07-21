# Official run 07 gap analysis

## Summary

All 60 performance cases pass. For the 48 cases where both reported times are non-zero,
Macrohard's geometric mean time relative to the per-case leader is **1.2501x**. Restricting the
comparison to the 36 cases where Macrohard takes at least one second gives **1.1824x**.

The new parallel row transformation is confirmed on Cortex-A53: `many_mat_cal` falls from roughly
140 seconds to 2.22-2.26 seconds. Parallel outer rows also bring `matmul` to 26.76-28.04 seconds.
Macrohard now leads both families, all FFT, all knapsack, all transpose, and two sort cases.

## Remaining gaps

| Family | Macrohard / best | Finding |
| --- | ---: | --- |
| `h-1` | 2.03-2.05x | Hot loop is a non-negative modular-add reduction, not the plain wrapping reduction currently recognized. |
| `crypto` | 1.83-2.00x | Wrapping affine cleanup helps, but byte packing and round-state arithmetic remain scalar. |
| `sl` | 1.47-1.55x | Runtime reciprocal lowering regresses all three A53 results; hardware `sdiv` should remain. |
| `conv2d` | 1.29-1.32x | Needs a generic sliding-window/vector stencil transform or cache-aware row buffering. |
| `h-4` | about 1.303x | Range facts and integer reduction parallelism remain incomplete. |
| `h-5` | 1.273-1.279x | Triangular rank-one update and strict-order floating reduction remain. |
| `huffman` | about 1.202x | Pointer-heavy hot loops need stronger load forwarding and branch/layout work. |
| `h-8` | 1.063-1.081x | Small remaining MemorySSA/range-alias and DP-cell promotion gap. |

## Decisions

The loop-invariant reciprocal sequence is removed from the default Cortex-A53 O1 pipeline. The
implementation remains available for a future target cost model. Local `sl1` falls from about
1.266 seconds to 0.914 seconds after restoring hardware `sdiv`, with identical output.

The next high-value parallel transform is modular-add reduction. It must not treat signed `%` as
unconditionally associative. A legal version requires a positive constant modulus no larger than
`INT_MAX / 2`, a reduction value and contribution in `[0, modulus)`, and a runtime failure marker.
If any worker observes an out-of-range contribution, overflow risk, or invalid initial value, the
main thread restores the original induction/reduction values and executes the untouched sequential
loop. This is a structural transform and does not inspect names, input files, or expected output.

Small sub-second ratios remain unsuitable for selecting invasive optimizations.
