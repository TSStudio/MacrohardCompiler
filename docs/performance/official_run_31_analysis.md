# Official run 31 analysis

## Boundary

- Assembly boundary: `75a2eb1` (later commits before this report were documentation only).
- Raw result: `official_run_31_75a2eb1_2026-08-02.csv`.
- All 60 cases passed.

## Change from run 30

On the 28 positive-time cases shared with run 30, inverse-time geometric mean
improved by **1.0866x (+8.66%)**. The largest useful changes were the affine
state recurrence family, interval DP, and matrix kernels. The clear regression
was the three `sl` cases, especially the smallest input.

The regression was reproduced on the real A53 by constraining execution to CPUs
2-3. Four participants at a pure spin barrier produced `4.6587 / 2.2427 /
1.6884 s`, close to the official `4.51 / 2.53 / 1.78 s`. Unrestricted execution
was much faster, proving this was scheduler starvation at a high-frequency
barrier rather than extra stencil arithmetic.

## Follow-up

The accepted fix does not globally replace the barrier. Lexicographic affine
wavefronts request a cooperative barrier which spins briefly and then calls
`sched_yield`; interval-DP wavefronts retain the lower-overhead pure spin
barrier. Under the same CPU2-3 setup, the final split-barrier build measured
`3.7543 / 1.1467 / 0.5230 s` for the three `sl` cases, a family geometric
speedup of about **1.99x** over the reproduced baseline.

The remaining `h-4` gap is algorithmic. Its hot path is already four-way and
NEON-vectorized, so changing only thread ownership cannot explain a near-zero
leader time; an arithmetic-progression recurrence summary is required.
