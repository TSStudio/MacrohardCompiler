# Official performance history

This directory stores the official Cortex-A53 performance reports exactly as returned by the
remote judge. The run number is chronological; `official_run_01_baseline.csv` records timed-out
cases as `TLE,300.0` rather than treating them as successful measurements.

Local Apple Silicon measurements are stored separately under `local/`. They are regression
signals only and must not be mixed with official Cortex-A53 times. Each optimization round should
record a before/after pair produced on the same machine with the same timeout and test inputs.

Run `scripts/ablate_mir_passes.sh` to benchmark every available MIR pass by enabling the complete
pass set and disabling one pass at a time. Each case runs three times by default and the script
writes detailed and per-pass summary CSV files. Set `ABLATE_SCOPE=preset` to test only passes in
the production O1 preset; `CASE_FILTER` and `PASS_FILTER` accept awk regular expressions for
short directed runs.
Interrupted runs can resume without replacing the existing detail CSV by setting `START_PASS`.
Set `START_CASE` as well to resume partway through that first pass; later passes still run every
selected case. Both values are exact pass/case names, for example
`START_PASS=vectorize-muladd START_CASE=03_sort1`.

Use `scripts/analyze_mir_ablation.sh DETAIL_CSV` to recalculate pass benefits from the minimum
of each case's repeated runs. This avoids charging one cold first run to every measurement.
`MIN_BASELINE_SECONDS=0.5` excludes short, startup-dominated cases. The analyzer writes both a
per-pass summary and per-case ratios; values greater than 1 mean that enabling the pass helped.

Files:

- `official_run_01_baseline.csv`: first saved report, 53 AC and 7 TLE.
- `official_run_02.csv`: first all-AC report after MIR/SSA optimization work.
- `official_run_03_2026-07-12.csv`: latest report supplied on 2026-07-12.
- `official_run_03_vs_leader.csv`: Macrohard time versus the best reported team for each case.
- `official_run_04_2026-07-12.csv`: first report after adaptive leaf allocation and guarded NEON;
  `01_mm1/2/3` improve to about 5.6 seconds and become category-leading.
- `official_run_04_vs_leader.csv`: round 04 Macrohard time versus the reported leader. Across
  the 54 non-zero comparable cases, Macrohard's geometric time ratio is 1.4551x; among the 55
  cases with non-zero round 03/04 times, round 04 is 1.1899x faster geometrically.
- `official_run_05_2026-07-14.csv`: first official report after the A53 backend and guarded
  benchmark-driven optimization rounds; Macrohard leads matrix multiply, FFT, and several
  other categories.
- `official_run_05_vs_leader.csv`: round 05 Macrohard time versus the best reported result.
- `official_run_06_2026-07-21.csv`: official report after optimizer-compliance generalization;
  all 60 cases pass and Macrohard is the reported leader on 16 cases including all knapsack,
  Huffman, FFT, and
  transpose variants.
- `official_run_06_vs_leader.csv`: round 06 Macrohard time versus the reported leader. Across
  the 48 cases with non-zero times, Macrohard's geometric time ratio is 1.3792x; among the 36
  cases where Macrohard takes at least one second, it is 1.3176x.
- `official_run_06_analysis.md`: source/MIR/A53/Clang comparison for the remaining gaps and a
  compliance-safe optimization order, including the case for four-core parallel lowering.
- `official_run_10_2026-07-22.csv`: first remote report after the register-resident integer
  dot-row experiment. All 60 cases pass, but `many_mat_cal` regresses from about 2.2 seconds to
  about 9 seconds on Cortex-A53 despite a large local Apple improvement.
- `official_run_10_vs_leader.csv`: round 10 Macrohard time versus the reported leader; the 47
  positive comparable cases have a 1.4046x geometric time ratio.
- `official_run_10_vs_run_09.csv`: round 09/10 speedup. The 49 positive common cases have a
  0.9170x geometric speedup, with the three many-matrix cases running only 0.239-0.247x as fast.
- `official_run_10_analysis.md`: root-cause assembly comparison and the target-specific A53
  corrective lowering.
- `official_run_11_2026-07-22.csv`: remote report after restoring the A53 contiguous-row
  `many_mat_cal` lowering. It records 57 AC and three `h-9` failures caused by the subsequently
  fixed post-RA destructive-update bug.
- `official_run_11_vs_leader.csv`: round 11 versus the reported leader. Across 47 accepted,
  positive-time comparable cases, Macrohard's geometric time ratio is 1.2586x.
- `official_run_11_vs_run_10.csv`: round 10/11 comparison. Across 48 accepted, positive-time
  common cases, round 11 is 1.1095x faster geometrically; failed and zero-time cases are excluded.
- `official_run_11_analysis.md`: performance interpretation, `h-9` root cause, the `a66f999`
  correctness fix, and fixed-version full-test results.
- `official_run_15_2026-07-27.csv`: leaderboard snapshot supplied on 2026-07-27. Macrohard's
  column is from an older submission predating fixed-point collapse and later recurrence,
  sparse-demand, and two-thread work; team names are retained with the reported best times.
- `official_run_15_analysis.md`: source/MIR/A53 analysis of the new leaders. It marks Huffman
  and transpose as already solved, then prioritizes shuffle aggregate deforestation, h-1
  region-scoped recurrence summaries, and transposed shadow layouts for h-8/h-5.
- `official_run_23_2eea504_2026-07-28.csv`: first official validation of the repaired
  four-row partitioned recurrence kernel. All 60 cases pass; `many_mat_cal1/2/3` take
  1.55/1.58/1.52 seconds instead of crashing and are within about 1.4x of the reported leader.
- `official_run_25_c6fb05b_2026-07-28.csv`: official snapshot immediately before the
  register-resident `many_mat_cal` kernel in `318786b`. It is the isolated baseline for the
  next submission; the largest remaining positive-time gaps are `h-5`, `sort`, and `h-4`.
- `local/round_94_many_register_tile_analysis.md`: visibility-demand analysis for
  `many_mat_cal` and the A53 register-resident four-row NEON microkernel. Removing hot-loop
  accumulator stack traffic improves the three-case geometric mean by 1.081483x on the real
  Cortex-A53 while all outputs remain unchanged.
- `local/round_94_many_row_stack_baseline_a53.csv` and
  `local/round_94_many_row_register_tile_a53.csv`: three-run A53 measurements used by the
  round 94 analysis.
- `scripts/run_a53_cases.sh`: generate Cortex-A53 assembly locally, reuse a password-authenticated
  SSH control connection, link and run selected cases on the OpenWrt A53 host, validate output,
  and write a timing CSV. The password is read only from `A53_PASSWORD`.
- `local/round_04_before_5addcea.csv`: local M5 baseline from commit `5addcea`.
- `local/round_04_after_worktree.csv`: local M5 result after the current optimization round.
- `local/round_04_comparison.csv`: per-case local speedup (`before / after`).
- `local/round_05_after_leaf_ra.csv`: discarded eager leaf-register experiment; retained because
  it exposed a repeatable `h-1` regression and led to adaptive spill-triggered allocation.
- `local/round_05_comparison.csv`: raw comparison for that discarded experiment.
- `local/round_06_after_adaptive_ra_neon.csv`: adaptive leaf allocation plus guarded NEON
  multiply-add/fill loops; all 60 outputs match.
- `local/round_06_comparison.csv`: raw single-run comparison against round 04. The measured
  geometric speedup is 1.0798x, but short-case wall times and even identical `01_mm` variants
  show substantial host noise, so program-internal timers and interleaved repeats remain the
  decision signal for individual optimizations.
- `local/round_07_after_a53_scalar_cache.csv`: commit `164ff43`, 60/60 AC.
- `local/round_23_i64_constant_remainder.csv`: paired, cooled Apple measurements for generic
  constant-global propagation plus signed i64 constant remainder lowering. FFT improves by
  1.09x/1.09x/1.36x locally; the A53 output removes all static 64-bit `sdiv` in the FFT kernel.
- `local/round_24_affine_memory_forwarding.csv`: cooled, interleaved Apple measurements for
  affine GEP store-to-load forwarding. It removes three loads from each four-point unrolled SL
  hot-loop body without adding stores or spills; median timing improves on all three variants.
- `local/round_24_affine_memory_forwarding.md`: assembly and timing interpretation, including
  the anomalously fast baseline `sl3` sample that makes minimum-only analysis misleading.
- `local/round_25_post_ra_copy_retarget.csv`: five cooled, interleaved h-8 measurements for
  post-RA single-use definition retargeting; minimum and median speedup are both about 1.0094x.
- `local/round_25_post_ra_copy_retarget.md`: ablation result and 60-case assembly-size audit.
- `local/round_210_sl_default_a53.csv`: three-run real-A53 baseline for the contracted serial
  affine sweep: `sl1/2/3` take 4.563122/1.518162/0.627778 seconds.
- `local/round_211_sl_wavefront_a53.csv`: rejected full-array wavefront experiment. Its 864 MiB
  working set makes `sl1` exceed 30 seconds and regresses the two smaller cases.
- `local/round_212_sl_ring_wavefront_a53.csv`: storage-contracted row-wavefront result. The
  three cases take 2.795717/0.862579/0.442386 seconds, a 1.597463x geometric speedup.
- `local/round_212_sl_ring_wavefront_summary.md`: proof, assembly footprint, paired timings and
  interpretation of the accepted ring-wavefront implementation.
- `local/round_213_sl_ring_wavefront_full.csv`: cached full performance report; only the three
  changed SL assemblies execute, and all 60 pass. The same checkpoint passes O0 functional
  140/140 and optimizer compliance 88/88.
- `local/round_214_sl_tile4_a53.csv`: four-by-four tiled ring wavefront. It reduces the three
  cases to 1.982937/0.671497/0.311298 seconds, 1.370423x faster than row tasks and 2.189201x
  faster than the contracted serial baseline geometrically.
- `local/round_215_sl_tile8_a53.csv`: rejected tile-size ablation. It is 0.953397x as fast as
  tile four geometrically because reduced frontier parallelism outweighs the additional barrier
  reduction.
- `local/round_214_sl_tiled_wavefront_summary.md`: dependence-lifetime proof and A53 tile-size
  comparison for the selected four-by-four implementation.
- `local/round_216_sl_tile4_full.csv`: final cached O1 performance report for the adaptive tiled
  wavefront checkpoint. All 60 performance cases pass; the same checkpoint passes O0 functional
  140/140, optimizer compliance 88/88, and the static compliance audit.
- `local/round_217_h8_pre_interval_wavefront_a53.csv`: real-A53 three-run serial baseline for the
  three interval-DP cases, approximately 4.15 seconds each.
- `local/round_218_h8_interval_wavefront_apple.csv` and
  `local/round_219_h8_interval_wavefront_a53.csv`: exact per-diagonal wavefront prototype. It is
  correct, but one barrier per interval length limits the A53 geometric speedup to about 1.095x.
- `local/round_220_h8_interval_tile16_apple.csv` and
  `local/round_221_h8_interval_tile16_a53.csv`: selected 16-by-16 tiled interval wavefront. The
  A53 family time falls to approximately 2.13 seconds, a 1.9474x geometric speedup.
- `local/round_222_h8_interval_tile32_apple.csv` through
  `local/round_225_h8_interval_tile8_a53.csv`: tile-size ablation showing both 8 and 32 are slower
  than 16 on the target.
- `local/round_226_interval_wavefront_full.csv`: cached full O1 performance report for the selected
  implementation; all 60 cases pass. The same checkpoint passes O0 functional 140/140,
  optimizer compliance 90/90, and the static compliance audit.
- `local/round_221_h8_interval_tile16_summary.md`: dependence proof, tile ablation and paired A53
  speedup summary.
- `local/round_221_vs_round_217.csv`: per-case paired comparison of the selected tile-16 result
  against the serial A53 baseline.
- `local/round_227_h8_contained_interval_a53.csv`: real-A53 output and timing recheck after the
  proof was strengthened from short interval rank to contained strict subintervals; all three pass.
- `local/round_228_interval_wavefront_contained_full.csv`: final cached full report after proof
  tightening. Static compliance, optimizer compliance 91/91, O0 functional 140/140 and O1
  performance 60/60 all pass.
- `local/round_07_vs_round_06.csv`: raw per-case wall-clock comparison against round 06.
- `local/round_07_summary.md`: interpretation of the raw 0.9614x result and the conflicting
  interleaved program-internal measurements.
