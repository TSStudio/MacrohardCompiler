# Round 13: Cortex-A53 backend checkpoint

Date: 2026-07-13

## Scope

- Added loop-aware spill weights and conservative live-through range splitting.
- Added computation sinking to shorten machine-level live ranges.
- Added adjacent `ldr/str` merging into `ldp/stp`, including callee-save pairs.
- Added post-register-allocation scheduling for Cortex-A53 loop blocks.
- Added four-worker functional regression; performance regression remains serial.

## A53 scheduling policy

- Schedule only inside one machine basic block, in windows of at most 16 instructions.
- Build RAW, WAR, and WAW dependencies from allocated physical registers.
- Treat calls, parameter setup, custom vector operations, and every instruction touching a
  spilled virtual register as scheduling barriers.
- Preserve the order of potentially aliasing memory operations.
- Prefer independent adjacent instructions and complementary load/store, integer,
  multiply/divide, and floating-point resources.
- Move loads earlier when an independent instruction can fill the load-use delay.
- Separate ordinary loads; keep adjacent loads/stores only when they can become one
  `ldp/stp` instruction.
- Reordering does not change register allocation, spill count, copy count, frame size, or
  machine instruction count.

## Directed static check

The following O1 cases all changed instruction order while retaining identical total
instruction, `mov/fmov`, single-memory-operation, and pair-operation counts compared with
the pre-DAG backend:

`h-5-01`, `matmul1`, `h-8-01`, `sl1`, `03_sort1`, `01_mm1`, `transpose1`,
`many_mat_cal-1`, and `h-1-01`.

## Correctness

Command:

```sh
scripts/run_full_tests.sh
```

Results:

- O0 `functional` + `h_functional`: 140/140 passed, 0 failed, 0 timeout.
- O1 `performance`: 60/60 passed, 0 failed, 0 timeout.
- Functional suites used four workers; performance used one worker and a 30-second
  per-case timeout.

Apple Silicon timing is not used to enable or reject the Cortex-A53 scheduler because the
host is out-of-order and does not model the A53 dual-issue in-order pipeline.
