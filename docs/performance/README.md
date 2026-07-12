# Official performance history

This directory stores the official Cortex-A53 performance reports exactly as returned by the
remote judge. The run number is chronological; `official_run_01_baseline.csv` records timed-out
cases as `TLE,300.0` rather than treating them as successful measurements.

Local Apple Silicon measurements are stored separately under `local/`. They are regression
signals only and must not be mixed with official Cortex-A53 times. Each optimization round should
record a before/after pair produced on the same machine with the same timeout and test inputs.

Files:

- `official_run_01_baseline.csv`: first saved report, 53 AC and 7 TLE.
- `official_run_02.csv`: first all-AC report after MIR/SSA optimization work.
- `official_run_03_2026-07-12.csv`: latest report supplied on 2026-07-12.
- `official_run_03_vs_leader.csv`: Macrohard time versus the best reported team for each case.
- `local/round_04_before_5addcea.csv`: local M5 baseline from commit `5addcea`.
- `local/round_04_after_worktree.csv`: local M5 result after the current optimization round.
- `local/round_04_comparison.csv`: per-case local speedup (`before / after`).
