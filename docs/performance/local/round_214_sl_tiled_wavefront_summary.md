# Tiled contracted affine wavefront

## A53 result

All values use three executions per case, a five-second initial cool down, and one second between
cases. The selected value is the minimum.

| Case | Contracted serial (s) | Row wavefront (s) | Tile 4 (s) | Tile 8 (s) |
| --- | ---: | ---: | ---: | ---: |
| `sl1` | 4.563122 | 2.795717 | 1.982937 | 1.973313 |
| `sl2` | 1.518162 | 0.862579 | 0.671497 | 0.689773 |
| `sl3` | 0.627778 | 0.442386 | 0.311298 | 0.351403 |

- Tile four versus row tasks: **1.370423x** geometric speedup.
- Tile four versus contracted serial: **2.189201x** geometric speedup.
- Tile eight versus tile four: **0.953397x** geometric speed; rejected.

## Correctness argument

The dependence proof establishes that retained cross-row dependencies have non-positive distance
in the sum of the first two affine coordinates. Tiles therefore execute in increasing
`tile_i + tile_j`; tiles on one frontier are independent, while each tile preserves the original
`i`, then `j`, then innermost-loop order.

Contracted storage adds another lifetime constraint. If `D` is the greatest proven frontier
dependence distance and `B` is the tile width, an old ring value may still be consumed through
frontier distance `D` while an index `B*D` planes ahead becomes ready. The ring period must be
strictly greater than `B*D`; the pass rounds upward to a power of two. A temporary eight-plane
implementation violated this strict inequality for `B=4,D=2` and correctly failed the parallel
output test. The accepted implementation uses 16 planes. The serial tiled schedule matched O0,
which isolated the failure to ring aliasing before the lifetime formula was corrected.

## Cost choice

Tile four cuts the number of barriers by roughly four while retaining enough frontier tasks for
four workers. Tile eight only marginally helps the largest case and regresses both smaller cases,
so four is the target cost-model constant. This decision is shared by all affine wavefronts and
does not inspect program names, dimensions, or input values.
