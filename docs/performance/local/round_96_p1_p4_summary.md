# Round 96: sort, h-5, conv2d, and local initialization

## Scope

- Guarded recursive void-call versioning and inlining.
- General i32 dot-reduction vectorization and wider AXPY lowering.
- Affine aggregate propagation with producer-consumer deforestation.
- Power-of-two digit-helper expansion and demand-aware local-array initialization.
- Zero-padded square i32 stencil versioning with scalar borders and NEON interiors.

## Correctness

| Suite | Optimization | Result |
| --- | --- | ---: |
| functional + h_functional | O0 | 140 / 140 |
| functional + h_functional | O1 | 140 / 140 |
| optimizer compliance | O1 | 74 / 74 |
| performance | O1 | 60 / 60 |

The performance run used one test process, a five-second initial cooldown,
one-second inter-case cooldowns, and a 30-second per-case limit.

## Local comparison

The complete Apple Silicon performance run has a **1.0671x geometric
speedup** over `round_94_many_register_tile_full.csv`. Very short cases are
dominated by timer and process noise, so the larger kernels are more useful
for deciding whether a transform should remain enabled.

| Family | Representative local speedups |
| --- | --- |
| h-5 | 2.34x, 2.39x, 2.34x |
| conv2d | 0.96x, 1.92x, 2.07x |
| many_mat_cal | 0.94x, 1.93x, 2.03x |
| sort | 1.09x, 0.78x, 0.73x |

For the stencil transform, the real Cortex-A53 measurements were all correct
and improved from `48.78/16.97/9.62 ms` to `40.35/13.74/5.99 ms`, or
approximately **1.21x/1.24x/1.61x**.

## Artifacts

- `round_96_p1_p4_functional_o0.csv`
- `round_96_p1_p4_functional_o1.csv`
- `round_96_p1_p4_performance_o1.csv`
- `round_96_vs_round_94.csv`
