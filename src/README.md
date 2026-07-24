# Source layout

- `common/`: source locations, diagnostics, types, and XML helpers.
- `frontend/`: tokens, lexer, AST, parser, and semantic analysis.
- `mir/`: Structured MacroIR, serialization, and MIR passes.
- `cfg/`: SSA CFG lowering, verification, serialization, and optimizations.
- `llvm/`: LLVM IR text emission used for validation.
- `machine/`: instruction selection, MachineIR optimization, register allocation.
- `backend/aarch64/`: Linux Cortex-A53 and Apple AArch64 assembly emission.
- `main.cpp`: command-line driver and compiler pipeline orchestration.

Every implementation file remains an independent C++ compilation unit listed explicitly in
the top-level `CMakeLists.txt`.
