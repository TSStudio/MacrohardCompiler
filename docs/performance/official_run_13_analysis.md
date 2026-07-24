# Official run 13 target analysis

## Required improvement

All 60 cases are accepted. Cases reported as `0.00` by either side are excluded from ratio
calculation because they do not define a finite speed ratio.

- 47 cases have positive Macrohard and leader times.
- Geometric mean of `Macrohard time / leader time`: **2.024009x**.
- 34 cases with Macrohard time at least one second have a geometric gap of **2.317798x**.

For the next optimization campaign, the frozen local pre-optimization baseline is
`docs/performance/local/round_37_ordered_recurrence_full.csv`. Success requires:

```text
geomean(round_37_seconds / optimized_seconds) > 2.024009
```

The same positive-time case set must be used on both sides. Program timers are preferred over
wall time, performance runs remain single-threaded, and each run uses the configured 5-second
initial and 1-second inter-case cooldown.

## Concentrated gaps

The largest stable gaps are not backend noise:

| Family | Macrohard / leader | Main implication |
| --- | ---: | --- |
| `01_mm` | 19.7-66.3x | Missing whole-loop/matrix algebra transformation or effective multicore/SIMD kernel. |
| `h-1` | 3.37-6.29x | Current modular reduction parallel path still leaves major scalar or synchronization cost. |
| `many_mat_cal` | 4.12-4.16x | A53 row kernel and/or worker utilization is far behind the leading tiled parallel kernel. |
| `matmul` | 3.71-4.00x | Requires outer-row parallelism plus an efficient contiguous dot-product kernel. |
| FFT | about 3.18x | Recurrence-heavy butterfly remains mostly sequential despite pure-call cleanup. |
| `h-5` | about 1.57x | Ordered triangular reductions need stronger recurrence/address scheduling. |

The 2.024009x goal cannot be reached through isolated peepholes. It requires broad loop-kernel
formation, multicore execution for proven DOALL regions, and A53 NEON/cache-aware lowering.
Activation must continue to depend only on IR semantics, affine dependence, alias/range proof,
and target cost models; source names, input values, and expected outputs are forbidden.
