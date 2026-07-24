# Round 62 target result

## Scope

- Frozen local baseline:
  `docs/performance/local/round_37_ordered_recurrence_full.csv`
- Current full run:
  `docs/performance/local/round_62_full.csv`
- Official reference:
  `docs/performance/official_run_14_2026-07-24.csv`
- Comparison set: the same 47 official cases for which both Macrohard and
  the leader have positive measured times.

## Result

- Official geometric gap, `Macrohard / leader`: **1.444196861x**
- Local geometric speedup, `round 37 / round 62`: **1.663660396x**
- Goal ratio, `local speedup / official gap`: **1.151962341**
- Margin above the requested goal: **15.1962%**

The strict requested inequality is satisfied:

```text
1.663660396 > 1.444196861
```

## Current-round optimization

`row-update-interchange` recognizes a semantically proven triangular row
update and exchanges the short scalar reduction for a contiguous k-outer
`VectorAxpy`. It does not inspect function names, test names, dimensions, or
input values.

The five-run paired minimum experiment in
`round_61_row_update_h5.csv` measured:

| Case | Pass benefit |
| --- | ---: |
| `h-5-01` | 1.346878x |
| `h-5-02` | 1.344997x |
| `h-5-03` | 1.345374x |
| Geometric mean | **1.345749x** |

## Validation

- Optimizer static compliance audit: passed
- O1 optimizer compliance: 19/19 passed
- O0 functional and h_functional: 140/140 passed with 4 workers
- O1 performance: 60/60 passed, no timeout
- Performance execution: serial, 5-second initial cooldown and 1-second
  inter-case cooldown

The single-run full-suite comparison against round 52 reports a **1.0404x**
geometric speedup across all 60 cases. Sub-millisecond cases remain dominated
by timer noise; the paired five-run result above is the acceptance measurement
for the new pass.

## Next focus

The next optimization round prioritizes the remaining large official gaps in
`h-1` and `many_mat_cal`. Candidate work must remain general and proof-driven:
loop recurrence summarization and vector reduction for `h-1`, and cache-aware
matrix-loop restructuring plus parallel work partitioning for
`many_mat_cal`.
