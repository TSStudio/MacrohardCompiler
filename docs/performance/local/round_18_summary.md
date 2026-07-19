# Local Performance Round 18

## Scope

Round 18 adds `memoize-pure-recursion`, a conservative O1 MacroIR transformation for pure,
branching integer recursion with overlapping-state structure. It uses a compiler-generated,
bounded open-addressed cache in BSS. A full table falls back to the original recursion, so the
capacity heuristic cannot change program semantics. Each lookup probes at most 16 slots, bounding
the overhead when the state space is much larger than the cache.

The pass requires all of the following:

- scalar `i32` return and one to three scalar `i32` parameters;
- at least two self-call sites and no calls to any other function;
- no loops, array locals, external writes, or indexed stores;
- one parameter decreases by a positive constant at every self call;
- every other state parameter is unchanged or expressed as itself minus a pure expression;
- exactly one external call, directly from a non-loop region of `main`.

These restrictions prevent stale cache reuse and avoid slowing linear recursion, effectful
recursion, or dynamically repeated top-level calls. The pass is source-structure based and does
not inspect input files or case names.

## Correctness

- O0 functional and h_functional: 140/140 passed.
- O1 performance: 60/60 passed with no timeout.
- An O1 MacroIR scan matched only `knapsack_naive-1`, `knapsack_naive-2`, and
  `knapsack_naive-3` among the 60 performance programs.
- The generated Apple AArch64 programs matched all three expected outputs.

## Performance

The comparison uses the SysY internal program timer. The recursive state space drops from an
exponential call tree to at most the number of distinct `(i, w)` states, approximately
`(N + 1) * (W + 1)`, or 3926 states for `N=25`, `W=150`.

| Case | Round 17 | Round 18 | Speedup |
|---|---:|---:|---:|
| `knapsack_naive-1` | 0.082964 s | 0.000018 s | 4609x |
| `knapsack_naive-2` | 0.087523 s | 0.000005 s | 17505x |
| `knapsack_naive-3` | 0.085362 s | 0.000020 s | 4268x |

All three optimized intervals are below 0.1 ms locally and should round to `0.00 s` at the
official scoreboard's two-decimal precision. The all-case raw geometric speedup is 1.5884x, but
that number is dominated by the near-zero knapsack denominator. Other per-case changes in the
single run are thermal and launch noise: the pass did not match those programs, so their generated
code is unchanged.

## Files

- `round_18_pure_recursion_memo.csv`: complete O1 performance report.
- `round_18_vs_round_17.csv`: per-case comparison against Round 17.
- `round_18_knapsack_memo_smoke.csv`: initial five-second smoke run; its `h-1-01` timeout is the
  intentionally short smoke limit, not a regression.
