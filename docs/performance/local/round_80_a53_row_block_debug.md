# Round 80: A53 row-block SIGSEGV investigation

## Environment

- Target: Cortex-A53, AArch64 OpenWrt (Linux 5.10.201, musl)
- Toolchain: OpenWrt GCC 11.2.0 and GDB
- Compiler revisions:
  - failing assembly: `46f5b75`
  - fixed assembly: `d6a6de0`
- The compiler generated `.s` locally. The target only assembled, linked, ran, and debugged it.

## Failure

The `46f5b75` `many_mat_cal-1` executable reproducibly exited with signal 11
(`exit code 139`). GDB reported:

```text
Thread 4 received signal SIGSEGV.
__macrohard_parallel_worker_4 at many_mat_cal-1.46f5b75.s:685
685  ldp w10, w11, [x16], #8

x16 = 0xffffff7d94614100
#0 __macrohard_parallel_worker_4
#1 __macrohard_partition_worker_0
```

`VectorPartitionedRowBlockI32` expands into a handwritten kernel that clobbers
caller-saved GPRs, but the old register allocator did not model that clobber.
A value live across the pseudo instruction remained in `w3`; the kernel reused
`w3`, and the caller later copied the damaged value with `mov w2, w3`. It then
entered the row worker with an invalid row/address operand.

## Fix validation

The fixed register allocator treats `VectorPartitionedRowBlockI32` like the
other call-clobbering vector pseudos. The emitter also stages its column operand
before assigning fixed `w8/w13` registers. Generated assembly now preserves the
live value in `w24` and restores it with `mov w2, w24`.

| case | exit | output | measured time |
| --- | ---: | --- | ---: |
| many_mat_cal-1 | 0 | 1387269136 | 1.344938 s |
| many_mat_cal-2 | 0 | 1352004184 | 1.304632 s |
| many_mat_cal-3 | 0 | 1895132896 | 1.381416 s |

For `many_mat_cal-1`, the default non-row-block path took 4.423299 s on the same
machine. The fixed row-block path was approximately 3.29x faster.

After restoring the pass to O1, the complete local validation consisted of:

- O0 functional and h_functional: 140/140 passed.
- O1 functional and h_functional: 140/140 passed.
- O1 optimizer compliance: 54/54 passed.
- O1 performance: 60/60 passed.

The added O1 functional run exposed an independent backend bug: floating-point
SSA selects were emitted as integer `csel` instructions with `s` registers.
The emitter now uses `fcsel` for FPR results and independently chooses `cmp` or
`fcmp` from the comparison predicate. The four previously failing floating-point
cases and a fifth control case pass, and Cortex-A53 Linux assembly accepts the
result.
