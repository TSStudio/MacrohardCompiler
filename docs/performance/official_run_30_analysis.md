# Official run 30 analysis (`1619f4a`)

## Archive boundary

This run is the official baseline immediately before commit `3641909`, which
introduced generic affine array storage contraction. All 60 cases passed.

The primary metric keeps the 28 cases whose Macrohard time in official run 29
was greater than 0.1 seconds. Relative to run 29, run 30 has geometric speedup
`0.995754x` (`-0.42%`). This is effectively flat overall, with large opposing
per-case movements that should not be attributed to a single optimization
without assembly-hash and same-host paired evidence.

Notable improvements include `h-8-02` (`1.403x`), `h-4-02` (`1.353x`),
`h-5-01` (`1.333x`), and `matmul3` (`1.182x`). Notable regressions include
`h-4-01` (`0.683x`), `h-5-02` (`0.751x`), and the three SL cases
(`0.852x`, `0.864x`, `0.907x`). The inconsistent movement within families is
strong evidence that official host state and workload variance remain material.

## Next attribution point

Commit `3641909` is intentionally isolated. It preserves the pre-split assembly
hash after source-file refactoring and changes the SL storage model only when a
closed affine-dependence proof succeeds. The next official run should therefore
be compared directly with this run for SL, while non-SL movements require a
generated-assembly hash check before being called a compiler regression.
