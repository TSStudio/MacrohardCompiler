# Official run 14 target analysis

## Provenance

This result is the official evaluation reported for commit
`5fd7b3a0e50e16bf6eb69a48fafd193d3d0bd3f7`.

All 60 cases passed. Cases shown as `0.00` by either side are excluded because
they do not define a finite speed ratio.

## Updated target

- 47 cases have positive Macrohard and leader times.
- Geometric mean of `Macrohard time / leader time`: **1.444197x**.
- 31 cases with Macrohard time at least one second have a geometric gap of
  **1.507170x**.
- Relative to official run 13, Macrohard's 47-case geometric speed improved
  by **1.627111x**.

The frozen local baseline remains
`docs/performance/local/round_37_ordered_recurrence_full.csv`. The current
success criterion is therefore:

```text
geomean(round_37_seconds / optimized_seconds) > 1.444196861
```

The same 47 positive-time official cases must be used for the local comparison.

## Remaining concentrated gaps

The largest remaining families are `many_mat_cal` (about 4.1x), `h-1`
(about 3.0-3.9x), FFT (about 3.2x), `crypto` (about 1.6-1.7x), and `h-5`
(about 1.57x). `01_mm`, `matmul`, transpose, and most small kernels are now
at or near the current leader.
