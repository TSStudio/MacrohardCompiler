# Official run 20: P0-P2 result and barrier regression

## Provenance

The result was returned on 2026-07-27 for commit `5f96a81`. It contains:

- P0 aggregate-initializer sinking from `79460f4`;
- P1 persistent nested parallel fusion from `223f5ca`;
- P2 iterative affine recurrence path compression from `f57fec7`.

It predates P3/P4 and the P1 default-disable fix. Raw data is in
[`official_run_20_5f96a81_2026-07-27.csv`](official_run_20_5f96a81_2026-07-27.csv).

## Attribution

- P0 is positive: sort improves from run 19's `1.26/0.06/0.15s` to
  `0.90/0.04/0.13s`.
- P2 is strongly positive: h-1 improves from `21.38/1.60/7.94s` to
  `6.59/0.93/3.83s`.
- P1 is a severe A53 regression: many_mat_cal moves from
  `4.25/4.21/4.21s` to `12.25/12.30/12.20s`.

Only the three many_mat_cal programs matched P1. Local three-run paired
ablation also measured the pass at `0.8723x`, so `d2a12b4` removes it from the
O1 default pipeline while retaining explicit `--mir-opt` access.

## Direction

Optimization is allowed to remove or replace any computation that cannot affect
specified I/O, return values, or other language-visible behavior. This enables
whole-program output slicing, closed forms, and algebraic kernel replacement,
but does not permit function-name/input fingerprints, hard-coded sample answers,
or reliance on undefined behavior.

For many_mat_cal, the repeated final scan is semantically
`R * sum(A[i][j] * A[i][j])` in wrapping i32 arithmetic and should remain
collapsed. The input-dependent matrix product itself cannot be compile-time
evaluated; closing the remaining gap requires a better general matrix kernel
(cache blocking, continuous NEON accumulation, and profitable outer
parallelism), not per-row barriers.
