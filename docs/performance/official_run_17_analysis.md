# Official run 17: remaining performance gaps

## Scope

This report records the official result returned on 2026-07-27 for commit
`4902c3e`, after the closed-world aggregate and axis-swapped-shadow transforms.
The conclusions below are inferences from the SysY source, generated
MIR/AArch64, scaling between the three public inputs, and the leading time.
They do not assume knowledge of another compiler's implementation.

All proposed recognizers must be structural and proof-driven. They must not
inspect case names, function names, source text, public input values, or fixed
statement counts. A speculative fast path must retain a semantically equivalent
fallback.

## Gap ranking

| Family | Macrohard / leader | Dominant missing capability |
|---|---:|---|
| 03_sort | 6.0x-9.7x | recursive-parameter specialization and digit CSE/versioning |
| h-1 | 7.3x-8.9x | functional-graph affine-summary path compression |
| many_mat_cal | 3.7x-3.8x | persistent row region and a wider no-alias NEON AXPY kernel |
| h-5 | 3.1x | triangular trailing-row parallel/vector update |
| FFT | 3.1x-3.2x | modular range proof and divide-and-conquer specialization |
| h-8 | 1.9x-2.7x | scalar cell promotion followed by wavefront scheduling |
| sl | 2.0x-2.5x | runtime-invariant exact signed-division strength reduction |
| matmul | 2.0x-2.2x | multi-output blocked conditional-dot microkernel |
| h-4 | almost exactly 2.0x | signed modular-reduction parallelization |
| crypto | 1.6x-1.7x | constant local-array promotion and bounded loop unswitching |

Tiny cases whose absolute time is below timer resolution are deliberately
excluded. `shuffle0`, `transpose`, Huffman, matrix initialization and
convolution are no longer primary targets.

## 1. h-1: remove repeated graph walks

The source in `cases/performance/h-1-01.sy` calls a pure tail-recursive
transition once for every `i` from 1 through `lim`. The state transition is a
functional graph: each `(n, lim)` has at most one successor. The return as a
function of the accumulator `dep` has only two forms:

```
result(n, dep) = dep + distance(n)
result(n, dep) = constant(n)
```

The current compiler batches even runs with `rbit + clz` and parallelizes the
outer loop, but each top-level `i` still walks the same suffixes again. That
explains why four workers help while leaving a 7x-9x gap.

The general optimization is an `ArithmeticRecurrenceProof` summary for pure
single-successor recurrences. It should memoize an affine pair `(coefficient,
offset)`, compress every traversed path, and reuse summaries across outer-loop
calls. It must be keyed by proven live-in state, not by a function name or
public input. Cycles, overflow-sensitive transitions, an unbounded cache, or a
failed domain proof must select the original loop.

Expected effect: reduce repeated `O(path length)` work toward amortized `O(1)`
per starting state. This is the only credible explanation for the leader's
roughly eightfold advantage.

## 2. 03_sort: specialize the recursive digit parameter

`getNumPos` repeatedly divides by 16 and then takes remainder 16. The current
recurrence pass has removed the literal division loop, but the generated radix
kernel still recomputes signed digit extraction and its range branches many
times for the same loaded value. `bitround` starts at a constant and decreases
at every recursive edge.

A compliant route is:

1. Clone a bounded recursive SCC for proven constant control parameters.
2. Fold each clone's power-of-two divisor and remainder into immediate
   shift/mask operations with correct signed truncation.
3. Apply load forwarding/CSE so each value's digit is computed once per
   partition step.
4. Optionally version the whole region after a general range scan; the
   nonnegative version uses a simple logical shift and mask, while the original
   signed path remains the fallback.
5. Use the observed maximum bit width to skip provably empty high-digit levels.

This is recursive specialization, range versioning and CSE, not recognition of
sorting or a replacement by a library sort. It addresses the 6x-10x gap without
depending on the benchmark identity.

## 3. many_mat_cal: repair the row-update execution model

The repeated final sum is already collapsed, so almost all remaining time is
the 1024-cubed in-place matrix update. The transformed kernel uses a temporary
result row and a NEON AXPY-style inner loop, but it still pays narrow-vector
loop overhead, conservative overlap checks, and repeated parallel-region
coordination.

The source's outer row order is semantically sequential, but columns within one
row are independent after the temporary row is introduced. The next step is a
persistent parallel region whose workers remain alive across rows and meet at
the row boundary. Inside a worker:

- prove that its private temporary slice cannot alias global matrix rows;
- remove per-iteration overlap guards;
- process 16 or 32 `int` elements per iteration with four to eight independent
  vector accumulators;
- use paired vector loads/stores and an A53 schedule that separates load/use;
- keep row base pointers and the broadcast coefficient live across the strip.

This preserves the original in-place row semantics. A 3.7x gap is too large for
thread-count tuning alone; the hot kernel needs both fewer branches and more
memory-level parallelism.

## 4. h-8: promote the cell, then schedule a wavefront

The axis-swapped shadow changed the three official times from about 15 seconds
to 4.32/5.63/6.08 seconds, proving that the strided second operand was a major
problem. The remaining input-dependent spread is revealing: the hot `k` loop
still reloads `table[i][j]` and mirrors every successful conditional update.
Inputs that trigger more updates therefore perform more stores. The leader is
nearly flat at 2.26 seconds.

First, promote `table[i][j]` to a scalar for the complete `k` loop. Select the
new value in a register and write the table plus shadow exactly once after the
loop. This is ordinary MemorySSA scalar promotion; the shadow store must be
recognized as a mirrored representation of the same logical value.

Second, derive the affine ranking `distance = j - i`. Every read used to
compute `(i,j)` comes from a strictly shorter interval, so cells on one
anti-diagonal are independent. Transform to:

```
for distance = 1 .. n-1:
    parallel for i:
        j = i + distance
        reduce k
    barrier
```

The persistent worker pool avoids thread creation at each of the roughly 1400
diagonals. This is a general affine-dependence wavefront transform and should
close most of the remaining 1.9x-2.7x gap.

## 5. h-5: expose the trailing-row kernel

The factorization has a sequential pivot/row frontier, but the trailing columns
of a completed row form a dense AXPY update. The current compiler emits some
NEON code but does not expose a broad parallel trailing slice.

Use affine slice dependence to split each row into a sequential prefix and an
independent trailing update. Run the trailing update in the persistent pool,
with a widened no-alias NEON kernel and one barrier per row. The first
triangular recurrence must remain sequential unless a stronger proof succeeds.
The stable 3.1x gap across all inputs is consistent with a missing parallel
vector trailing update.

## 6. sl: precompute an exact runtime divider

The 3-D stencil divides every interior result by one loop-invariant runtime
value. Current partial unrolling emits one `sdiv` for each lane. On Cortex-A53,
this dominates a short stencil body.

Build a generic signed 32-bit invariant-divisor preheader using a proven magic
multiplier, shift and correction sequence. Handle zero, `1`, `-1`, powers of
two, `INT_MIN / -1`, and arbitrary signs exactly as the language and AArch64
`sdiv` require. Keep a small-trip or failed-profitability fallback using
`sdiv`. This should benefit every loop with an invariant divisor and plausibly
accounts for most of the 2.0x-2.5x gap.

The in-place stencil also admits diagonal wavefront parallelism, but its many
barriers make divider strength reduction the lower-cost first move.

## 7. h-4: general signed modular parallel reduction

All three cases are almost exactly twice the leader's time. The loop iterations
compute independent contributions, but current parallel analysis rejects the
loop because it cannot compose the signed modular stride safely.

Extend reduction proof to signed residues. Compute each worker's partial value
with the original per-iteration semantics, combine partial residues in a wide
type, normalize once, and retain a sequential fallback whenever i32 overflow,
stride termination, or remainder-sign equivalence cannot be proven. The
near-perfect 2x ratio strongly suggests that this loop simply lacks a safe
two-core reduction.

## 8. matmul: reuse operands across output cells

The present conditional-dot kernel already uses a good four-accumulator NEON
loop, so another scalar cleanup will not halve runtime. It computes one output
cell at a time and reloads filter/value rows for neighboring output columns.

Generate a 2-D microkernel that computes several columns together, reusing
broadcast/filter vectors and keeping several accumulators live. Select block
width from register pressure so no spills are introduced. Collapse the later
row-minimum fill and aggregate-only consumers through the existing closed-world
aggregate framework. This is general blocked tensor contraction plus aggregate
deforestation.

## 9. crypto and FFT

For crypto, promote fully initialized nonescaping fixed-size local arrays to
SSA/constant data, unswitch bounded phase loops, and close repeated affine
bit-recurrences under i32 wrap. This removes stack initialization and inner
branches without recognizing a hash function.

For FFT, improve interprocedural modular range/congruence propagation so
canonical residues bypass guarded recursive modular multiplication. Bounded
specialization of power-of-two recursive sizes can remove call and permutation
overhead, but a direct "FFT recognizer" would be difficult to justify and
should not be built.

## Recommended order

1. h-1 functional-graph affine summaries and path compression.
2. h-8 logical-cell promotion, then affine wavefront parallelization.
3. runtime-invariant exact signed division for sl.
4. many_mat_cal persistent row region and wide no-alias AXPY.
5. signed modular parallel reduction for h-4.
6. h-5 trailing-slice parallel/vector update.
7. recursive constant specialization and digit CSE for 03_sort.
8. matmul multi-output microkernel.
9. modular range propagation for FFT and local-array promotion for crypto.

Each stage should be isolated in its own commit, checked with O0 functional and
O1 performance output comparison, and evaluated against the saved assembly
hash cache before becoming an O1 default.
