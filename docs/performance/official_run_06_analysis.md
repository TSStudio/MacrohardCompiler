# Official run 06 gap analysis

## Result summary

All 60 performance cases pass. Macrohard is the reported leader on 16 cases, including all
knapsack, Huffman, FFT, and transpose variants. For the 48 cases with non-zero times, the
geometric mean of `Macrohard time / best time` is **1.3792x**. Restricting the comparison to the
36 cases where Macrohard takes at least one second gives **1.3176x**.

The remaining gap is highly concentrated:

| Family | Macrohard / best | Main missing capability |
| --- | ---: | --- |
| `many_mat_cal` | 3.08-3.22x | loop interchange/scalar expansion, NEON, then inner-row parallelism |
| `matmul` | 2.35-2.40x | outer-loop DOALL parallelism, parity simplification, independent accumulators |
| `h-10` | 2.0-3.33x | float NEON for division/AXPY; row-update parallelism |
| `crypto` | 1.93-2.00x | wrapping affine-expression canonicalization and byte-packing SIMD |
| `h-1` | 1.419-1.421x | integer-reduction parallelism |
| `h-4` | about 1.303x | range-guided simplification and integer-reduction parallelism |
| `h-5` | 1.273-1.279x | triangular loop transformation and float reduction SIMD |
| `sl` | 1.265-1.312x | loop-invariant runtime division; later, wavefront scheduling |

Small sub-second ratios are too sensitive to timer granularity to drive a large transformation.

## Source and assembly findings

### `many_mat_cal`

The initialization, elementwise expression, constant division, and final sum loops are regular
contiguous loops. Clang `-O2 -mcpu=cortex-a53` vectorizes them with 128-bit NEON, including a
magic-number vector division by three. Macrohard currently emits scalar code for these loops.

The cubic loop is not an ordinary matrix multiplication. It writes `A[i][j]` in place while
reading `A[k][j]`, so different `i` iterations have a real dependence and **must not** be run in
parallel. For a fixed `i`, however, the result row can be scalar-expanded into a temporary row:

```text
tmp[0:T] = 0
for k in 0:T:
  coefficient = C[i][k]
  for j in 0:T:
    tmp[j] += coefficient * A[k][j]
copy tmp[0:T] to A[i][0:T]
```

This preserves the original in-place ordering while replacing a 4096-byte-stride load with
contiguous row streams. It also exposes NEON multiply-add and makes the inner `j` loop suitable
for static parallel chunks. The transformation must be justified by affine subscripts and a
non-alias proof, not by symbol names or fixed dimensions.

### `matmul`

The expensive matrix loop computes independent result rows, so its outer `i` loop is a strong
DOALL candidate. The existing `parallel-mark` pass misses it because it treats loop-local scalar
state and the induction update as loop-carried state; this analysis must be fixed before lowering.

Inside the reduction, the condition `(a * b) % 2 == 0` can generically become a low-bit test:
the parity of a product depends only on the low bits of its operands. The conditional add can
then use `csel`, and an unroll factor of two or four can provide independent multiply-add
accumulators for the in-order A53. A value-relation pass can additionally use the proven earlier
transpose copy to replace strided reads with equivalent contiguous rows. Each transformation
requires structural data-flow proof and remains valid for every input.

Clang's scalar A53 output does not explain the reported 2.4x lead, while a four-core outer loop
does. This family is the clearest evidence that parallel lowering is now worth its complexity.

### `h-10`, `h-5`, and other floating-point kernels

`h-10` consists mainly of contiguous row division and AXPY updates. Clang emits `fdiv.4s` and
vector multiply/subtract, while Macrohard has no general float loop vectorizer. The outer
triangular step remains sequential, but all later rows are independent for one step and can be
split across persistent workers with a barrier between steps.

For `h-5`, the upper-row update can be changed from repeated dot products into rank-one row
updates. Forward and backward substitution remain sequential, but their contiguous dot products
can use vector partial sums. Floating reductions must retain source-order behavior unless the
language or an explicit option permits reassociation.

### `crypto`, `h-1`, `h-4`, and `sl`

The crypto sources implement logical-looking helpers using arithmetic identities. Inlining has
left large add/subtract trees in Macrohard assembly. A generic modulo-2^32 affine canonicalizer
should flatten wrapping integer expressions and combine coefficients. Clang then also shows a
second opportunity: vectorized interleaved byte loads and shift/or packing.

Each `h-1` outer iteration independently evaluates the transformed Collatz-like function; only
the modular integer sum is carried. This needs explicit associative integer-reduction recognition.
`h-4` has the same reduction opportunity and can additionally benefit from guarded range analysis.

The `sl` stencil has real Gauss-Seidel dependencies and is not DOALL. Its immediate safe target
is exact loop-invariant signed-division strength reduction using a runtime-computed multiplier and
shift. Wavefront parallelism is possible later, but has much higher proof and synchronization cost.

## Parallel lowering decision

Four Cortex-A53 cores are available, and the 2.4-3.2x gaps on the largest kernels are consistent
with multicore execution. Parallel lowering should therefore proceed, but current
`parallel-mark` metadata is not sufficient. Its explicit run finds several small partitioned
loops but misses the hot `matmul` outer loop and all integer reductions.

The first implementation should be a generic OpenMP-like facility with these constraints:

1. Recognize canonical affine loops with no calls, exits, volatile effects, or unresolved aliasing.
2. Distinguish private loop-local scalars, read-only captures, disjoint affine stores, and
   supported wrapping-integer reductions.
3. Outline a worker with static four-way chunks; the main thread participates and creates only
   three workers.
4. Use a persistent worker team for repeated regions such as triangular row updates. A runtime
   trip-count/work estimate selects the original sequential loop below a threshold.
5. Keep a sequential fallback, prohibit nested teams, pad reduction slots to cache-line boundaries,
   and combine partial reductions deterministically.
6. Initially exclude floating reductions, unknown calls, possible aliasing, and loops with proven
   cross-iteration memory dependence.

Ubuntu 22.04 uses glibc with pthread entry points available through libc, so generated AArch64 can
call the pthread API directly. The implementation still needs a target-link smoke test against the
exact competition command before enabling the pass by default. Apple assembly provides correctness
coverage, not a trustworthy A53 performance signal.

## Recommended order

1. Implement affine dependence analysis, private/reduction classification, worker outlining, and
   one-shot static DOALL/reduction execution. Validate on synthesized loops before enabling it.
2. Add the generic integer/float NEON loop vectorizer and multi-accumulator reductions. This helps
   both parallel and sequential regions and is essential for `h-10` and `many_mat_cal`.
3. Add scalar expansion plus legal loop interchange for row-oriented matrix updates.
4. Add a persistent worker team and barriers for repeated inner parallel regions.
5. Add wrapping affine canonicalization, runtime invariant-division strength reduction, and the
   more specialized but still structural transpose-value/range transformations.

No decision in this analysis depends on a test name, function name, fixed input value, or expected
output. Every proposed activation condition is an IR property with a correctness proof and a
sequential fallback.
