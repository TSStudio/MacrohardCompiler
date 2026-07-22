# Round 21: modular stepping and row-partition parallelism

## Changes

- Added an exact closed-form summary for constant modular stepping loops. The fast path uses
  i64 arithmetic and a first-step overflow guard; all other inputs execute the original loop.
- Extended affine dependence analysis to prove row-major slices of the form
  `base[outer * stride + inner]`, with the inner loop bounded by the same stride.
- Added closed-world array-parameter disambiguation. Two parameter arrays are considered
  distinct only when every visible call passes distinct concrete global or local array objects.
- Split runtime-divisor loops into a factor-four main loop and scalar tail. Constant divisors
  retain guarded unrolling because the AArch64 constant-division sequence is already cheap.
- Tightened the row-slice proof so each matched access must occur inside the corresponding
  inner loop, and included calls nested in aggregate initializers in call-site analysis.
- Full-test runs now preserve the preceding performance CSV and automatically emit a comparison.

## Correctness

- Optimizer compliance static audit: passed.
- Optimizer compliance execution fixtures at O1: 7/7 passed.
- Functional and h_functional at O0: 140/140 passed.
- Performance at O1: 60/60 passed, no timeout.
- Hardened row-slice analysis was rechecked on all three conv2d programs; generated assembly
  linked and matched the expected output in every case.

The performance harness waits 5 seconds before the first performance case and 1 second between
performance cases. Functional tests remain four-way parallel; performance tests remain serial.

## Local timing

Against the immediate pre-round checkpoint `crypto_sl_conv_before_011f65c.csv`, the single full
run geometric speedup over all 60 cases is `1.5150x`:

| Group | Case speedups |
| --- | --- |
| conv2d | `75.83x`, `68.77x`, `77.15x` |
| crypto | `1.32x`, `2.65x`, `2.10x` |
| sl | `1.65x`, `1.55x`, `1.67x` |

The conv2d gain is primarily the generic O(count) to O(1) modular-stepping summary. A separate
four-pair alternating run measured `83.31x`, `79.67x`, and `110.56x`; all outputs matched.

Against the tracked round 20 full report, the all-case geometric speedup is `1.9912x`. This
comparison also includes optimizations committed between round 20 and this checkpoint, so it is
useful as a project checkpoint rather than an isolated-pass measurement.

Apparent regressions in `01_mm*`, `shuffle*`, `transpose2`, `many_mat_cal*`, and `matmul*` were
checked against the `011f65c` baseline: their generated Apple assembly is byte-identical after
the unroll cost-model fix. The remaining differences are single-run timing and thermal noise.

Files:

- `round_21_modular_parallel.csv`
- `round_21_vs_round_20.csv`
- `conv_modular_step_paired_min.csv`
- `crypto_sl_conv_before_011f65c.csv`
- `crypto_sl_conv_vs_011f65c.csv`
- `crypto_sl_conv_pre_cost_fix.csv`
- `latest_full_test_previous.csv`
- `latest_full_test_vs_previous.csv`
