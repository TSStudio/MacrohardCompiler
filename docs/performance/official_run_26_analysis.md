# Official Run 26 Analysis

Revision: `b0ecb32`

## Focus

- FFT remains about 2.9x behind the best reported implementation on the two
  measurable inputs.
- h-4 is consistently about 4.65x behind the leader. Its ordered C-style signed
  remainder recurrence cannot be combined from independent `i32` remainders.
- Sort is intentionally excluded from the next optimization work: replacing a
  recognized radix-sort implementation with another sorting algorithm is not a
  compiler optimization strategy we want to adopt.

## Next steps

1. Vectorize general non-overlapping forward `i32` copy loops with a scalar
   overlap fallback. FFT spends O(n log n) work in such copies.
2. Add MacroIR `i64` scalar support, then represent exact per-worker sums for
   ordered signed modular reductions.
3. Parallelize the expensive h-4 map stage while preserving the observable
   sequential remainder result at chunk boundaries.
