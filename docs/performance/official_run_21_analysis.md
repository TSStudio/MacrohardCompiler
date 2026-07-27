# Official Run 21 Analysis

Commit: `92602e9`

The raw official result is stored in
`official_run_21_92602e9_2026-07-27.csv`. Ratios below compare the official
Cortex-A53 time with `local/latest_full_test.csv` from Apple Silicon.

| Case | Official (s) | Local (s) | Official / local | Assessment |
| --- | ---: | ---: | ---: | --- |
| matmul1 | 5.85 | 0.042169 | 138.73x | Actionable A53 regression |
| matmul2 | 5.70 | 0.039788 | 143.26x | Actionable A53 regression |
| matmul3 | 7.25 | 0.039511 | 183.49x | Actionable A53 regression |
| many_mat_cal-2 | 4.16 | 0.073919 | 56.28x | Architecture gap; hot loop is contiguous |
| h-10-01 | 0.02 | 0.000295 | 67.80x | Below timer resolution |
| h-10-03 | 0.07 | 0.001015 | 68.97x | Too small for ratio-driven tuning |

## Matmul root cause

`terminal-matrix-aggregate` contracts the materialized result matrix to one
signed minimum per row. Its AArch64 row kernel holds 32 output columns in
eight NEON accumulators. For every 32-column block it scans all 1000 source
rows with a 4000-byte row stride, so the multi-megabyte input is revisited
about 32 times for each output row. This is cache-hostile on Cortex-A53.

The previous conditional-dot kernel processes four contiguous 4000-byte rows
per output element. Although it writes the full result matrix, its streams are
regular and it was about twice as fast in prior official runs. The pass remains
available through `--mir-opt=terminal-matrix-aggregate`, but is removed from
the O1 default schedule.

## Many-matrix assessment

The generated A53 kernel uses a 4 KiB row accumulator, eight-row source
unrolling, and contiguous 16-element NEON blocks. It does not exhibit the
4000-byte fragmented scan introduced by the terminal aggregate pass. Its
large local/official ratio is therefore not enough evidence for a rollback;
the official time also improved from roughly 12.2 seconds to 4.2 seconds.
