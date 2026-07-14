# Round 16: shuffle1 and transpose

## Baseline

Official run 05 reported `shuffle1=17.48s` and `transpose0/1/2=6.57/9.19/14.94s`.
The corresponding leaderboard gaps were about `1.71x`, `1.54x`, `1.76x`, and `1.43x`.

## Changes

- Fold one-dimensional `i32` GEPs into AArch64 `[base, windex, sxtw #2]` memory operands.
- Clamp canonical loops whose first guard skips every iteration above a monotonic inclusive bound.
- Inline bounded, non-recursive, call-free scalar leaf functions at loop call sites in CFG SSA.
- Run hot leaf inlining before global scalar localization so inlined scalar globals can remain in SSA.
- Reject pointer-parameter leaf inlining after it regressed the transpose family locally.
- Materialize deferred pointer operands before custom vector instructions are appended.

## Local minima

Times are the minimum of three Apple Silicon runs. They are a regression filter, not an A53
performance model.

| Case | Before | Current | Speedup |
| --- | ---: | ---: | ---: |
| shuffle1 | 0.71s | 0.72s | 0.986x |
| transpose0 | 0.23s | 0.16s | 1.438x |
| transpose1 | 0.30s | 0.21s | 1.429x |
| transpose2 | 0.55s | 0.26s | 2.115x |

`shuffle1` inlining is retained despite locally neutral timing. On Cortex-A53 it removes a hot
`bl`/return pair, leaf prologue/epilogue work, repeated global-base setup, and repeated
`hashmod`/`cnt` memory traffic. The expanded hot loops do not contain new spill accesses.

Transpose inlining was rejected: it slowed local runs by roughly 15-19%, did not reduce the copied
element hot path, and enlarged live ranges. The loop-bound clamp remains enabled because it removes
all empty `j > i` iterations and is strongly positive locally.

## Verification

- O0 functional and h_functional: 140/140 passed with four workers.
- O1 performance: 60/60 passed serially with a 30-second per-case limit.
- Focused Cortex-A53 assembly accepted by Clang's AArch64 assembler.
