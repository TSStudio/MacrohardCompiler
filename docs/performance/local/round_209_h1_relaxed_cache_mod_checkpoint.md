# Round 209: idempotent cache and bounded modular combine

## Changes

1. Affine-state cache entries are complete, deterministic, aligned i32 words.
   Stable recursive invariants prove that concurrent writers for one state store
   the same encoding. Cache accesses therefore use ordinary `ldr/str`; the
   acquire/release barriers remain only in the pthread worker-pool protocol.
2. A nonnegative `mod+` parallel reduction already proves that the initial value
   and every worker result are in `[0,M)`, with `M <= INT_MAX/2`. Worker results
   and the initial value are now merged with `add`, `cmp`, and conditional
   subtract instead of `sdiv/msub` or a magic-number remainder sequence.
3. Signed and range-failure fallback paths retain the original signed `%`
   semantics.

## Cortex-A53 paired result

The baseline is commit `d13ed61`. Each result is the minimum of three correct
runs after a 5-second initial cooldown and 1-second inter-run cooldown.

| Case | Baseline (s) | Optimized (s) | Speedup |
| --- | ---: | ---: | ---: |
| `h-1-01` | 5.287161 | 4.919577 | 1.074719x |
| `h-1-02` | 0.643668 | 0.576563 | 1.116388x |
| `h-1-03` | 2.584454 | 2.352247 | 1.098717x |
| Geometric mean | | | **1.096475x** |

Raw data:

- `round_206_h1_atomic_mod_before_a53.csv`
- `round_207_h1_relaxed_cache_mod_after_a53.csv`

## Verification

- Static optimizer compliance audit passed.
- O1 optimizer compliance: 88/88.
- O0 functional and high-functional: 140/140 with four jobs.
- O1 performance: 60/60.
- Apple and Cortex-A53 h-1 outputs match all three reference outputs.
- The generated cache wrapper/resolver contain `ldr/str`, no cache
  `ldar/stlr`; the remaining acquire/release instructions synchronize the
  persistent pthread pool.
