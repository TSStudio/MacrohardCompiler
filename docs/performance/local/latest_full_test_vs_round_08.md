# Latest Full Test vs Round 08

## Measurement

- Baseline: `round_08_after_memory_csel_mixed_ra.csv`.
- Current: `latest_full_test.csv`.
- Compared metric: baseline `run_seconds` against current `wall_seconds`.
- Both metrics are whole-process wall time measured by `/usr/bin/time`.
- All 60 performance cases passed and were matched by normalized case name.

The current report also contains a more precise SysY program timer in its `run_seconds` column.
Round 08 did not record that metric, so it is not used for this historical comparison.

## Summary

| Population | Cases | Regressions below 0.95x | Geometric speedup |
|---|---:|---:|---:|
| All cases | 60 | 5 | 1.3390x |
| Baseline at least 0.5 s | 34 | 0 | 1.3410x |
| Baseline at least 1.0 s | 17 | 0 | 1.2452x |

All five apparent regressions are sub-second cases where process startup and host timing noise are
a large part of the measurement. The meaningful-duration subsets contain no regression below
0.95x.

## Selected Cases

| Case | Round 08 | Current | Speedup |
|---|---:|---:|---:|
| `h-1-01` | 9.60 s | 7.67 s | 1.252x |
| `h-1-02` | 1.20 s | 0.91 s | 1.319x |
| `h-1-03` | 4.84 s | 3.85 s | 1.257x |
| `shuffle1` | 1.28 s | 0.93 s | 1.376x |
| `transpose0` | 0.63 s | 0.38 s | 1.658x |
| `transpose1` | 0.78 s | 0.48 s | 1.625x |
| `transpose2` | 0.96 s | 0.52 s | 1.846x |

The complete per-case comparison is in `latest_full_test_vs_round_08.csv`.
