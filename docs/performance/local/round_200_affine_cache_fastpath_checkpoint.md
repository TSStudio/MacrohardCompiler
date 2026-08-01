# Round 200: affine cache fast-path checkpoint

## Change

`affine-cache-fastpath` consumes the proof metadata produced by
`affine-state-cache` and versions the transformed function into a thin cache-hit
wrapper plus the original cold resolver. It is deliberately the final O1 pass,
after effect analysis and parallel outlining.

The matcher uses parameter roles, cache type/capacity and residual-recursion
checks. It does not inspect function names, source locations, input values or a
fixed statement count. A zero cache slot and every out-of-range state call the
original resolver.

## A53 result

Paired runs use three repetitions per case and compare the minimum time.

| Case | Before (s) | After (s) | Speedup |
| --- | ---: | ---: | ---: |
| h-1-01 | 5.255885 | 5.282796 | 0.9949x |
| h-1-02 | 0.722738 | 0.632775 | 1.1422x |
| h-1-03 | 2.685831 | 2.586657 | 1.0383x |

Family geometric speedup: **1.0567x**.

## Rejected follow-up

Passing an explicit “the wrapper already observed an empty slot” fact into the
resolver removed one atomic load on misses, but increased the A53 resolver frame
from 2048 to 2064 bytes and introduced an extra callee-save register. The paired
result regressed, so this variant was rolled back rather than hidden behind the
default preset.

## Verification

- Build passed.
- Optimizer compliance: 87/87.
- Final A53 assembly retains the persistent parallel worker and dispatch.
- Positive and rejection cases both check the fast-path metadata.
