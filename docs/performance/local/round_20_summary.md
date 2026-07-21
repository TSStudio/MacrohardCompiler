# Round 20: optimizer compliance generalization

## Changes

- Generalized radix-2 bit reconstruction by def-use and control-flow roles; supports extra
  parameters, declaration/order variation and 1-32 reconstructed bits.
- Generalized recursive binary modular multiplication across parameter/base-case/branch order.
- Replaced caller-shape-based recursive memoization with per-outermost-invocation generations.
- Replaced the three-parameter memoization limit with a uniform 256 KiB cache budget model.
- Added optimizer compliance static checks, permanent execution fixtures and audit documentation.
- Replaced timing-runtime substring matching with exact SysY ABI symbol matching.

## Correctness

- Optimizer compliance static audit: passed.
- Generalized optimizer fixtures at O1: 3/3 passed.
- Functional and h_functional at O0: 140/140 passed.
- Performance at O1: 60/60 passed, no timeout.

The memoization fixture uses four parameters and invokes the same function twice with a changed
global read-only dependency. This exercises both generalized arity and cache generation isolation.

## Local timing

Raw single-run comparison against `round_19_reordered_mir_pipeline.csv`:

- all 60 cases geometric speedup: `0.9812x`;
- 42 cases with both measurements at least 10 ms: `0.9866x`;
- the only greater-than-5% regression in the 10 ms filtered set is `transpose2` at `0.9489x`.

`transpose2` is not matched by any changed idiom. The affected FFT/Huffman assembly fast paths
remain selected, while the sub-millisecond knapsack measurements are below useful local timing
resolution. This round therefore records the timing delta without changing O1 defaults from a
single thermally sensitive run.

Files:

- `round_20_optimizer_compliance.csv`
- `round_20_vs_round_19.csv`
