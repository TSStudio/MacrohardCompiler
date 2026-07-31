# Official Run 27 Analysis

Revision under test: `da26d00`

Raw report: `official_run_27_da26d00_2026-07-31.csv`

## Run 26 to Run 27

For the 45 cases whose two measured times are both nonzero, the geometric
speedup `run26 / run27` is `0.9854x`, so the whole suite regressed by about
`1.46%`.

| Family | run26 / run27 | Result |
|---|---:|---|
| h-4 | 1.5740x | improved |
| FFT | 1.3215x | improved |
| many_mat_cal | 1.2512x | improved |
| matmul | 1.1997x | improved |
| sl | 1.0361x | mixed |
| h-1 | 0.9350x | regressed |
| crypto | 0.8401x | regressed |
| h-5 | 0.8312x | regressed |
| h-8 | 0.6990x | regressed |
| sort | 0.5958x | regressed |

CRC changed from `0.00s` to `0.01s` in all three cases. The official timer
cannot express a ratio for these values, but assembly inspection confirmed a
real fixed-overhead regression.

## Root Causes And Recovery

1. `modular-add-strength-reduce` was applying a runtime-guarded replacement to
   signed `% M` even when no static interval was available. In CRC this changed
   later inline decisions and introduced 18 `_xor` calls; in crypto it added
   435 assembly lines. The pass now rewrites ordinary signed remainder only
   with a static `(-2M,2M)` proof. CRC and crypto assembly return byte-for-byte
   to run 26.
2. Extending that pass had dropped the old
   `parallel_modular_conditional_subtract` marker. h-1 worker reductions
   therefore used a full magic-number remainder instead of `add/cmp/csel`.
   Restoring the general marker makes h-1 instructions identical to run 26.
3. Four-thread thunks emitted `b result` even when `result` was the immediately
   following block. This branch was in h-5, h-8, and sl regions. It is now
   emitted only when a smaller region has an inactive-thread path; those
   families again have the same instruction stream as run 26.
4. `vectorize-copy` was unprofitable for crypto's fixed 16-element copy because
   runtime overlap checks dominated two vector iterations. Constant copies
   shorter than 32 elements now remain scalar; dynamic and large FFT copies
   retain NEON lowering.

## Validation

- O0 functional: 140/140
- O1 functional: 140/140
- O1 optimizer compliance: 82/82
- O1 performance correctness: 60/60
- Local performance geometric speedup over the preceding local report: 1.0479x
- Focused A53 checks: CRC, crypto, h-1, h-4, h-5, h-8, FFT, and sort all
  produced correct output.

Focused A53 reports:

- `local/round_116_regression_recovery_a53.csv`
- `local/round_117_sort_h5_a53.csv`
- `local/round_118_clang_sort_h5_a53.csv`

The OpenWrt A53 host killed `sl1` with exit code 137 under its local memory
limit. The repaired `sl1` instruction stream is otherwise identical to run 26.
