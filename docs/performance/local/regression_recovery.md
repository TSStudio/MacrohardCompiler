# Performance regression recovery

## Recovery guarantee

The compiler history and the official-performance manifest retain enough information
to reconstruct every historically fastest assembly. The recovery path does not depend
on the current worktree and does not dispatch on benchmark identity in the compiler:

1. read the recorded representative revision and expected assembly SHA-256;
2. export that revision directly from the Git object database;
3. build its compiler in an isolated temporary directory;
4. compile the current fixed public source and verify the generated assembly hash.

Run a focused recovery check with:

```bash
scripts/rebuild_historical_assembly.py h-4-03 h-8-02 sl3
```

Omitting case names rebuilds all 60 representatives. Verified assemblies are written
under `artifacts/historical-asm-recovery/<revision>/`; this artifact directory is not
part of compiler input and is ignored by Git.

## Optimization rollback policy

New optimizations are committed in independently reviewable units and remain addressable
through `--mir-disable=<pass>`. A candidate is promoted into O1 only after correctness,
same-source assembly inspection, and paired A53 timing. If it regresses, recovery means
disabling or reverting that general transform, not selecting a historical assembly by
source path, function name, input data, or benchmark identity.

The official historical manifest and its independently rebuilt hash audit are:

- [`historical_fastest_official.csv`](historical_fastest_official.csv)
- [`historical_fastest_assembly_audit.md`](historical_fastest_assembly_audit.md)

Together with the rebuild script, these provide a deterministic route back to every
recorded pre-regression code-generation state.
