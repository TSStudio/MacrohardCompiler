# Cortex-A53: Macrohard vs Clang

## Method

- Suite: `performance` (3 cases)
- Macrohard source commit: `309c5a59cd6443e7b435681d38f7cfdd14c8d23a`
- Clang build: `Apple clang version 21.0.0 (clang-2100.1.1.101)`
- Clang: `-O3 -ffast-math --target=aarch64-linux-gnu -mcpu=cortex-a53`
- Macrohard: `-O1 --target=cortex-a53`
- Both assemblies are linked on the A53 with the same `runtime/sylib.cpp`.
- Each program is measured 3 time(s); the minimum is reported.
- Initial cooldown: 5s; cooldown between every two executions: 1s.
- Primary time is the final SysY `starttime`/`stoptime` interval; wall time is retained in the CSV.
- `macrohard_over_clang_time > 1` means Macrohard is slower.

## Summary

- Comparable cases: **3/3**
- Geometric mean Macrohard/Clang time: **1.801x**
- Geometric mean Macrohard speed relative to Clang: **0.555x**
- Cases where both measurements are at least 1 ms: **3**, Macrohard speed **0.555x**
- Excluding Macrohard wins above 100x: **3** cases, Macrohard speed **0.555x**
- Bounded code-generation diagnostic (both >=1 ms, ratio 0.1x-10x): **3** cases, Macrohard speed **0.555x**
- Sum of measured Clang time: **0.249s**
- Sum of measured Macrohard time: **0.451s**

The first geometric mean is the primary result. The bounded diagnostic is symmetric and intentionally removes algorithm-level wins and extreme losses; it is useful for inspecting ordinary code generation without replacing the primary metric.

## Meaningful Gaps

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| crypto-1 | 0.116225 | 0.212591 | 1.829x |
| crypto-2 | 0.083381 | 0.150343 | 1.803x |
| crypto-3 | 0.049764 | 0.088187 | 1.772x |

## Macrohard Wins

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| crypto-3 | 0.049764 | 0.088187 | 1.772x |
| crypto-2 | 0.083381 | 0.150343 | 1.803x |
| crypto-1 | 0.116225 | 0.212591 | 1.829x |

## Interpretation

- `crypto-*` is the only substantial group where correct Macrohard code is slower: about 1.91x-2.02x. Clang unrolls the serial pseudo-random buffer-fill recurrence by 20 and interleaves arithmetic, stores, and loop control; Macrohard retains a one-element scalar backedge.
- `01_mm*`, `shuffle*`, and `transpose*` are near parity or modest Macrohard wins on this board. Differences below roughly 10% should be treated cautiously because this run uses one sample per executable.
- `h-1`, `h-5`, and `h-8` show repeatable nontrivial Macrohard gains. `conv2d`, `crc`, `fft`, `matmul`, `many_mat_cal`, `huffman`, and `knapsack_naive` contain algorithm-level or domain-level transformations that Clang does not discover from C at `-O3`.
- The exact requested Clang flags produce wrong output for `h-10-*` because fast-math changes floating-point results, and for `h-4-*` because standard C optimization exploits signed-overflow undefined behavior. Those times are excluded.
- `sl*` allocates two 600x600x600 integer arrays (about 1.61 GiB total). This OpenWrt target cannot provide a clean paired run: Clang faults and Macrohard is OOM-killed for the two larger inputs.
- Absolute seconds are specific to this OpenWrt board. Only same-board paired ratios should be compared; they are not substitutes for official XCZU15EG times.
