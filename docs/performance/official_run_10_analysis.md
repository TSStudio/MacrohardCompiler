# Official run 10 analysis

## Summary

All 60 cases pass. Across the 47 cases where both Macrohard and the reported leader have positive
times, Macrohard's geometric mean time ratio is **1.4046x**. Across the 49 cases with positive
times in both runs, run 10 is **0.9170x** as fast as run 09.

The regression is concentrated in `many_mat_cal-1/2/3`: `2.17/2.19/2.19` seconds become
`8.98/9.15/8.85` seconds, or only `0.242/0.239/0.247x` as fast. Other positive-time cases are
unchanged at the precision of the supplied report.

## Root cause

The new integer dot-row lowering kept two NEON accumulators live across the complete reduction.
That is fast on an out-of-order Apple core, but it changed the source traversal into repeated
4096-byte-stride loads for every eight output columns. Cortex-A53 has a 32 KiB L1 data cache and
executes in order, so it cannot hide the cache/load latency or the dependent `mla` chains.

The previous A53 implementation accumulated a private output slice. For each reduction row it
streamed a contiguous source slice through NEON AXPY, then copied the private slice to the in-place
destination. Its extra L1 load/store traffic was cheaper than the register-blocked implementation's
strided source traversal.

## Corrective lowering

The MIR recognition and legality proof remain target independent. Backend selection is now:

- Apple Silicon: retain the eight-column register-resident dot product.
- Cortex-A53: allocate only the current thread's output slice, stream contiguous source rows with
  two independent four-lane `mla` instructions, and copy the completed slice once.

The A53 path removes the old per-row alias check because the MIR pass has already proved the
address relationships. It supports four-lane and scalar tails and preserves source/destination
aliasing by delaying all destination stores until the reduction is complete.

Validation: the optimizer compliance suite passes 8/8, including a dynamic 31-column in-place
matrix fixture; all 60 performance programs generate and cross-assemble as AArch64 Linux code.
The A53 performance effect requires confirmation in the next remote run.
