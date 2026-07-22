# Crypto power-of-two remainder checkpoint

Baseline: commit `9a75537`. Candidate includes generic tiny closed-region inlining,
per-global interprocedural mod/ref localization, and exact signed power-of-two
remainder lowering.

Each baseline/candidate pair was alternated five times after a 5 second initial
cooldown, with 1 second between executions. The table records the minimum SysY
program timer value.

| Case | Baseline (s) | Candidate (s) | Speedup |
| --- | ---: | ---: | ---: |
| crypto-1 | 0.040809 | 0.027930 | 1.4611x |
| crypto-2 | 0.025988 | 0.021140 | 1.2293x |
| crypto-3 | 0.018586 | 0.013908 | 1.3364x |

The three-case geometric mean speedup is **1.3389x**. All generated outputs
matched the expected results. Optimizer compliance tests passed 6/6, including
negative dividends, negative divisors, and `INT_MIN` for the new remainder path.
