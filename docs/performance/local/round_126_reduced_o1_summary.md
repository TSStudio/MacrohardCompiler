# Round 126 Reduced O1 Preset

## Temporary profile

The O1 preset temporarily leaves these general MIR passes as explicit opt-ins:

- `const-fold`
- `const-prop`
- `algebraic-simplify`
- `cf-simplify`
- `dce`
- `inline-simple`
- `pure-call-cse`
- `pure-call-licm`
- `licm-lite`
- `loop-unroll`
- `partial-unroll`

The pass implementations and their positions in the full schedule remain intact.
`--mir-opt` can still enable them. Before the final competition submission, comment
out the corresponding temporary `result.erase(...)` lines in
`src/mir/mir_pass_registry.cpp`.

The four erasures below that temporary block are different: their A53 ablations
showed net regressions, so they should normally remain disabled.

## Performance

`round_124_hide_generic_plus_const_fold.csv` is a quick direct paired run of the
full-strength and reduced profiles over all 60 performance cases. It used one
repetition without cooldown, so it is primarily a profile-selection measurement:

- output correctness: `60/60`
- geometric disabled/enabled time ratio: `1.454787`
- reduced-profile speed relative to full strength: `68.74%`
- measured performance loss: `31.26%`

`round_126_reduced_o1_full.csv` is the standard cooled full run. Compared with the
previous full-strength `latest_full_test.csv`,
`round_126_reduced_o1_vs_latest_full.csv` reports:

- compared cases: `59`
- geometric speed ratio: `0.7559x`
- measured performance loss: `24.41%`

The difference between the two estimates is expected for one-shot local timing,
especially for sub-millisecond cases. Together they place the temporary reduction
near the requested 30% target.

## Correctness

- build: passed
- static optimizer compliance audit: passed
- O1 optimizer compliance execution: `83/83`
- O1 functional and h_functional: `140/140`
- O0 functional and h_functional: `140/140`
- O1 performance: `60/60`

The compliance metadata checks explicitly opt the temporary passes back in. This
keeps default-preset correctness testing separate from full optimizer capability
testing.
