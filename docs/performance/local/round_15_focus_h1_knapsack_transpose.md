# Round 15 focused optimization

Date: 2026-07-13

Target cases: `h-1-*`, `knapsack_naive-*`, and `transpose0`.

## Changes

- Inline small, pure, fully tail-recursive integer functions at hot call sites, then lower the
  inlined recursion to a structured loop. This removes `main -> fun` calls in `h-1`.
- Localize direct scalar globals across SysY runtime calls that cannot mutate scalar program
  globals. `lim` is held in a register throughout the timed `h-1` loop.
- Thread empty machine blocks, remove unreachable blocks and coalesced copies, and omit
  unconditional branches to fallthrough blocks.
- Propagate nonzero scalar-parameter facts from terminating guards and remove redundant
  recursive base checks.
- Fold post-allocation copy/return diamonds to `csel` without introducing new live ranges.
- Use AArch64 compare immediates, two-instruction signed division by two, and shifted-add
  lowering for `3*x+1`, `5*x+c`, and `9*x+c` multiply-adds.
- Eliminate load-copy-store-back sequences in Structured MIR.
- Recognize periodic iota initialization loops and emit an eight-element NEON loop with a
  scalar tail.

## Local measurements

Measurements are minima on Apple Silicon. They are useful for regression screening, not as an
A53 performance model. See `round_15_focus_h1_knapsack_transpose.csv` for the raw comparison.

- `h-1-01`: 9.10s -> 7.44s, 1.223x.
- `knapsack_naive-1`: 79,251us -> 60,499us, 1.310x over 30 runs.
- `transpose0`: 0.22s -> 0.22s. The generated hot loop nevertheless drops one store per copied
  element, and initialization no longer executes a scalar branch for every element.

Four-way outer unrolling of the inlined `h-1` state machine was tested and rejected: it expanded
the function to roughly 500 assembly lines and regressed local time by about 5-7%.

## Correctness

- O0 `functional` + `h_functional`: 140/140 passed.
- O1 `performance`: 60/60 passed with a 30-second per-case limit.
- Focused LLVM IR was accepted by Clang.
- Focused Cortex-A53 assembly was accepted by Clang's AArch64 assembler.
