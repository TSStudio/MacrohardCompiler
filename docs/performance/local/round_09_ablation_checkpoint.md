# Round 09 MIR Pass Ablation Checkpoint

## State

The interrupted all-pass ablation has 1023 complete data rows out of 1200:

- baseline: 60/60 cases complete;
- 16 pass-removal variants: 60/60 cases complete each;
- `vectorize-muladd`: 3/60 cases complete (`01_mm1`, `01_mm2`, `01_mm3`);
- remaining variants have not started.

Every completed row contains three measured executions and an arithmetic mean. The only failed
row is `without_tail-recursion/h-1-01`, which exceeded the 30 second timeout. All other completed
rows passed output comparison.

The precise resume point is:

```bash
START_PASS=vectorize-muladd START_CASE=03_sort1 \
  ABLATION_LABEL=round_09_all_mir_passes RUN_TIMEOUT=30 RUN_REPETITIONS=3 \
  scripts/ablate_mir_passes.sh
```

## Partial Interpretation

`geometric_pass_benefit` is `disabled_time / all_passes_time`; values above 1 mean the enabled
pass helped. These values are provisional until the remaining variants finish:

- strong positive evidence: `bitwise-loop-idiom` 1.1913x;
- positive evidence: `modular-multiply-idiom` 1.0706x, `tail-recursion` 1.0614x plus one TLE,
  `loop-canon` 1.0611x;
- small positive evidence: `inline-simple` 1.0298x, `repeat-div-rem-pow2` 1.0134x;
- approximately neutral: `const-prop` 0.9954x;
- apparent negative values require case-level review because short-case startup noise dominates
  the arithmetic means and pass interactions are measured against an all-pass baseline.

The partial `vectorize-muladd` value covers only the three `01_mm` cases and must not be treated
as a suite-wide result.

## Files

- `round_09_all_mir_passes.csv`: append-only detailed checkpoint.
- `round_09_all_mir_passes_checkpoint_summary.csv`: partial per-pass summary.
