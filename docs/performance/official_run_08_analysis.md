# Official run 08 gap analysis

## Summary

All 60 performance cases pass. For the 48 cases where both reported times are non-zero,
Macrohard's geometric mean time relative to the per-case leader is **1.2387x**. Restricting the
comparison to the 36 cases where Macrohard takes at least one second gives **1.1652x**.

Compared with official run 07, the 49 cases with positive times in both runs improve by a
geometric mean of **1.0257x**. The main change is the generic non-negative modular-add reduction:
`h-1-01`, `h-1-02`, and `h-1-03` improve by **1.794x**, **1.159x**, and **1.727x** respectively.
The `01_mm2` result rises from 4.68 seconds to 6.85 seconds while its siblings remain near 4.7
seconds; this isolated result should be rechecked rather than used to select a code change.

Macrohard leads all FFT, knapsack, many-matrix, matmul, transpose, `shuffle0`, and two sort cases.

## Remaining gaps

| Family | Macrohard / best | Finding |
| --- | ---: | --- |
| `huffman` | 1.598-1.599x | Constant-width stateful bit readers remain out of line; dynamic dispatch and global state traffic dominate. |
| `crypto` | 1.833-2.000x | Round-state affine/bitwise expressions remain scalar and repeated constant-rotation loops need broader canonicalization. |
| `h-1` | 1.057-1.624x | Modular reduction succeeds; the short second input receives less four-way amortization. |
| `sl` | 1.303-1.366x | Hardware division is restored; remaining gap is stencil locality and legal parallel/vector scheduling. |
| `conv2d` | 1.309-1.366x | Needs generic sliding-window reuse or cache-aware stencil lowering. |
| `h-4` | about 1.303x | Integer reduction and range facts remain incomplete. |
| `h-5` | 1.273-1.279x | Triangular update and strict-order floating reduction remain. |
| `h-8` | 1.062-1.066x | Small MemorySSA/range-alias and DP-cell promotion gap remains. |

Ratios from sub-0.1-second cases are not used to justify invasive transformations.

## Next decision

Prioritize a general hot-loop constant-argument region inliner before more parallelism. It should
require an acyclic call graph, scalar constant arguments, no pointer parameters, bounded CFG/code
growth, and no alloca/parallel/vector pseudo operations. Running bounded SCCP between two inline
rounds can remove constant dispatch before global scalar localization. This criterion applies to
stateful parsers, codecs, interpreters, and protocol readers without inspecting function names or
benchmark identity.

All future local performance runs use a five-second cooldown before the first sample and a
one-second cooldown between subsequent samples. Both values remain configurable for smoke tests.
