# Round 25: post-RA copy definition retargeting

## Change

After register allocation and loop scheduling, a pure producer whose result has one use in an
adjacent copy may write the copy's physical destination directly. Both allocations must be
register-resident and have the same value class. The transformation is local and does not alter
the allocation, frame, spill count, or instruction order.

The retained implementation also requires a single definition and rejects producers whose
original physical destination aliases an input register. The latter is a destructive update that
may carry state on another phi edge even when the producer's virtual result has one explicit use.

For the h-8 inner recurrence, `add x19, x23, x10; mov x23, x19` becomes
`add x23, x23, x10`, removing one instruction from every `k` iteration.

## Ablation

A pre-RA version was tested and rejected. Although it shortened several helper functions, it
changed register coloring and added four assembly lines to each h-1 variant. The retained post-RA
form leaves all h-1 outputs byte-for-byte unchanged. Across all 60 performance assemblies, no file
grows; h-8 loses two lines, while crypto, conv2d, CRC, huffman and several other families also lose
one or more copies.

## Local signal

Five interleaved Apple runs use the SysY timer, a five-second initial cooldown and one second
between runs. h-8-01 improves by 1.0094x using either minimum or median time. Apple remains only a
negative-optimization signal; the removed loop-carried move is expected to matter more on the
in-order Cortex-A53.

## Validation

- O0 functional and h_functional: 140/140 passed with four concurrent jobs.
- O1 optimizer compliance: 10/10 passed.
- All 60 O1 performance assemblies were accepted by Clang's Cortex-A53 assembler.
- h-8-01/02/03 Apple executables matched expected output (excluding the harness-appended exit
  status line).
- A full-suite run exposed the missing destructive-update guard through h-9; after adding the
  guard, h-9-01/02/03 complete under a 10-second timeout and match expected output.
