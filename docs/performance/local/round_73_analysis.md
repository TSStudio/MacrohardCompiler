# Round 73: P3/P4 and P1 regression correction

## Correctness

- optimizer compliance: 49/49;
- O0 functional: 140/140 with four concurrent test jobs;
- O1 performance: 60/60 with one test job and the configured cooldowns.

The full report is
[`round_73_p3_p4_regression_fixed_full.csv`](round_73_p3_p4_regression_fixed_full.csv).

## Paired measurements

Three-run interleaved minimum measurements are the decision source because they
compare variants under the same frequency and thermal interval:

- P1 `persistent-parallel-fusion`: `0.8723x`; removed from O1 defaults;
- P3 deep single-strided shadow on h-5: `1.0489x`;
- P4 memory-effect-aware pure-call CSE on FFT: `1.0234x`.

The one-sample full comparison reports `0.9705x` against round 70. Its FFT and
many_mat_cal samples disagree with all three paired ablations and with the
official P1 result, so they are recorded but are not used to reverse the pass
decisions. h-5 improves consistently from roughly `0.195s` to `0.183s`.

## Structural result

P3 now preserves the existing row-interchanged NEON `mls` kernel, rewrites only
the remaining deep strided reduction, and synchronizes the transpose shadow
once after each completed row. P4 preserves a pure scalar result across a
closed-world call only when transitive effects prove that no mutable scalar
global can be written.

These are incremental changes. Official run 20 still has a `2.0853x`
geometric gap over 44 positive-time cases. The next high-impact work should use
observable-output slicing and general algebraic kernel replacement rather than
further tuning the original execution trace.
