# Local Performance Round 08

## Scope

Round 08 contains the following default O1 changes after round 07:

- exact-address load forwarding and redundant store-back elimination;
- pure integer `Select` lowering to AArch64 `csel`;
- liveness-constrained mixed caller/callee register allocation;
- call-free mutable global scalar localization through SSA construction.

The range-proved `memory-cell-promote` pass was implemented and tested on `h-8`, but is not in
the O1 preset. It reduced static memory operations but regressed interleaved local execution by
roughly 20%-40% because conditional updates introduced phi-edge traffic. The default pipeline
therefore keeps the smaller local forwarding result and does not accept that regression.

## Correctness

- O0 functional and h_functional: 140/140 passed.
- O1 performance: 60/60 passed with a 30 second per-case timeout.
- LLVM IR generated for directed `Select`, global scalar, and `h-8` cases was accepted by clang.

## Raw Round Comparison

The raw wall-time comparison against round 07 reports:

- comparable cases: 60;
- geometric speedup: 0.9155x;
- cases below 0.95x: 36.

This run has a broad host timing shift of about 0.1 seconds. Very short unchanged programs such
as CRC, FFT2, scheduling, and h-9 all move in the same negative direction, so the raw geometric
mean is not a reliable estimate of generated-code performance for this round.

The long matmul cases are less sensitive to that fixed overhead and show the intended register
allocation effect:

| Case | Round 07 wall time | Round 08 wall time | Speedup |
|---|---:|---:|---:|
| matmul1 | 4.15 s | 2.89 s | 1.436x |
| matmul2 | 4.15 s | 3.24 s | 1.281x |
| matmul3 | 4.16 s | 2.91 s | 1.430x |

For `matmul1`, an additional same-session assembly comparison reduced internal timed execution
from about 3.75 seconds to 2.33-2.41 seconds and reduced static stack references from 51 to 9.

`h-8-01` with the default pipeline remained approximately neutral in interleaved tests
(old 0.38-0.40 seconds user time, new 0.37-0.41 seconds) while removing one repeated load and one
store. The more aggressive DP-cell promotion result was rejected as described above.

## Files

- `round_08_after_memory_csel_mixed_ra.csv`: raw round 08 benchmark output.
- `round_08_vs_round_07.csv`: unadjusted per-case comparison against round 07.
