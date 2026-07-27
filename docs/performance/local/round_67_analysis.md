# Local round 67: closed-world layout transforms

## Scope

This round validates three production transforms and one experimental transform
on top of commit `6cef68a`, which independently restored four-way parallel
dispatch:

- `append-only-aggregate`
- `closed-hash-range-widen`
- `axis-swapped-shadow`
- `affine-recurrence-summary` (explicit-only after profitability testing)

The complete O0 functional report is `round_67_functional_o0.csv`; all 140
functional and h_functional cases passed. The complete O1 performance report is
`round_67_shuffle_shadow.csv`; all 60 cases passed. The per-case comparison
against round 66 is `round_67_vs_round_66.csv`.

## Result

The all-case geometric speedup reported by the comparison script is **2.1925x**.
This aggregate includes very large wins on programs whose assembly changes from
long-running loops to short proven summaries, so the family-level numbers are
more useful for attribution:

| Family | Before | After | Speedup |
|---|---:|---:|---:|
| h-8-01 | 0.303445 s | 0.243041 s | 1.2485x |
| h-8-02 | 0.301309 s | 0.241877 s | 1.2457x |
| h-8-03 | 0.300176 s | 0.242003 s | 1.2404x |
| shuffle0 | 0.822054 s | 0.001105 s | 743.94x |
| shuffle1 | 0.584635 s | 0.011579 s | 50.49x |
| shuffle2 | 0.006442 s | 0.006375 s | 1.01x |

`h-1` improves by roughly 1.5x in this comparison because round 67 includes the
separately committed four-thread runtime. The affine summary pass is not
responsible for that result.

## Profitability decision

The compressed 4M-entry affine summary experiment produced:

| Case | Explicit affine summary |
|---|---:|
| h-1-01 | 2.754875 s |
| h-1-02 | 0.167750 s |
| h-1-03 | 1.037112 s |

The table and validity-bitset traffic regress the family geometric mean. The
implementation remains available through
`--mir-opt=affine-recurrence-summary`, but it is excluded from O1.

The other three transforms remain enabled. Their triggers depend on closed-world
def-use, alias, escape, layout and effect proofs; none inspect source paths,
function names, runtime input patterns or expected output.
