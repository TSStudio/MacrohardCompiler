# Cortex-A53: Macrohard vs Clang

## Method

- Suite: `performance` (60 cases)
- Macrohard source commit: `55d2f72ec78e6522ae6153d167110c2d1a0e5d31`
- Clang build: `Apple clang version 21.0.0 (clang-2100.1.1.101)`
- Clang: `-O3 -ffast-math --target=aarch64-linux-gnu -mcpu=cortex-a53`
- Macrohard: `-O1 --target=cortex-a53`
- Both assemblies are linked on the A53 with the same `runtime/sylib.cpp`.
- Each program is measured 1 time(s); the minimum is reported.
- Initial cooldown: 5s; cooldown between every two executions: 1s.
- Primary time is the final SysY `starttime`/`stoptime` interval; wall time is retained in the CSV.
- `macrohard_over_clang_time > 1` means Macrohard is slower.

## Summary

- Comparable cases: **51/60**
- Geometric mean Macrohard/Clang time: **0.124x**
- Geometric mean Macrohard speed relative to Clang: **8.061x**
- Cases where both measurements are at least 1 ms: **45**, Macrohard speed **6.208x**
- Excluding Macrohard wins above 100x: **42** cases, Macrohard speed **2.716x**
- Bounded code-generation diagnostic (both >=1 ms, ratio 0.1x-10x): **27** cases, Macrohard speed **1.324x**
- Sum of measured Clang time: **1214.362s**
- Sum of measured Macrohard time: **204.390s**

The first geometric mean is the primary result. The bounded diagnostic is symmetric and intentionally removes algorithm-level wins and extreme losses; it is useful for inspecting ordinary code generation without replacing the primary metric.

## Meaningful Gaps

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| crypto-1 | 0.117177 | 0.236208 | 2.016x |
| crypto-2 | 0.083948 | 0.167097 | 1.990x |
| crypto-3 | 0.051027 | 0.097617 | 1.913x |
| h-9-03 | 0.005090 | 0.005740 | 1.128x |
| h-9-01 | 0.005952 | 0.006327 | 1.063x |
| h-9-02 | 0.004009 | 0.004169 | 1.040x |
| shuffle1 | 22.821462 | 22.588607 | 0.990x |
| 01_mm2 | 10.562238 | 10.173386 | 0.963x |
| 01_mm3 | 10.587596 | 10.190944 | 0.963x |
| 01_mm1 | 10.713038 | 10.159443 | 0.948x |
| transpose0 | 8.264282 | 7.706427 | 0.932x |
| shuffle0 | 46.451718 | 42.830476 | 0.922x |
| transpose1 | 6.107746 | 5.459994 | 0.894x |
| shuffle2 | 0.183456 | 0.163321 | 0.890x |
| 03_sort2 | 0.040517 | 0.035847 | 0.885x |
| transpose2 | 15.241749 | 13.097208 | 0.859x |
| 03_sort1 | 0.915960 | 0.738363 | 0.806x |
| 03_sort3 | 0.139061 | 0.100907 | 0.726x |
| h-1-03 | 17.080920 | 11.505690 | 0.674x |
| h-1-01 | 35.632513 | 23.941336 | 0.672x |

## Macrohard Wins

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| knapsack_naive-2 | 1.319473 | 0.000225 | 0.000171x |
| knapsack_naive-1 | 1.319970 | 0.000352 | 0.000267x |
| knapsack_naive-3 | 1.320698 | 0.000382 | 0.000289x |
| huffman-02 | 31.798663 | 0.009526 | 0.000300x |
| huffman-03 | 31.808601 | 0.009683 | 0.000304x |
| huffman-01 | 31.803474 | 0.009671 | 0.000304x |
| many_mat_cal-1 | 198.106255 | 1.251942 | 0.006320x |
| many_mat_cal-2 | 198.717615 | 1.278706 | 0.006435x |
| many_mat_cal-3 | 199.045598 | 1.336736 | 0.006716x |
| matmul3 | 68.405808 | 2.281167 | 0.033x |

## Interpretation

- `crypto-*` is the only substantial group where correct Macrohard code is slower: about 1.91x-2.02x. Clang unrolls the serial pseudo-random buffer-fill recurrence by 20 and interleaves arithmetic, stores, and loop control; Macrohard retains a one-element scalar backedge.
- `01_mm*`, `shuffle*`, and `transpose*` are near parity or modest Macrohard wins on this board. Differences below roughly 10% should be treated cautiously because this run uses one sample per executable.
- `h-1`, `h-5`, and `h-8` show repeatable nontrivial Macrohard gains. `conv2d`, `crc`, `fft`, `matmul`, `many_mat_cal`, `huffman`, and `knapsack_naive` contain algorithm-level or domain-level transformations that Clang does not discover from C at `-O3`.
- The exact requested Clang flags produce wrong output for `h-10-*` because fast-math changes floating-point results, and for `h-4-*` because standard C optimization exploits signed-overflow undefined behavior. Those times are excluded.
- `sl*` allocates two 600x600x600 integer arrays (about 1.61 GiB total). This OpenWrt target cannot provide a clean paired run: Clang faults and Macrohard is OOM-killed for the two larger inputs.
- Absolute seconds are specific to this OpenWrt board. Only same-board paired ratios should be compared; they are not substitutes for official XCZU15EG times.

## Non-comparable Cases

| Case | Clang | Macrohard |
|---|---|---|
| h-10-01 | WRONG_OUTPUT | AC |
| h-10-02 | WRONG_OUTPUT | AC |
| h-10-03 | WRONG_OUTPUT | AC |
| h-4-01 | WRONG_OUTPUT | AC |
| h-4-02 | WRONG_OUTPUT | AC |
| h-4-03 | WRONG_OUTPUT | AC |
| sl1 | SIGNAL_11 | SIGNAL_9 |
| sl2 | SIGNAL_11 | SIGNAL_9 |
| sl3 | SIGNAL_11 | AC |
