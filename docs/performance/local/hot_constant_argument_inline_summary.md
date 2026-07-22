# Hot Constant-Argument Region Inline Checkpoint

Date: 2026-07-22

Implementation checkpoint: `7c44ab8`

## Change

- Inline bounded scalar-parameter callees from cyclic call sites when at least one argument is a
  compile-time constant.
- Require an acyclic call graph, no pointer parameters, no entry prologue, and no
  alloca/parallel/vector pseudo operations.
- Bound callee CFG size, instruction count, per-caller growth, and number of inline sites.
- Run bounded SCCP and CFG cleanup between two inline rounds so the second round can consume
  constant dispatch and newly exposed constant call arguments.
- Perform purity analysis and global scalar localization after both rounds.
- Fold constant-condition SSA `select` instructions in SCCP.

The transform uses only CFG shape, call-graph reachability, constant lattice values, and static
cost budgets. It does not inspect source names, paths, inputs, or expected outputs.

## Correctness

- Optimizer compliance audit: passed.
- O1 optimizer compliance assembly: 5/5 passed.
- O0 functional and h_functional: 140/140 passed with four test jobs.
- O1 performance: 60/60 passed, no timeout, single test job, 30 second limit.

The new compliance case uses a generic stateful window function called with a constant width from
a hot loop. Its O1 LLVM output must contain no remaining call to that function.

## Cooling Protocol

- Five-second cooldown immediately before the first performance execution.
- One-second cooldown before every subsequent performance execution.
- Cooldown occurs after compilation/linking and outside the measured interval.
- Defaults apply to full tests, standalone benchmarks, and pass ablation; environment variables
  can override both delays for smoke tests.

## Local Performance

Baseline: `nonnegative_modular_reduction_min2.csv`.

| Group | Cases | Geometric speedup |
| --- | ---: | ---: |
| huffman | 3 | 2.4180x |
| Baseline >= 0.1s | 32 | 1.0852x |
| Non-huffman, baseline >= 0.1s | 29 | 0.9989x |

| Case | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| huffman-01 | 1.037000s | 0.426393s | 2.4320x |
| huffman-02 | 1.038995s | 0.409007s | 2.5403x |
| huffman-03 | 1.023391s | 0.447223s | 2.2883x |

The all-positive-time 60-case geometric ratio is 0.9608x because many cases report only hundreds
of microseconds and are dominated by timer quantization. The meaningful non-huffman group is
geometrically unchanged, so there is no broad negative-performance signal.
