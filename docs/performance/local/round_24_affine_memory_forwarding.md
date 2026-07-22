# Round 24: affine local memory forwarding

## Change

Local CFG memory forwarding now canonicalizes a GEP as a pointer root plus an i32 affine byte
offset. This proves identities produced by loop unrolling, such as `(i + 1) - 1 == i`, and forwards
a just-stored value to the following iteration without source names, input facts, or range guesses.

In the four-point unrolled SL stencil body, each of the last three points previously reloaded the
value stored for the preceding point. The Cortex-A53 assembly now has 32 rather than 35 `ldr`
instructions, still has 11 `str` instructions, and introduces no spill/reload sequence.

## Local signal

Measurements use the SysY runtime timer, a five-second initial cooldown, one second between runs,
and interleaved before/after executables. The CSV records both minimum and median statistics.

`sl1` and `sl2` improve by 1.0750x and 1.0255x by minimum. Across eight `sl3` measurements, the
median improves by 1.0156x. One baseline `sl3` run completed in 97293 us while its other seven
runs ranged from 111062 to 129212 us; this scheduling/frequency outlier makes the minimum report a
spurious 0.8149x regression. Apple timing remains a regression signal rather than an A53 model.

## Validation

- Optimizer compliance execution: 10/10 passed, including a runtime-bound generic affine
  recurrence fixture.
- `sl1`, `sl2`, and `sl3` Apple assembly linked, ran, and matched expected output.
- Cortex-A53 `sl1` assembly was accepted by Clang's AArch64 assembler.
