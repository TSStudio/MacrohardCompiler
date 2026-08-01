# Round 194: affine storage contraction checkpoint

## Change

- Enable the generic `affine-array-contraction` MacroIR pass in O1.
- Prove arbitrary-rank canonical affine loop nests with one current-element
  store, no calls, and no lexicographically future reads.
- Replace the full private array with a power-of-two ring containing exactly
  the required outer dependence distance.
- Preserve only complete last-dimension slices demanded by observable
  `putarray` calls.
- Split proof and materialization into separate compilation units. The split
  preserves the pre-split `sl1.s` SHA-256 exactly.

## Correctness and compliance

- optimizer static compliance: passed
- optimizer compliance: 87/87
- O0 functional: 140/140
- O1 performance: 60/60
- generalized 2D contraction: accepted and transformed
- generalized 3D contraction: accepted and transformed
- escaping/unknown-use rejection: left unchanged

## A53 paired results

The raw measurements are in `round_193_affine_storage_a53.csv`.

| Case | Before (s) | After (s) | Speedup |
| --- | ---: | ---: | ---: |
| `sl2` | 2.080078 | 1.526886 | 1.363x |
| `sl3` | 0.964876 | 0.624262 | 1.545x |

The geometric speedup for the two directly comparable cases is `1.451x`.
`sl1`, which could not complete with the previous roughly 864 MiB global
working set on the constrained OpenWrt host, now passes in 4.570211 seconds.

## Recovery

This optimization is committed independently and remains controllable with
`--mir-disable=affine-array-contraction`. Historical assemblies can be rebuilt
by `scripts/rebuild_historical_assembly.py`; the recovery path was verified by
rebuilding `h-8-02.s` at commit `b0ecb32` and matching its archived SHA-256.
