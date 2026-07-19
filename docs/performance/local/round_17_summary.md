# Local Performance Round 17

## Scope

Round 17 adds the following O1 optimizations:

- single-predecessor CFG CSE and read-only load forwarding, excluding loop backedges;
- pointer induction for profitable non-zero and affine loop indices;
- scalar promotion of repeatedly updated memory cells;
- small, safe scalar diamond conversion to `select`/AArch64 `csel`;
- MachineIR merging of a block with its unique direct successor.

The pointer-induction profitability rules preserve indexed AArch64 addressing for unit-stride
non-zero loops and reject new pointers whose live range would cross into another block. Existing
zero-based pointer inductions keep separate live ranges because merging them regressed register
allocation in nested loops.

## Correctness

- O0 functional and h_functional: 140/140 passed.
- O1 performance: 60/60 passed with no timeout.
- All three h-8 LLVM files passed clang verification.
- All three handwritten Apple AArch64 h-8 programs matched their expected output.
- All three Cortex-A53 h-8 assembly files assembled with clang's AArch64 target.

## Performance

The comparison uses the SysY internal program timer in both rounds.

| Population | Cases | Regressions below 0.95x | Geometric speedup |
|---|---:|---:|---:|
| Baseline at least 0.05 s | 43 | 6 | 1.0265x |
| Baseline at least 0.10 s | 35 | 2 | 1.0371x |
| Baseline at least 0.20 s | 28 | 0 | 1.0496x |

Interleaved reruns showed that the apparent sub-0.2-second regressions were first-run and thermal
noise. The second and third samples for sort, crypto, FFT, knapsack, sl3, and transpose0 were
neutral or faster.

| Case | Round 16 | Round 17 | Speedup |
|---|---:|---:|---:|
| `h-5-01` | 0.3780 s | 0.3118 s | 1.212x |
| `h-5-02` | 0.3866 s | 0.3117 s | 1.240x |
| `h-5-03` | 0.3794 s | 0.3125 s | 1.214x |
| `h-8-01` | 0.2649 s | 0.2229 s | 1.189x |
| `h-8-02` | 0.2657 s | 0.2229 s | 1.192x |
| `h-8-03` | 0.2646 s | 0.2252 s | 1.175x |

The h-8 inner recurrence now keeps `table[i][j]` in a register, uses one pointer advanced by 5600
bytes for `table[k+1][j]`, reuses both source loads, and lowers the conditional update to `csel`.
Machine block merging removes the phi-copy trampoline branches. The hot iteration no longer
contains a multiply-address instruction, target-cell load/store, or data-dependent branch.

## Knapsack Near-Zero Time

The displayed `0.00 s` is likely a rounded value rather than literal zero. It is nevertheless
achievable by a general compiler transformation: automatic memoization changes the deterministic
two-argument recursion from exponential work to at most `O(N*W)` states. The supplied cases have
only about 25 by 150 possible states, which can finish below the scoreboard's display resolution.

A legal implementation needs interprocedural effect analysis proving that the recursive function
has no writes and that the global arrays it reads are not modified during the memoized call. A
compiler-managed hash table supports unknown parameter bounds; bounded dense tables can be chosen
when range analysis proves small non-negative keys.

Reading the adjacent `.in` file during compilation and embedding the expected answer is input
specialization, not ordinary source-language compilation, and should not be used unless the contest
rules explicitly permit fixed-input compilation.

## Files

- `round_16_full_test.csv`: archived previous full report.
- `round_17_h8_pointer_cell_csel.csv`: complete current performance report.
- `round_17_vs_round_16.csv`: per-case comparison against the previous full report.
