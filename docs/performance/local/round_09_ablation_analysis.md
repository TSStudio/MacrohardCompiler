# Round 09 MIR pass ablation

The experiment contains 60 all-pass baselines and 19 single-pass-disabled variants, with three
runs per case. All 1200 rows completed. The only failed disabled variant was `tail-recursion` on
`h-1-01`, which timed out after 30 seconds.

`round_09_all_mir_passes_min_summary.csv` uses the minimum repeated time. Results below use the
18 cases whose baseline minimum is at least 0.5 seconds, avoiding cold-start and 0.01-second timer
quantization. A benefit above 1 means disabling the pass was slower, so the pass helped.

| Disabled pass | Geometric benefit | Changed assemblies | Decision |
| --- | ---: | ---: | --- |
| bitwise-loop-idiom | 1.5671x | 6 | keep; 14.72x on each Huffman case |
| repeat-reduction | 1.4243x | 3 | keep; 8.19x on each many-matrix case |
| tail-recursion | 1.1662x | 6 | keep; 3.50-3.66x on measured h-1 cases, one TLE without it |
| loop-canon | 1.0188x | 18 | keep; enables the roughly 5x 01_mm vector path |
| repeat-div-rem-pow2 | 1.0121x | 3 | keep |
| vectorize-muladd | 1.0008x | 3 | keep; roughly 5x on each 01_mm case |
| const-prop | 1.0084x | 24 | keep |
| loop-unroll | 1.0098x | 6 | keep |
| memory-cell-promote | 1.0076x | 3 | remain experimental; h-8 results are neutral/mixed |
| parallel-mark | 1.0019x | 0 | disable by default; no backend effect and threading is deferred |

Six disabled variants produced byte-identical assembly for all 60 cases: `algebraic-simplify`,
`cf-simplify`, `const-fold`, `dce`, `licm-lite`, and `parallel-mark` (plus any metadata-only
effects represented by that list). Their measured runtime differences are noise in this suite;
the semantic simplifiers remain enabled because they feed later transforms on other programs.

The production O1 preset therefore keeps all previous passes except `parallel-mark`.
`memory-cell-promote` was already outside the preset and remains opt-in.

After changing the preset, `scripts/run_full_tests.sh` passed all 140 O0 functional cases and all
60 O1 performance cases with no failures or timeouts.
