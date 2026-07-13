# Round 10 Clang Oracle and Unroll Recheck

## Method

- Treat SysY sources as C with `tools/sysy_clang_compat.h` and compile with
  `clang -O2 -target aarch64-linux-gnu -mcpu=cortex-a53`.
- Compare the handwritten backend with Clang output as an optimization oracle only.
- Recheck generated Apple Silicon executables after a 45 second cooldown.
- Alternate baseline/experimental execution order between rounds.
- Use six paired runs. `base_over_experimental > 1` means the experiment is faster.
- Duplicate samples caused by an orphaned benchmark process were collapsed to the
  minimum sample for each `(case, variant, run)` before analysis.

## Results

| Case | Experiment | Geometric speedup | Decision |
| --- | --- | ---: | --- |
| `h-5-01` | two independent reduction accumulators | 0.7793x | reject |
| `matmul1` | two independent reduction accumulators | 0.8530x | reject |
| `sl1` | factor-2 unroll of an innermost runtime-division loop | 1.1607x | keep |

The reduction experiment increased live ranges and register pressure enough to
overwhelm instruction-level parallelism in the current allocator. Clang combines
its unrolling with stronger address induction, paired loads, and register allocation,
so reduction unrolling should be reconsidered only after those backend pieces exist.

The retained `partial-unroll` pass is intentionally narrow: canonical, call-free,
innermost loops containing signed integer division. It does not expand existing
NEON idioms or ordinary memory loops.

## Validation

- O0 functional and hidden-functional: 140/140 passed.
- O1 performance correctness: 60/60 passed.
