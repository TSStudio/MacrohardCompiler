# Round 97: FFT copy vectorization and h-4 analysis

## Accepted changes

- Re-enabled `inline-modular-multiply-fastpath` in O1. The fast path consumes
  the existing `ArithmeticRecurrenceProof`, uses a complete runtime range guard,
  and preserves the original call as fallback. Marking the fallback as already
  base-guarded prevents later recursive-base expansion from duplicating it.
- Added `vectorize-copy` for canonical continuous forward i32 copy loops. The
  AArch64 backend checks the two runtime address ranges and uses an 8-element
  NEON loop only when they do not overlap. Overlap keeps exact scalar forward
  semantics. The loop bound and address bases must be composed only from
  constants and stable scalar loads; indexed loads and address expressions are
  rejected because the copy may change them during iteration.

## FFT measurements

The compact modular fast path alone measured 0.436075s / 0.918084s on the A53
for fft0/fft1. Adding `vectorize-copy` reduced these to 0.404906s / 0.859231s,
or speedups of 1.077x and 1.068x. All three FFT outputs matched.

Apple measurements improved from 0.038839s / 0.064488s to 0.031535s /
0.054772s in the focused three-sample run.

## Rejected h-4 experiments

- Combining independent signed i32 remainders is incorrect. h-4-02 and h-4-03
  differed from the expected result by exactly one modulus. C-style signed
  remainder does not have a unique representative for each congruence class,
  so congruent worker partials cannot be merged without preserving order.
- Runtime-versioned i32 modular parallelism was correct on h-4-01 but slowed the
  A53 run to 7.580228s because negative worker partials forced the sequential
  fallback after parallel work had already run.
- Cascading local CSE removed a duplicate compare/select but measured 6.013233s
  on h-4-01 versus the established approximately 5.9s A53 baseline. It was
  reverted rather than accepted on instruction-count intuition alone.

The next h-4 implementation should add MacroIR i64 scalar support. Workers can
then accumulate exact chunk sums without overflow under a proved chunk bound,
and the ordered reducer can reproduce the source signed-remainder semantics.

## Validation

- Optimizer compliance: 76/76.
- O0 functional: 140/140.
- O1 functional: 140/140.
- O1 performance correctness: 60/60.
