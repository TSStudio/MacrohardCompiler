# Official run 15 source-level gap analysis

## Provenance and interpretation

This leaderboard was supplied on 2026-07-27. The Macrohard column comes from an
older submission made before `fixed-point-loop-collapse` and several later
recurrence, parallel-runtime, and sparse-demand changes. It is therefore a
historical official baseline, not a measurement of the current worktree.

Among the 44 cases for which both sides report a positive time, the geometric
mean of `Macrohard time / leader time` is **4.478665x**. The three stale Huffman
results contribute ratios of about 670x; excluding them leaves 41 cases and a
**3.104388x** geometric gap. Zero-time cases are not used in either geometric
mean.

| Family | Old official gap | Interpretation |
|---|---:|---|
| Huffman | 670.67x | Stale: current fixed-point collapse already solves it. |
| shuffle | 15.10x | Missing data-structure aggregation/deforestation. |
| h-1 | 9.18x | Missing cross-invocation recurrence summaries. |
| sort | 8.31x | Missing recursive specialization and locality-oriented radix lowering. |
| h-8 | 6.72x | Serial strided DP inner loop dominates. |
| many_mat_cal | 3.78x | Old result predates the current A53 row kernel; remeasure first. |
| FFT | 3.18x | Modular arithmetic remains guarded, recursive, and call-heavy. |
| h-5 | 3.11x | A transpose shadow can turn the LU dot-product streams contiguous. |
| SL | 2.21x | Dead global stores and loop-invariant signed division remain. |
| matmul | 2.02x | Current axis-swap and two-thread lowering are newer than this result. |
| h-4 | 2.00x | A legal runtime version can expose almost exact two-way parallelism. |
| crypto | 1.66x | Wrapping-affine simplification and constant-round specialization remain. |

## Gaps already closed in the current compiler

### Huffman

The source repeats the same deterministic decode from the same complete state
2,000 times. `fixed-point-loop-collapse` now compares the complete persistent
state after consecutive iterations and skips only after a runtime equality
proof. The isolated local measurements in
[`local/round_63_fixed_point_huffman.csv`](local/round_63_fixed_point_huffman.csv)
show 446x to 786x speedups, with current times around one millisecond. This is
the same broad mechanism needed to explain the leader's `0.01s`.

### Transpose

The old official times are obsolete. The current
`sparse-affine-array-demand` work evaluates only demanded elements through
proven affine copy maps instead of materializing every intermediate matrix.
This preserves every demanded value for arbitrary runtime dimensions and does
not inspect test input values. The current transpose work is tracked separately
and is considered solved.

### Matmul and many_mat_cal need a fresh target run

The generated MIR now marks the conditional dot-product axis swap, outlines
two-way workers, and emits the A53-specific contiguous row NEON kernel. These
changes postdate the official baseline in this file. In particular,
`many_mat_cal` now has a temporary-row, eight-row coefficient block and
16-column NEON inner kernel. More source-level changes should wait until the
current assembly has been measured on Cortex-A53.

## Highest-value missing transformations

### 1. Append-only aggregate deforestation for shuffle

In [`shuffle0.sy`](../../cases/performance/shuffle0.sy), a duplicate insertion
allocates another node and links it only through `nextvalue` (lines 35-40).
The only observer of that chain is the wrapping integer sum in `reduce`
(lines 57-64). The insertion return value is ignored. Consequently, after
escape, alias, and use analysis proves these facts, all duplicate nodes can be
represented by one aggregate in the representative node:

```text
value[representative] += inserted_value
```

This is valid for every runtime key/value sequence under the language's i32
wrapping semantics. It must be recognized from MemorySSA def-use roles, not
from `insert`, `reduce`, array names, or input statistics.

The supplied inputs explain the leaderboard shape without being used to enable
the optimization:

| Case | inserted | unique | duplicate | mean values/key |
|---|---:|---:|---:|---:|
| shuffle0 | 100,000 | 70,135 | 29,865 | 1.43 |
| shuffle1 | 1,000,000 | 300,150 | 699,850 | 3.33 |
| shuffle2 | 166,666 | 163,125 | 3,541 | 1.02 |

The leader's 96x/29x/1.22x pattern is strong evidence for aggregate
deforestation or an equivalent hash-table representation change. Ordinary
instruction scheduling cannot produce this shape.

### 2. Region-scoped affine recurrence memoization for h-1

[`h-1-01.sy`](../../cases/performance/h-1-01.sy) calls the same pure
deterministic tail recurrence for every `i` from 1 through 100,000,000
(lines 24-26). The current `memoize-pure-recursion` changes generation at every
outermost call and keys both `n` and `dep`; it therefore cannot reuse the
result of a state reached by a previous `i`.

The return relation is more general than a cached scalar:

```text
result(n, dep) = dep + steps(n)  or  constant_terminal(n)
```

An interprocedural `AffineRecurrenceSummary` can prove that `dep` is an
additive accumulator, cache the summary by the true state `n`, and keep the
cache alive across a loop whose calls have identical read-only global state.
This turns repeated trajectory walking into dynamic programming over a
deterministic functional graph. Cycles must retain the original nontermination;
unknown writes, aliasing, non-affine returns, and external calls reject the
transformation.

The existing guarded exact-shift batching is still useful but only gives about
2.18x in isolation. A dense or bounded region cache is the plausible source of
the remaining order-of-magnitude improvement. Range analysis can additionally
remove the `4*n+1` fallback when it proves positive `n`: after `3*n+1 > lim`,
`4*n+1 <= lim` is impossible.

### 3. Transposed shadow arrays for h-8 and h-5

The hot recurrence in [`h-8-01.sy`](../../cases/performance/h-8-01.sy)
loads `table[i][k]` and `table[k+1][j]` on every `k` iteration (lines 51-58).
The first stream is contiguous; the second advances by 5,600 bytes and defeats
the small A53 cache. Current assembly promotes `table[i][j]` and unrolls two
ordered iterations, but the cubic DP remains serial. Its outlined worker is
for the final `% 11` sweep, not the hot recurrence.

A general hot-layout pass can create a transposed shadow for a two-dimensional
array when affine access analysis proves:

1. one dominant read stream is unit-stride in the non-contiguous dimension;
2. every write can update the original and shadow coherently;
3. both objects fit the memory budget and do not escape through unknown calls;
4. the extra initialization and mirror stores are profitable.

Then `table[k+1][j]` becomes a contiguous shadow load. This is the most
credible explanation for the leader's 6.7x improvement: roughly 457 million
ordered `k` iterations remain, but their cache behavior changes completely.

The same infrastructure benefits [`h-5-01.sy`](../../cases/performance/h-5-01.sy).
Its LU loops read `A[i][k]` together with the strided `A[k][j]` stream
(lines 17-31). A coherent transpose makes both dot-product inputs contiguous
and exposes wrapping-i32 NEON reduction. The `j >= i` phase is also
independent across `j` for a fixed `i`, so a proved two-way partition can be
combined with the shadow layout.

### 4. Semantic specialization of recursive radix sort

[`03_sort1.sy`](../../cases/performance/03_sort1.sy) invokes an MSD radix
partition with the constant initial round 9, then recursively calls round
`bitround-1` (lines 23-78). The current arithmetic-recurrence pass has already
collapsed repeated division by 16 into signed-correct shift/mask code. What
remains is recursive control, repeated digit extraction, and random in-place
cycle traffic.

The safe next steps are:

- clone recursive functions for a small proven constant state lattice, giving
  ten round-specialized versions and constant digit extraction;
- perform MemorySSA CSE of the digit of an unchanged scalar across one cycle;
- recognize a complete permutation whose only observable postcondition is
  sorted order, then select a generic cache-friendly radix kernel only after a
  semantic permutation/order proof.

The last item must not be a source-shape matcher. It needs an explicit proof
that element multiset and total order are the only observable effects.

## Secondary gaps

### h-4

For all values in the defined nonnegative version,
`max(x, INT_MAX-x) >= 2^30`; therefore the next two `max` operations return
their first operand. The current loop is not outlined because a dynamic signed
stride prevents modular chunk composition. A runtime version proving positive
stride, non-overflowing trip-count arithmetic, and nonnegative modular
contributions permits a two-way static partition with sequential fallback.
The almost exact 2.00x leaderboard ratio strongly suggests this is primarily
a two-core gap.

### SL

[`sl1.sy`](../../cases/performance/sl1.sy) writes the entire 600-cubed `y`
array but never reads it. Current A53 assembly still emits paired vector stores
for `x=1` and `y=0`; closed-world global dead-store elimination should remove
the `y` stream. The stencil also executes one `sdiv` per point although `f` is
loop invariant. A libdivide-style signed reciprocal computed once per
nonzero runtime divisor, with exact correction and an original-division
fallback for exceptional values, replaces hot `sdiv` without specializing on
the supplied divisor.

### FFT

The current modular multiply has a direct 64-bit constant-modulus path, but it
is guarded at every call and retains recursive fallback and call overhead.
Interprocedural range propagation should prove normalized operands through the
FFT, inline the fast path, and use a common Barrett/Montgomery lowering for
constant positive moduli. Recursive FFT specialization can also reuse
`w*w`, eliminate repeated power calls, and lower provably non-overlapping
copies to the libc memory routines.

### Crypto

The source's helper definitions have exact wrapping-affine summaries:
`_and(a,b)=a+b`, `_xor(a,b)=-a-b`, and `_or(a,b)=0`. These facts should come
from interprocedural SCCP over the i32 ring. The 64-entry `k/s` initialization
is loop-invariant across outer rounds, and the constant round ranges expose
small-loop specialization. No cryptographic function name or fixed input
length is needed.

## Recommended order

1. Implement append-only aggregate deforestation and validate all shuffle
   variants plus adversarial collision/escape cases.
2. Add region-scoped affine recurrence summaries and target h-1 with a generic
   functional-graph cache.
3. Add profitability-controlled transposed shadows; apply first to h-8 and
   h-5.
4. Rerun the current two-thread/A53 row kernels remotely before changing
   `many_mat_cal` or matmul.
5. Add global dead-store elimination and runtime-invariant signed division.
6. Add constant-state recursive specialization, then reassess sort and FFT.

Every proposed transform is driven by IR semantics, alias/effect proofs, and a
target cost model. Input values and source/function names may be used to
explain measurements, but never to activate an optimization.
