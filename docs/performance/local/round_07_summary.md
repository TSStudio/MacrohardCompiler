# Local Round 07 Summary

Baseline: `round_06_after_adaptive_ra_neon.csv`

Current: `round_07_after_a53_scalar_cache.csv` at commit `164ff43`

- Correctness: 60/60 AC
- Compared cases: 60
- Raw wall-clock geometric speedup (`round06_time / round07_time`): **0.9614x**
- Raw change in geometric-mean speed: **-3.86%**
- Cases reported as more than 5% slower: 29

The raw result uses one outer wall-clock sample per case. This host run has a visibly larger
fixed process-launch overhead than round 06, especially on sub-second cases. It conflicts with
interleaved program-internal measurements of the affected optimizations: the three radix-sort
cases improved by about 1.68x to 1.88x, while recursive-base inlining improved the three naive
knapsack cases by about 1.06x to 1.08x. Therefore this CSV is retained as the requested raw
measurement, but it is not sufficient evidence of a code-generation regression.

Per-case data is stored in `round_07_vs_round_06.csv`.
