# Official run 19: post-versioning baseline and next priorities

## Provenance

The official result was returned on 2026-07-27 for commit `bcfa0a2`. It includes
the persistent affine recurrence summary from `39eeafc` and removes the
regressive default `parallel-modular-versioning` pass. It does not include the
later `dead-global-store` change from `146e115`.

The raw result is stored in
[`official_run_19_bcfa0a2_2026-07-27.csv`](official_run_19_bcfa0a2_2026-07-27.csv).

## Aggregate gap

There are 44 cases for which both Macrohard and the leading submission report a
positive time. Over those cases, the geometric mean of
`Macrohard time / leader time` is **2.1139x**.

The following table groups related cases. `Maximum total gain` is the factor by
which the 44-case geometric mean would improve if that family alone were
reduced exactly to the current leader time; it measures scoreboard impact, not
an expected implementation result.

| Family | Positive-time cases | Family gap | Maximum total gain |
|---|---:|---:|---:|
| sort | 3 | 7.5837x | 1.1481x |
| h-1 | 3 | 4.9429x | 1.1151x |
| many_mat_cal | 3 | 3.7485x | 1.0943x |
| h-5 | 3 | 3.1060x | 1.0803x |
| sl | 3 | 2.2094x | 1.0555x |
| FFT | 2 | 3.1533x | 1.0536x |
| matmul | 3 | 2.0745x | 1.0510x |
| h-4 | 3 | 2.0036x | 1.0485x |
| h-8 | 3 | 1.8376x | 1.0424x |
| crypto | 3 | 1.6550x | 1.0349x |
| shuffle | 3 | 1.1689x | 1.0107x |

## Current-code evidence

The observations below come from fresh Cortex-A53 assembly generated at current
HEAD from the corresponding `.sy` sources.

### sort

`ArithmeticRecurrenceProof` already closes the repeated `/ 16` loop in
`getNumPos`; the hot code uses a variable arithmetic shift and mask, not
`sdiv`. The remaining large costs are different:

1. `radixSort` emits three 64-byte `memset` calls before checking
   `bitround == -1 || l + 1 >= r`. Every empty or singleton recursive child pays
   all three calls.
2. The initial zero values of `head` and `tail` are dead. Every element is
   overwritten before its first read. Only `cnt` requires zero initialization.
3. The cycle-placement loop still materializes the same proven digit
   expression more than once after intervening array stores.

This supports two general transformations: dominance-based local aggregate
initializer elimination/sinking, followed by recurrence-expression
materialization that remains available across memory operations when all its
inputs are scalar.

### h-1

The affine summary is effective, but each unresolved transition is still a
recursive call. `fun` builds a 48-byte frame and saves six callee-saved
registers, then performs validity/kind/value accesses against tables ranging
from 2 MiB to 64 MiB. The generated summary made run 19 substantially faster,
but its control path is still much heavier than the recurrence itself.

The next implementation should consume the existing affine recurrence proof to
produce an iterative path-compression resolver. It records visited states in a
local path, stops at a terminal or cached state, and fills summaries while
walking the path backwards. Once compiler-private cache effects are separated
from source-visible effects, the outer reduction can be parallelized with an
atomic publish protocol for shared summary entries.

### many_mat_cal

The arithmetic kernel is already transformed into a row-private temporary,
continuous AXPY traversal, four-way parallel column partition and A53 NEON
`mla`. The remaining structural problem is dispatch placement: the main
function calls `__macrohard_parallel_dispatch` once for every output row.
With up to 1024 rows, the persistent pool still pays 1024 full dispatch and
join sequences.

The appropriate general transform is nested parallel-region fusion:

```text
for each sequential outer row:
    parallel_for independent columns
```

becomes one persistent parallel region whose workers execute the outer loop and
use a lightweight barrier between rows. This keeps the required row-to-row
dependence and reduces full dispatcher entries from `T` to one.

### h-5

The second triangular update is already a continuous NEON `mls` AXPY. The first
dot-product remains scalar because `A[k][j-1]` advances by the 5600-byte row
stride. A synchronized transposed shadow would make that operand continuous
beside `A[i][k]`; the extra mirrored stores are quadratic while the recovered
vector work is cubic. The existing shadow profitability rule should be
generalized to accept one hot axis-swapped stream in a sufficiently deep
reduction.

### FFT

Widened modular multiplication is present, but every hot multiply retains
runtime range guards and a recursive fallback. The identical `multiply(w,w)`
calculation is also emitted twice around the two recursive FFT calls. A
path-sensitive modular range analysis can prove the fast path, while
memory-effect-aware pure-expression CSE can preserve the scalar result across
array-mutating calls.

### h-8 and sl

The h-8 transposed shadow and logical-cell promotion are present, but the
non-associative conditional recurrence over `k` remains scalar. The next large
general step is affine wavefront scheduling over equal `j-i` diagonals, where
cells are independent.

For `sl`, `dead-global-store` already removes the unobserved `y` array locally
and improves the three local cases geometrically. The runtime signed
magic-division experiment was a measured regression and must not be restored.
The next legal opportunities are initialization-to-first-use analysis and,
later, wavefront parallelization of the stencil dependence vectors.

## Priority

| Priority | Work item | Expected reach | Cost | Compliance risk |
|---:|---|---|---|---|
| P0 | Aggregate initialization sinking and dead range initialization | sort first; general recursive/local-array code | Low-medium | Low |
| P1 | Fuse repeated inner parallel loops into one persistent region | many_mat_cal first; iterative kernels with barriers | Medium | Low |
| P2 | Iterative affine-summary path compression, then parallel cache publication | h-1 | Medium-high | Medium, controlled by existing proof |
| P3 | Profitability-controlled synchronized transpose for one hot strided reduction | h-5 and similar reductions | Medium | Low |
| P4 | Modular range propagation and pure scalar CSE across memory-only calls | FFT and crypto | Medium | Low |
| P5 | Affine wavefront scheduling with persistent barriers | h-8, then sl | High | Low if dependence proof is complete |
| P6 | Backend tuning of already-vectorized kernels | matmul, many_mat_cal, h-5 | Medium | Low |

The first implementation round should contain only P0. It is small enough to
measure cleanly and has the highest scoreboard contribution. P1 should be a
separate commit because it changes runtime scheduling. P2 should follow in two
commits: iterative recurrence lowering first, parallel publication second.

## Deferred work

- Do not retry the unchanged runtime signed magic-division implementation.
- Do not restore `parallel-modular-versioning` to O1 without a new static proof
  or a substantially cheaper fallback design.
- Do not prioritize shuffle or transpose: their remaining scoreboard
  contribution is small or already closed.
- Do not add algorithm names, function-name tests, fixed statement counts or
  input-dependent specialization. Every item above is driven by data-flow,
  dependence, range or effect proofs already expressible in the compiler.
