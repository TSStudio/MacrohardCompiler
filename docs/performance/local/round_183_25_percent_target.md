# Round 183: 25% geometric-speed target

## Baseline and metric

The baseline is official run 29 (`4aea26a`). The primary optimization set contains
the 28 cases whose Macrohard time in that run is greater than 0.1 seconds. Speedup
is `baseline_time / candidate_time`, combined with the geometric mean.

## Recoverable historical regressions

`historical_fastest_official.csv` records independently rebuilt assembly hashes and
official timings. Replacing each run-29 time with this compiler's historical best
time gives:

- 28 primary cases: `1.135316x` geometric speedup (`+13.53%`);
- 44 cases with positive times on both sides: `1.096772x` (`+9.68%`).

The largest recoverable primary regressions are:

| Family | Largest run-29 / historical-best ratio |
| --- | ---: |
| `h-4` | `1.628845x` |
| `many_mat_cal` | `1.443299x` |
| `h-8` | `1.392405x` |
| `matmul` | `1.294606x` |
| `sl` | `1.266667x` |

The historical assembly is a diagnostic oracle, not a per-case dispatch mechanism.
Recovery must be expressed as current, general optimization logic and validated by
same-source assembly comparison plus paired Cortex-A53 execution.

## Remaining target

After recovering all known primary regressions, reaching `1.25x` still requires:

```text
1.25 / 1.135316 = 1.101015x
```

That is an additional `+10.10%` geometric-speed improvement on the recovered
baseline. The work therefore has two distinct parts: recover known regressions,
then obtain new gains from the remaining hot kernels without benchmark-specific
matching.
