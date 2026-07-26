# Round 65 guarded recurrence validation

## Correctness

- Optimizer compliance O1: 36/36.
- Functional and h_functional O0: 140/140 with four workers.
- Performance O1: 60/60, single-threaded, 30-second timeout.
- Performance cooling: 5 seconds before the suite and 1 second between cases.

## Full comparison

Compared with `round_64_full.csv`, the local geometric speedup is `1.4669x`.
This number is not attributed to guarded recurrence batching: five unrelated MIR pass files were
already modified in the worktree, and the comparison includes a roughly 400x Huffman change.
The report is retained as a whole-worktree checkpoint.

## Pass isolation

Scanning all 60 optimized MIR files found exactly three current triggers: `h-1-01`, `h-1-02`, and
`h-1-03`. The matcher contains no case or function identity checks; independent compliance cases
exercise radix-2, radix-4, and radix-8 transitions.

Five interleaved enabled/disabled runs use the minimum sample:

| Case | Enabled (s) | Disabled (s) | Benefit |
|---|---:|---:|---:|
| h-1-01 | 1.675704 | 3.663102 | 2.186008x |
| h-1-02 | 0.158691 | 0.342487 | 2.158201x |
| h-1-03 | 0.809118 | 1.782881 | 2.203487x |

Geometric pass benefit: `2.182486x`. Every enabled and disabled output matched.
