# Round 191: memory promotion and division-unroll checkpoint

## Changes

- `memory-cell-promote` now requires at least two eliminated dynamic memory
  accesses beyond its entry load and exit flushes.
- `loop-invariant-cell-promote` is enabled by default after adding the missing
  dominance condition: an address index declared inside the loop cannot be
  evaluated at loop entry.
- `partial-unroll` permits a larger growth budget for loops containing integer
  division while retaining the smaller budget for call-bearing loops.

All decisions use MIR data flow, scope, side effects, and target-independent cost;
none inspect source paths, function names, inputs, or benchmark identities.

## Cortex-A53 results

The h-8 comparison uses three repetitions on the same remote A53. Round 187 is
the cost-model-only baseline and round 189 additionally enables invariant-cell
promotion.

| Case | Baseline (s) | Candidate (s) | Speedup |
| --- | ---: | ---: | ---: |
| h-8-01 | 4.559287 | 4.146147 | 1.0996x |
| h-8-02 | 4.543185 | 4.148714 | 1.0951x |
| h-8-03 | 4.547034 | 4.132515 | 1.1003x |

The h-8 geometric speedup is `1.0983x`.

For the division-loop growth budget, round 184 is the pre-change baseline and
round 188 is the three-repetition candidate:

| Case | Baseline (s) | Candidate (s) | Speedup |
| --- | ---: | ---: | ---: |
| sl2 | 2.272575 | 2.080078 | 1.0925x |
| sl3 | 1.004973 | 0.964876 | 1.0416x |

The two-case geometric speedup is `1.0668x`; all five measured cases combine to
`1.0856x`. Apple AArch64 execution passes 6/6 targeted h-8 and SL cases, and the
optimizer compliance suite passes 86/86.

## Recovery

`scripts/rebuild_historical_assembly.py h-8-02` independently rebuilt revision
`b0ecb32` and reproduced historical SHA-256
`40f40e2a52bf6bc54d804cdbdc8a08242435e01d226e34ef11016bb3594df47f`.
The general recovery procedure is documented in
[`regression_recovery.md`](regression_recovery.md).
