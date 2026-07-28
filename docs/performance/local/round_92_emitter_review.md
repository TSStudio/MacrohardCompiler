# AArch64 Emitter Immediate Selection Review

## Scope

This round independently reviews the emitter changes that shorten constant
materialization and select immediate forms without changing Machine IR:

- choose the shorter `movz`/`movn` constant sequence;
- use shifted add/sub immediates where encodable;
- use `cmn` for comparisons against an encodable negative constant;
- fold constant multiplication by zero, one, minus one, powers of two, and
  one plus a power of two;
- lower zero-addend `madd` and zero-minuend `msub` to `mul` and `mneg`;
- move floating-point positive zero directly from the architectural zero
  register.

## Correctness

- Optimizer compliance static audit: passed.
- Uncached Apple O0 functional and h_functional: 140/140 passed.
- Uncached Apple O1 functional and h_functional: 140/140 passed.
- Cortex-A53 assembly validation: all 160 public functional, h_functional,
  and performance outputs assembled successfully with Clang's AArch64
  assembler.
- Eight representative binaries executed successfully on the Cortex-A53
  OpenWrt target with both the old and new emitter.

## Code Size

Every changed public performance assembly has the same or fewer instructions.
Representative reductions include:

| Group | Instructions removed per assembly |
| --- | ---: |
| huffman | 18 |
| transpose | 15 |
| sort | 9 |
| crypto | 9 |
| h-10 | 9 |
| FFT | 8 |
| h-1 | 4 |
| many_mat_cal | 4 |

No performance assembly gained instructions.

## Timing

The one-run representative Cortex-A53 geometric speedup is `0.992290x`.
Individual results range from `0.963001x` to `1.019168x`, so this is treated
as measurement noise and not as a demonstrated runtime improvement. The
change is retained for lower code size and shorter dependency-free constant
materialization sequences, with no observed systematic target regression.

The single-run Apple full-suite result is also noise dominated by sub-
millisecond cases and is not used as evidence for or against the emitter
change.

## Artifacts

- `round_90_emitter_review_functional_o0.csv`
- `round_90_emitter_review_functional_o1.csv`
- `round_91_emitter_same_source_baseline.csv`
- `round_91_emitter_same_source_candidate.csv`
- `round_91_emitter_same_source_comparison.csv`
- `round_92_emitter_a53_baseline.csv`
- `round_92_emitter_a53_candidate.csv`
- `round_92_emitter_a53_comparison.csv`
