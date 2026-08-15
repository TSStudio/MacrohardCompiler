#!/usr/bin/env python3

import argparse
import csv
import pathlib
import platform
import shutil
import subprocess
import tempfile
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
SUITE = ROOT / "tests" / "finals_programs"
PROFILES = ("small", "irregular", "large")


def load_expected():
    expected = {}
    with (SUITE / "expected.tsv").open(newline="", encoding="utf-8") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            expected[(row["program"], row["profile"])] = row["stdout"]
    return expected


def sources():
    return sorted((SUITE / "vector").glob("*.sy")) + sorted(
        (SUITE / "scalar").glob("*.sy")
    )


def run_checked(command, *, input_data=None, timeout=20, stderr=None):
    return subprocess.run(
        command,
        cwd=ROOT,
        input=input_data,
        stdout=subprocess.PIPE,
        stderr=stderr if stderr is not None else subprocess.PIPE,
        timeout=timeout,
        check=True,
    )


def check_output(executable, source, expected):
    for profile in PROFILES:
        data = (SUITE / "data" / f"{profile}.in").read_bytes()
        result = run_checked(
            [str(executable)],
            input_data=data,
            timeout=300,
            stderr=subprocess.DEVNULL,
        )
        actual = result.stdout.decode("utf-8").strip()
        wanted = expected[(source.stem, profile)]
        if actual != wanted:
            raise RuntimeError(
                f"{source.stem}/{profile}: expected {wanted!r}, got {actual!r}"
            )


def test_host_compiler(compiler, suite_sources, expected, output_dir):
    compiler_dir = output_dir / pathlib.Path(compiler).name
    compiler_dir.mkdir(parents=True, exist_ok=True)
    print(f"[host] {compiler}")
    for index, source in enumerate(suite_sources, 1):
        executable = compiler_dir / source.stem
        started = time.monotonic()
        run_checked(
            [
                compiler,
                "-x",
                "c",
                "-std=gnu11",
                "-O2",
                "-include",
                str(SUITE / "vector_compat.h"),
                str(source),
                str(ROOT / "runtime" / "sylib.c"),
                "-o",
                str(executable),
            ],
            timeout=20,
        )
        elapsed = time.monotonic() - started
        check_output(executable, source, expected)
        print(
            f"  [{index:02d}/{len(suite_sources):02d}] "
            f"{source.stem}: PASS (compile {elapsed:.2f}s)"
        )


def test_macrohard(build_dir, suite_sources, expected, output_dir, trace_dir):
    compiler = build_dir / "compiler"
    if not compiler.exists():
        raise RuntimeError(f"Macrohard compiler not found: {compiler}")
    if platform.system() != "Darwin":
        print("[macrohard] skipped executable checks: Apple target requires macOS")
        return

    compiler_dir = output_dir / "macrohard"
    compiler_dir.mkdir(parents=True, exist_ok=True)
    trace_dir.mkdir(parents=True, exist_ok=True)
    print(f"[macrohard] {compiler}")
    for index, source in enumerate(suite_sources, 1):
        assembly = compiler_dir / f"{source.stem}.s"
        trace = trace_dir / f"{source.stem}.passes.txt"
        with trace.open("wb") as trace_stream:
            run_checked(
                [
                    str(compiler),
                    "-S",
                    str(source),
                    "-O1",
                    "--trace-mir-passes",
                    "--target=apple-silicon",
                    "-o",
                    str(assembly),
                ],
                timeout=20,
                stderr=trace_stream,
            )
        executable = compiler_dir / source.stem
        run_checked(
            [
                "clang",
                str(assembly),
                str(ROOT / "runtime" / "sylib.c"),
                "-o",
                str(executable),
            ],
            timeout=20,
        )
        check_output(executable, source, expected)
        changed = []
        for line in trace.read_text(encoding="utf-8").splitlines():
            if not line.endswith(": changed") or "] " not in line:
                continue
            changed.append(line.split("] ", 1)[1].rsplit(":", 1)[0])
        print(
            f"  [{index:02d}/{len(suite_sources):02d}] "
            f"{source.stem}: PASS ({len(changed)} changes: {','.join(changed)})"
        )


def main():
    parser = argparse.ArgumentParser(
        description="Compile and run the provisional finals program suite."
    )
    parser.add_argument(
        "--host-compiler",
        action="append",
        dest="host_compilers",
        help="host C compiler to test; may be repeated (default: clang and gcc if found)",
    )
    parser.add_argument(
        "--macrohard",
        action="store_true",
        help="also compile and execute with the vector-enabled Macrohard build",
    )
    parser.add_argument(
        "--build-dir",
        type=pathlib.Path,
        default=ROOT / "build-vector",
        help="vector-enabled Macrohard CMake build directory",
    )
    parser.add_argument(
        "--trace-dir",
        type=pathlib.Path,
        default=ROOT / "artifacts" / "finals_programs" / "pass_traces",
        help="persistent destination for per-program MIR pass traces",
    )
    parser.add_argument(
        "--program",
        action="append",
        dest="programs",
        help="program stem to run; may be repeated (default: all)",
    )
    args = parser.parse_args()

    host_compilers = args.host_compilers
    if not host_compilers:
        host_compilers = [
            candidate
            for candidate in ("clang", "gcc")
            if shutil.which(candidate) is not None
        ]
    if not host_compilers and not args.macrohard:
        raise RuntimeError("no host compiler found")

    suite_sources = sources()
    if len(list((SUITE / "vector").glob("*.sy"))) < 10:
        raise RuntimeError("vector suite must contain at least 10 programs")
    if len(list((SUITE / "scalar").glob("*.sy"))) < 10:
        raise RuntimeError("scalar suite must contain at least 10 programs")
    if args.programs:
        by_name = {source.stem: source for source in suite_sources}
        unknown = sorted(set(args.programs) - by_name.keys())
        if unknown:
            raise RuntimeError(f"unknown finals programs: {unknown}")
        selected = set(args.programs)
        suite_sources = [
            source for source in suite_sources if source.stem in selected
        ]
    expected = load_expected()

    with tempfile.TemporaryDirectory(prefix="macrohard-finals-suite-") as temporary:
        output_dir = pathlib.Path(temporary)
        for compiler in host_compilers:
            test_host_compiler(compiler, suite_sources, expected, output_dir)
        if args.macrohard:
            test_macrohard(
                args.build_dir.resolve(),
                suite_sources,
                expected,
                output_dir,
                args.trace_dir.resolve(),
            )

    print(
        f"PASS: {len(suite_sources)} programs x {len(PROFILES)} profiles "
        f"across {len(host_compilers)} host compiler(s)"
    )


if __name__ == "__main__":
    main()
