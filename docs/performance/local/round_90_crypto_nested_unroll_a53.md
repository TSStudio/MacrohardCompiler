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
- Geometric mean Macrohard/Clang time: **1.674x**
- Geometric mean Macrohard speed relative to Clang: **0.597x**
- Cases where both measurements are at least 1 ms: **3**, Macrohard speed **0.597x**
- Excluding Macrohard wins above 100x: **3** cases, Macrohard speed **0.597x**
- Bounded code-generation diagnostic (both >=1 ms, ratio 0.1x-10x): **3** cases, Macrohard speed **0.597x**
- Sum of measured Clang time: **0.250s**
- Sum of measured Macrohard time: **0.420s**

The first geometric mean is the primary result. The bounded diagnostic is symmetric and intentionally removes algorithm-level wins and extreme losses; it is useful for inspecting ordinary code generation without replacing the primary metric.

## Meaningful Gaps

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| crypto-1 | 0.116702 | 0.198162 | 1.698x |
| crypto-2 | 0.082972 | 0.140220 | 1.690x |
| crypto-3 | 0.050100 | 0.081958 | 1.636x |

## Macrohard Wins

| Case | Clang (s) | Macrohard (s) | Macrohard/Clang |
|---|---:|---:|---:|
| _none_ | - | - | - |

## Interpretation

- On the comparable set, Macrohard uses 1.674x Clang's time; ratios near 1 should be treated as measurement noise.
- AC status is checked for both executables before a case contributes to any geometric mean.
- Algorithm-level wins and ordinary code-generation differences are reported separately by the bounded diagnostic; neither is silently discarded from the primary mean.
- Absolute seconds are specific to this OpenWrt board. Only same-board paired ratios should be compared; they are not substitutes for official XCZU15EG times.
