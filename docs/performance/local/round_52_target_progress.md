# Round 52 Target Progress

## Frozen comparison

- Baseline: `round_37_ordered_recurrence_full.csv`
- Current full run: `round_52_full.csv`
- Compared cases: 47 cases whose official times are positive for both Macrohard and the leader
- Strict local geometric speedup: `1.587200748x`
- Official leader speed ratio to beat: `2.024009x`
- Remaining multiplicative gain: `1.2752x`

All 18 optimizer-compliance cases, 140 O0 functional cases, and 60 O1 performance
cases passed in round 52.

## Round 56 checkpoint

Propagating tail-backedge metadata through tail-call inlining made the then-experimental exact-shift
recurrence batching effective in the hot parallel worker. The narrow implementation measured here
was later retired; the current pass uses the generalized `ArithmeticRecurrenceProof`:

| case | enabled min (s) | disabled min (s) | speedup |
|---|---:|---:|---:|
| h-1-01 | 1.750689 | 3.707928 | 2.117982x |
| h-1-02 | 0.164544 | 0.348125 | 2.115695x |
| h-1-03 | 0.841785 | 1.804683 | 2.143876x |

The three-case geometric speedup is `2.125813x`. Holding all other round 52
measurements fixed, this projects the strict 47-case score to about `1.66547x`;
another `1.2153x` broad geometric gain is still required.
