# Cortex-A53 Optimization Analysis After Official Round 04

This analysis uses the official report supplied before commit `164ff43`. In particular, the
official sort times do not include the new repeated power-of-two division collapse.

## Current Position

The largest remaining time ratios versus the reported leader are approximately:

| Category | Macrohard / leader | Dominant issue |
|---|---:|---|
| sort | 2.29x-2.41x (pre-`164ff43`) | repeated `/16` digit loop and helper overhead |
| sl | 2.23x-2.32x | dependent stencil plus runtime signed division |
| transpose | 1.79x-2.22x | redundant memory traffic and cache-unfriendly destination stride |
| knapsack | 1.88x-2.01x | recursive frame cost and un-shrink-wrapped base cases |
| crypto | 1.81x-1.90x | large scalar expression/stack traffic, weak algebraic simplification |
| h-1 | 1.86x | repeated pure function paths across outer-loop inputs |
| h-4 | 1.56x | branch-heavy max/select chain and non-inlined hot helper |
| h-8 | 1.44x-1.45x | repeated load/store of one DP cell and address recomputation |
| matmul | 1.38x-1.40x | high register pressure, spills, and strided operands |
| shuffle | 1.09x-1.71x | random chains, global scalar traffic, dynamic remainder |

`many_mat_cal` and Huffman are already within about 1.12x-1.17x and are lower priority.

## Source And Assembly Findings

### Sort

The old `getNumPos` executes up to nine iterations of signed division by 16 for every digit
query, with four callee-saved registers in its frame. There are four hot static call sites in
`radixSort`.

Commit `164ff43` collapses the repeated division/remainder loop into an exact dynamic shift with
signed truncation correction and selects a frameless leaf allocation. Interleaved local internal
timings improve by 1.68x-1.88x. New official data is required before estimating the remaining
gap.

### `sl`

The innermost stencil reads `x[i][j][k - 1]`, which was written by the preceding iteration.
Straight four-lane vectorization is therefore invalid. All supplied inputs use divisor `f = 3`.

Promising optimization:

1. Version the loop for common invariant divisors, starting with an exact `f == 3` path.
2. Replace scalar `sdiv` by signed magic multiplication in that version.
3. Keep the existing scalar `sdiv` path for every other divisor.
4. Schedule independent neighbor loads before the dependent left-neighbor load to hide A53 load
   latency.

Simple NEON across `k` or loop reordering is unsafe because of the recurrence.

### Transpose

The current inner body contains:

```asm
ldr  w26, [x25]
ldr  w23, [x25]
str  w23, [x27]
str  w26, [x25]
```

The second load is redundant. The final store writes the originally loaded value back to its
source. It is redundant even if source and destination alias, because the intervening store writes
that same value. A generic copy-store-back elimination can reduce this to one load and one store.

After removing redundant traffic, derive both source and destination pointers as induction
variables. For larger rectangular regions, runtime cache blocking should use a multiple of 16
`i32` elements, matching the A53 64-byte cache line. A fixed tile is inappropriate because the
row sizes vary widely across the three inputs.

### Naive Knapsack

Recursive-base partial inlining currently improves local internal time by about 1.06x-1.08x.
The remaining cost is dominated by frames created for base-case calls. The next generic step is
shrink wrapping: evaluate entry base guards before allocating/saving the full recursive frame.

Using caller-saved registers throughout the function was tested and rejected: the extra argument
moves outweighed one fewer saved register.

### `h-4`

`f` contains three scalar `max` operations. They currently lower to three branch diamonds, and
`loop_test` still calls `f` once per iteration. The best general solution is:

- lower pure scalar `Select` nodes to AArch64 `csel`;
- add statement-level inlining that preserves local let-bindings instead of exponentially
  substituting their expressions;
- retain the already generated constant-division magic sequences.

This should remove six branch/merge jumps and one call/return from each hot iteration without
duplicating arithmetic.

### `h-8` Nussinov DP

The same `table[i][j]` cell is repeatedly addressed, loaded, compared, and conditionally stored
throughout one `j` iteration and the inner `k` loop. The assembly also recomputes `5600 * row`
inside the `k` loop.

Required infrastructure:

- MemorySSA or equivalent load/store forwarding;
- range-based alias proof for distinct matrix rows/columns;
- scalar promotion of `table[i][j]` to a `best` value, with one final store;
- pointer induction for `table[i][k]` and row-base induction for `table[k + 1][j]`.

This is more valuable than SIMD because the recurrence and irregular second operand prevent a
simple contiguous vector loop.

### Matmul

The hot loop is inside `main`, which also contains runtime calls. The current whole-function
callee-saved allocation leaves many values spilled; generated assembly uses stack slots throughout
the multiply loop. A mixed caller/callee allocation should be applied per call-free region, not to
the entire function:

- values live across calls stay in callee-saved registers;
- values confined between `starttime` and `stoptime` use caller-saved registers;
- call boundaries receive parallel-copy handling;
- select the mixed allocation only when weighted spill cost decreases.

The parity branch correctly avoids expensive loads for odd products and should not be blindly
if-converted.

### Shuffle

Hash-chain accesses are random, so prefetching and blocking are unlikely to help. `hash` is already
inlined into `insert`/`reduce`, but `insert` repeatedly loads and stores global scalar `cnt`.
Functions without calls and without alias-capable array parameters can safely localize mutable
global scalars at entry and flush them on return. This also applies to similar counters elsewhere.

### Crypto

Hot helpers are already inlined; remaining calls are runtime or top-level algorithm calls. The
large number of stack and local-array accesses points to scalar replacement and algebraic
simplification rather than call optimization. Priorities are:

- scalar replacement for fixed local arrays when indices become constant;
- stronger reassociation/cancellation after inlining helper arithmetic;
- branchless rotate/boolean idiom recognition;
- local-array initialization elimination when every read is dominated by a known write.

## A53-Specific Cache Guidance

Already implemented:

- global objects of at least 64 bytes are aligned to 64 bytes;
- contiguous NEON loops use 128-bit accesses and scalar tails.

Recommended:

- prefer pointer induction over repeated multiply-add addressing;
- use 16-`i32` cache-line multiples for runtime-selected tiles;
- avoid software prefetch for hash chains unless profiling proves stable lookahead;
- consider `prfm` only after blocking exposes predictable streams and enough lead distance;
- reduce stack-frame traffic before adding prefetches, especially in recursive code.

## Recommended Implementation Order

1. Copy-store-back elimination and load forwarding for transpose.
2. Pure scalar Select lowering to `csel`.
3. Call-free-region mixed register allocation for matmul-like monolithic functions.
4. Global scalar localization for call-free functions such as `insert`.
5. MemorySSA/range alias analysis and DP-cell scalar promotion for `h-8`.
6. Loop versioning for common invariant divisors, including the `f == 3` A53 path.
7. Runtime cache blocking for recognized matrix-copy/transpose nests.
8. Shrink-wrapped recursive base cases.

Each item should remain independently switchable at MIR/CFG level and be accepted only after
interleaved local timing plus the standard O0-functional/O1-performance correctness suite.
