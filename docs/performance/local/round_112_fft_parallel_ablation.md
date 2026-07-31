# FFT recurrence/cache/parallel A53 ablation

## Scope

All target measurements used the supplied Cortex-A53 machine, three executions
per case, the minimum execution time, a 5 second initial cooldown, and a 1
second cooldown between executions. The experiments never inspect source paths,
function names, inputs, or expected outputs.

The tested recurrence is described semantically as:

```text
state(0) = 1
state(i + 1) = state(i) * invariant_key mod positive_modulus
```

The rootless parallel version initializes each static chunk with binary modular
exponentiation of `invariant_key` to the chunk's lower bound. The root-cache
version materializes the recurrence values in a table. Both are available as
explicit MIR experiments but are disabled in the O1 preset.

## Rootless stage parallel matrix

The serial comparison is
`round_105_fft_without_stage_cache_a53.csv`.

| Configuration | fft0 | fft1 | fft2 | Geomean speedup |
|---|---:|---:|---:|---:|
| 2 threads, threshold 32768 | 0.336300 | 0.706743 | 0.002380 | 0.9160x |
| 2 threads, threshold 262144 | 0.348901 | 0.733125 | 0.002383 | 0.8935x |
| 4 threads, threshold 32768 | 0.330390 | 0.680064 | 0.002376 | 0.9339x |
| 4 threads, threshold 262144 | 0.347897 | 0.735201 | 0.002378 | 0.8941x |

Even the best configuration is neutral on the two substantial cases
(`0.9992x` geometric speedup for fft0/fft1) and regresses the short case.
Consequently the recurrence stage is not parallelized by default.

## Serial root cache

Both sides of this comparison disable `parallel-mark`, so root-table traffic is
the only intended difference.

| Case | Strict serial | Serial root cache | Speedup |
|---|---:|---:|---:|
| fft0 | 0.335168 | 0.410996 | 0.8155x |
| fft1 | 0.708690 | 0.868808 | 0.8157x |
| fft2 | 0.002189 | 0.003557 | 0.6154x |

The table adds a full write stream and a later read stream. On Cortex-A53 this
cost exceeds the saved modular recurrence, so `stage-recurrence-cache` remains
explicit-only.

## Independent pointwise loop

The source loop

```c
while (i < d) {
    a[i] = multiply(a[i], b[i]);
    i = i + 1;
}
```

has no recurrence between iterations and remains the only default FFT
`ParallelFor`. Comparing the default with the strict-serial assembly gives:

| Case | Serial | Pointwise parallel | Speedup |
|---|---:|---:|---:|
| fft0 | 0.335168 | 0.324836 | 1.0318x |
| fft1 | 0.708690 | 0.691747 | 1.0245x |
| fft2 | 0.002189 | 0.001801 | 1.2154x |

All three cases improve; the geometric speedup is `1.0871x`. This loop remains
parallel in O1.

## Historical parallel recheck

`parallel-worker-unroll` produces byte-identical h-1 assembly with the current
backend, so it has no current effect. `parallel-modular-versioning` still
changes h-4, but h-4-01 regresses from `2.811721` seconds to `7.682486` seconds
(`0.3660x`) on the A53. It remains disabled by default. The larger h-4 cases
exceed the local 30 second test limit and were not used to make the decision.

## Validation

- Optimizer compliance runtime: 82/82.
- Optimizer static proof audit: passed.
- O0 functional and h_functional: 140/140.
- O1 functional and h_functional: 140/140.
- O1 performance: 60/60.
- Full performance report: `round_115_fft_modular_parallel_full.csv`.
