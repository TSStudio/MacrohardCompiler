# Round 205: symmetric contraction checkpoint

## Change

`symmetric-contraction` proves that a square conditional bilinear contraction is
unchanged when its two row indices are exchanged. It computes only the upper
triangle, mirrors each result into the lower triangle, and uses cyclic outer-loop
partitioning to balance the shrinking rows.

The proof uses loop roles, affine addresses, object identity, complete effect
coverage, and i32 wrapping semantics. It does not inspect source names, fixed
dimensions, inputs, or consumers of the resulting matrix.

## Cortex-A53 paired result

Each row is the minimum of three correct runs with a 5-second initial cooldown
and a 1-second cooldown between runs.

| Case | Disabled (s) | Enabled (s) | Speedup |
| --- | ---: | ---: | ---: |
| `matmul1` | 2.426013 | 1.235287 | 1.963927x |
| `matmul2` | 2.616426 | 1.030269 | 2.539556x |
| `matmul3` | 2.273394 | 1.138461 | 1.996901x |
| Geometric mean | | | **2.151526x** |

Across the current 28 long-case comparison set, these three results alone
contribute an estimated `1.085554x` geometric speedup.

Raw data:

- `round_202_symmetric_contraction_before_a53.csv`
- `round_203_symmetric_contraction_after_a53.csv`

## Verification

- O0 functional and high-functional: 140/140 passed with four jobs.
- O1 performance: 60/60 passed.
- Optimizer compliance: 88/88 passed, including a non-symmetric near miss.
- Static optimizer audit passed.
- A53 assembly retains the original conditional-dot NEON reduction, starts the
  inner domain at `j=i`, and writes both `(i,j)` and `(j,i)`.
