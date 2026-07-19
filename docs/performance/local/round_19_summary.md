# Local Performance Round 19

## Scope

Round 19 replaces the single-invocation MacroIR ordering with a phased, bounded-repeat schedule.
The O1 default contains 62 pass invocations:

- one pass through high-level complexity and recursion idioms;
- three scalar propagation/folding/control-flow cleanup rounds;
- memory-local pattern cleanup;
- loop canonicalization, guard clamping, and three LICM rounds before body duplication;
- division-loop idioms and constant-trip full unrolling, followed by cleanup;
- memory-cell promotion, vectorization, and partial-unroll fallback;
- final scalar cleanup and refreshed loop analysis.

`loop-canon` now clears stale canonical and parallel metadata before every re-analysis. Passes that
wrap recursion, increase code size, vectorize, or partially unroll still run once.

The new `--mir-pipeline=a,b,a` option replaces the default MIR sequence and preserves exact order
and duplicate occurrences. `--mir-disable=x` removes every occurrence of `x`. The default sequence
can be inspected with `--list-mir-pipeline -O1`.

## Correctness

- Build completed with the project's warning flags.
- O0 functional and h_functional: 140/140 passed.
- O1 performance: 60/60 passed with no timeout.
- Explicit duplicate sequence metadata was verified as
  `const-fold,const-prop,const-fold,dce`.
- Disabling `const-fold` from that custom sequence removed both occurrences.

## Code Impact

All 60 performance programs were compiled both with the previous 24-pass single-run sequence and
the new phased sequence. Only `fft0`, `fft1`, and `fft2` produced different assembly. Each FFT
program contains eight fewer AArch64 instructions because repeated scalar cleanup removes redundant
boolean normalization around the guarded modular-multiply fast path. The other 57 assembly files
are byte-identical, so their timing differences are measurement noise rather than pipeline effects.

## Performance

The complete local report remains correctness-oriented because this change affects only three
small instruction sequences and local thermals dominate many timings. Relative to thermally noisy
Round 18, cases with a Round 18 interval of at least 0.05 seconds have a 1.0837x geometric speedup;
the more stable Round 17 comparison shows FFT and the established hot cases at their prior level or
slightly faster. No structural code regression was found.

## Files

- `round_19_reordered_mir_pipeline.csv`: complete O1 performance report.
- `round_19_vs_round_18.csv`: per-case comparison against the immediately preceding round.
- `round_19_vs_round_17.csv`: comparison against the more thermally stable Round 17 report.
