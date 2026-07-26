# Official run 12 analysis

## Summary

All 60 performance cases are accepted. This confirms the destructive-update register retargeting
fix from `a66f999`: `h-9-01/02/03`, which failed in run 11, now pass remotely.

Among the 48 cases with positive accepted times in both reports, run 12 is `1.0002x` faster than
run 11 geometrically. The only visible changes at report precision are roughly `0.3-0.4%` faster
Huffman, `0.25%` faster `transpose0`, and `0.21%` slower `transpose1`; these are below the level
needed to attribute to a compiler change.

## Current priorities

- `h-4` and `h-5` dominate the remaining long-running scalar gap.
- `sl1/2/3` remain about `1.28-1.35x` behind the reported leaders.
- `crypto` has a large relative gap but low absolute time.
- `many_mat_cal` is already below two seconds, but remains about `1.72x` behind the best report;
  the next A53 version uses four-row cache tiling to reduce private temporary-row traffic.

The then-experimental guarded exact-shift recurrence batching was measured separately and was not
enabled in O1; therefore its local regression does not affect this official baseline. The original
narrow matcher was later retired and replaced by the general `ArithmeticRecurrenceProof` consumer.
