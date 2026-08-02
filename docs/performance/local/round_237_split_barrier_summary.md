# Round 237: split wavefront barriers

All A53 numbers below use three repetitions, a 5-second initial cooldown,
1-second inter-case cooldown, and process affinity `2-3`.

| Configuration | sl1 | sl2 | sl3 |
| --- | ---: | ---: | ---: |
| pure spin, four participants (`round_230`) | 4.658726 | 2.242734 | 1.688374 |
| two participants (`round_231`) | 6.491417 | 2.184585 | 1.135825 |
| split barriers, tile 4 (`round_237`) | 3.754303 | 1.146676 | 0.523041 |

The final row is `1.241x / 1.956x / 3.228x` faster, with an inverse-time
geometric mean of about **1.99x**. Reducing the proof-level partition count to
two was rejected because it regressed the large case and interval DP.

Tile ablation used the same cooperative barrier: tile 4 gave the best family
balance, tile 8 helped only the largest case, and tile 16 increased latency for
the two smaller inputs. A runtime-selected tile was also rejected because it
prevented constant tile arithmetic from simplifying and required the largest
ring allocation.

The emitted call sites are intentionally distinct:

- lexicographic affine sweep: `__macrohard_parallel_cooperative_barrier`;
- contained interval DP: `__macrohard_parallel_barrier`.

Full local validation (`round_238`) passed 91/91 optimizer compliance cases,
140/140 O0 functional cases, and 60/60 O1 performance cases. Relative to the
previous local full report, inverse-time geometric mean was **1.1122x**.
