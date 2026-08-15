# Provisional Finals Program Suite

This suite contains 28 fixed-vector and 42 scalar SysY2022 programs. The
provisional vector surface syntax is:

```c
int4 value = {1, 2, 3, 4};
float4 scale = {0.5, 1.5, 2.5, 3.5};
value[2] = value[0] + value[1];
```

`vector_compat.h` maps `int4` and `float4` to the GCC/Clang
`vector_size(16)` extension. It is only a host-reference compatibility layer;
the `.sy` files themselves remain valid inputs to the vector-enabled
Macrohard frontend.

The three shared profiles cover small values, irregular odd values, and a
larger loop/array scale. `expected.tsv` contains a distinct expected output
for every program/profile pair, for 210 program/profile combinations in all.

The vector half includes short semantic checks and longer performance kernels:
integer multiply-add streams, floating-point triads, vector calls, register
pressure, dynamic and constant lane access, sparse-lane demand, vector
copy/update, branch phi values and row batches. The scalar half exercises the
production O1 pipeline without relying on the provisional vector syntax.

Run GCC/Clang reference validation:

```sh
python3 scripts/run_finals_program_suite.py
```

Also run the vector-enabled Macrohard compiler on macOS:

```sh
python3 scripts/run_finals_program_suite.py --macrohard
```

Run all program/profile pairs on the configured Cortex-A53. This uses three
repetitions per pair, takes the minimum, waits five seconds before the first
run, and waits one second between later runs:

```sh
python3 scripts/run_a53_finals_program_suite.py
```

If an SSH session is interrupted, keep the partial CSV and resume only the
missing or non-AC pairs:

```sh
python3 scripts/run_a53_finals_program_suite.py --resume
```

Both runners accept repeatable `--program NAME` filters for focused checks.

The command reuses `scripts/run_a53_cases.sh`, reads target connection settings
from the usual environment or untracked `.a53.env`, and writes its CSV to
`docs/performance/local/finals_programs_a53.csv`. It selects the timeout
runner's monotonic wall-clock timer because these standalone tests do not call
the SysY `starttime`/`stoptime` hooks.

Macrohard pass traces are kept in `artifacts/finals_programs/pass_traces/` by
default. Each trace lists every MIR pass invocation and whether it changed that
program; the console summary also prints the passes that changed each input.

Generate the production-pipeline activation report from these traces:

```sh
python3 scripts/report_finals_pass_coverage.py
```

The generated `artifacts/finals_programs/pass_coverage.md` distinguishes repeated
pipeline invocations from unique pass names. A pass counts as activated only
when at least one program reports `changed`; rejection paths remain covered by
the dedicated optimizer-compliance suite.

Coverage highlights:

- fixed-vector construction, ABI calls, arrays, dynamic lane access, sparse
  lane demand, branch merges, floating-point lanes, recurrence and register
  pressure;
- scalar CSE, scheduling, register allocation, matrix multiplication,
  transpose, stencil, LICM, inlining, initialization DSE, range propagation,
  tail recursion, memory-cell promotion, static tables, vector kernels,
  dynamic programming, copy/store-back elimination, private global storage,
  piecewise-affine sums, fixed-point materialization and serial/parallel
  reductions, plus storage cleanup, convolution, dot products, affine
  wavefronts, recursive state summaries, repeated modular arithmetic,
  bitwise reconstruction, aggregate propagation and row recurrences.
