# Contracted affine row wavefront

## Result

The accepted implementation was measured on the real Cortex-A53 with a 5-second initial cool
down, one second between cases, and three executions per case. The reported value is the minimum.

| Case | Contracted serial (s) | Ring wavefront (s) | Speedup |
| --- | ---: | ---: | ---: |
| `sl1` | 4.563122 | 2.795717 | 1.632183x |
| `sl2` | 1.518162 | 0.862579 | 1.760027x |
| `sl3` | 0.627778 | 0.442386 | 1.419073x |

The family geometric-mean speedup is **1.597463x**.

## Transformation

The proof accepts a three-dimensional canonical affine sweep with a dominating constant fill,
a unique current-point store, and completely classifiable same-object accesses. Future
lexicographic reads are first replaced by the dominating fill value. Storage contraction then
maps the first dimension to a power-of-two ring whose lifetime covers both recurrence and
wavefront distances. Finally, rows with the same sum of the first two induction variables run in
parallel, while the innermost loop remains sequential.

For the measured program this reduces the working object from about 864 MiB to a four-plane ring
of about 5.76 MiB. Observable output slices are copied only after their source row has completed.
The resulting persistent region dispatches once and uses one barrier between adjacent
wavefronts.

## Rejected variant

The earlier wavefront transform ran before storage contraction and retained the complete object.
It made `sl1` exceed the 30-second timeout and changed `sl2/sl3` to
2.707064/1.276726 seconds. The accepted result therefore depends on combining dependence proof,
future-read forwarding, ring storage, and row-level scheduling; parallelization alone is not
profitable.

## Validation

- O0 functional and high-functional: 140/140.
- O1 performance: 60/60; only `sl1/2/3` were cache misses.
- Optimizer compliance: 88/88, including a structurally independent observable-storage
  recurrence.
- Dynamic directed dimensions from 6 through 600 matched O0 output.

Raw data: `round_210_sl_default_a53.csv`, `round_211_sl_wavefront_a53.csv`,
`round_212_sl_ring_wavefront_a53.csv`, and `round_213_sl_ring_wavefront_full.csv`.
