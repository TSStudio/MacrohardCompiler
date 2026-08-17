#!/usr/bin/env python3

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tarfile

from a53_compare_results import (
    format_seconds,
    generate_report,
    load_checkpoint,
    normalized_output,
    output_matches,
    parse_time_signal,
    parse_timer,
    parse_wall_time,
    write_checkpoint,
)

def load_a53_env():
    env_path = Path(__file__).resolve().parent.parent / ".a53.env"
    if not env_path.is_file():
        return
    for raw_line in env_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("export "):
            line = line[len("export "):].strip()
        key, sep, value = line.partition("=")
        if not sep or not key:
            continue
        if value and (
            (value[0] == value[-1] == "\"") or (value[0] == value[-1] == "'")
        ):
            value = value[1:-1]
        os.environ.setdefault(key, value)


def run(command, *, cwd=None, check=True, capture_output=False):
    return subprocess.run(
        [str(part) for part in command],
        cwd=cwd,
        check=check,
        text=True,
        capture_output=capture_output,
    )


def remote_command(control, target, command, *, check=True, capture_output=False):
    return run(
        ["ssh", "-o", f"ControlPath={control}", target, command],
        check=check,
        capture_output=capture_output,
    )


def detect_remote_time_binary(control, target):
    for candidate in ("/usr/bin/time", "/bin/time"):
        result = remote_command(
            control,
            target,
            f"command -v {shlex.quote(candidate)} || true",
            check=False,
            capture_output=True,
        )
        path = result.stdout.strip()
        if path:
            return path
    return ""


def parse_args():
    load_a53_env()
    root = Path(__file__).resolve().parent.parent
    runtime_source = root / "runtime/sylib.cpp"
    if not runtime_source.is_file():
        runtime_source = root / "runtime/sylib.c"
    if not runtime_source.is_file():
        raise RuntimeError("missing runtime/sylib.cpp and runtime/sylib.c")
    runtime_header = root / "runtime/sylib.h"
    if not runtime_header.is_file():
        raise RuntimeError(f"missing runtime header: {runtime_header}")
    parser = argparse.ArgumentParser(
        description="Compare a selectable Clang optimization level and Macrohard -O1 on Cortex-A53."
    )
    parser.add_argument("cases", nargs="*", help="case basename(s); default: the whole suite")
    parser.add_argument("--suite", default="performance", help="directory below cases/")
    parser.add_argument("--compiler", type=Path, default=root / "build/compiler")
    parser.add_argument("--clang", default="clang")
    parser.add_argument(
        "--clang-opt-level",
        type=int,
        choices=(0, 1, 2, 3),
        default=3,
        help="Clang optimization level used for the reference assembly (default: 3)",
    )
    parser.add_argument(
        "--mir-opt",
        default="",
        help="Additional comma-separated MacroIR passes for the Macrohard experiment",
    )
    parser.add_argument(
        "--mir-disable",
        default="",
        help="Comma-separated MacroIR passes to disable for the Macrohard experiment",
    )
    parser.add_argument("--host", default=os.environ.get("A53_HOST", ""))
    parser.add_argument("--user", default=os.environ.get("A53_USER", "root"))
    parser.add_argument(
        "--remote-root",
        default=os.environ.get("A53_COMPARE_REMOTE_ROOT", "/tmp/macrohard-a53-clang"),
    )
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--repetitions", type=int, default=1)
    parser.add_argument("--cooldown", type=int, default=1)
    parser.add_argument("--initial-cooldown", type=int, default=5)
    parser.add_argument(
        "--work-root",
        type=Path,
        default=root / "build/a53-clang-compare",
    )
    parser.add_argument(
        "--csv",
        type=Path,
        default=root
        / ".local-doc-archive/docs/performance/local/a53_clang_o3_ffast_math_vs_macrohard.csv",
    )
    parser.add_argument(
        "--report",
        type=Path,
        default=root
        / ".local-doc-archive/docs/performance/local/a53_clang_o3_ffast_math_vs_macrohard.md",
    )
    parser.add_argument(
        "--runtime-source",
        default=str(runtime_source),
        help="Runtime source to upload and link on remote",
    )
    parser.add_argument("--resume", action="store_true")
    parser.add_argument(
        "--report-only",
        action="store_true",
        help="regenerate the Markdown report from the existing CSV",
    )
    args = parser.parse_args()
    args.root = root
    if not args.host:
        parser.error("--host or A53_HOST is required")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.repetitions <= 0:
        parser.error("--repetitions must be positive")
    if args.cooldown < 1.0:
        parser.error("--cooldown must be at least 1 second for A53 measurements")
    if args.initial_cooldown < 0:
        parser.error("--initial-cooldown cannot be negative")
    args.runtime_source = Path(args.runtime_source)
    if not args.runtime_source.is_file():
        raise RuntimeError(f"runtime source not found: {args.runtime_source}")
    args.runtime_header = runtime_header
    return args


def discover_cases(args):
    case_root = args.root / "cases" / args.suite
    if args.cases:
        sources = []
        for requested in args.cases:
            candidate = Path(requested)
            if not candidate.is_file():
                candidate = case_root / f"{requested.removesuffix('.sy')}.sy"
            sources.append(candidate.resolve())
    else:
        sources = sorted(case_root.glob("*.sy"))

    missing = [source for source in sources if not source.is_file()]
    if missing:
        raise RuntimeError(f"missing source: {missing[0]}")
    without_expected = [source for source in sources if not source.with_suffix(".out").is_file()]
    if without_expected:
        raise RuntimeError(f"missing expected output: {without_expected[0]}")
    return sources


def compile_assemblies(args, sources):
    compat = args.root / "tools/sysy_clang_compat.h"
    stage = args.work_root / "stage"
    stage.mkdir(parents=True, exist_ok=True)
    manifest = []
    compile_failures = {}

    for index, source in enumerate(sources, start=1):
        name = source.stem
        case_stage = stage / name
        case_stage.mkdir(parents=True, exist_ok=True)
        clang_assembly = case_stage / "clang.s"
        macrohard_assembly = case_stage / "macrohard.s"
        print(f"[compile {index:02d}/{len(sources):02d}] {name}", flush=True)

        clang_command = [
            args.clang,
            "--target=aarch64-linux-gnu",
            "-mcpu=cortex-a53",
            "-x",
            "c",
            "-std=gnu11",
            f"-O{args.clang_opt_level}",
            "-ffast-math",
            "-fno-stack-protector",
            "-fno-addrsig",
            "-Wno-gnu-folding-constant",
            "-include",
            compat,
            "-S",
            source,
            "-o",
            clang_assembly,
        ]
        macrohard_command = [
            args.compiler,
            "-S",
            source,
            "-O1",
            "--target=cortex-a53",
            "-o",
            macrohard_assembly,
        ]
        if args.mir_opt:
            macrohard_command.insert(-2, f"--mir-opt={args.mir_opt}")
        if args.mir_disable:
            macrohard_command.insert(-2, f"--mir-disable={args.mir_disable}")
        for implementation, command in (
            ("clang", clang_command),
            ("macrohard", macrohard_command),
        ):
            result = run(command, check=False, capture_output=True)
            if result.returncode != 0:
                compile_failures[(name, implementation)] = result.stderr.strip()

        input_file = source.with_suffix(".in")
        if input_file.is_file():
            (case_stage / "input").write_bytes(input_file.read_bytes())
        else:
            (case_stage / "input").write_bytes(b"")
        (case_stage / "expected").write_bytes(source.with_suffix(".out").read_bytes())
        manifest.append(name)

    (stage / "manifest").write_text("\n".join(manifest) + "\n", encoding="utf-8")
    return stage, compile_failures


def make_stage_archive(args, stage):
    archive = args.work_root / "stage.tar.gz"
    with tarfile.open(archive, "w:gz", compresslevel=3) as output:
        for path in sorted(stage.rglob("*")):
            if path.name == "expected":
                continue
            output.add(path, arcname=path.relative_to(stage))
    return archive


def open_ssh_master(args, control):
    password_helper = args.root / "scripts/expect_password.exp"
    if not os.environ.get("A53_PASSWORD"):
        raise RuntimeError("A53_PASSWORD must be set in the environment")
    control.parent.mkdir(parents=True, exist_ok=True)
    control.unlink(missing_ok=True)
    run(
        [
            password_helper,
            "ssh",
            "-M",
            "-o",
            f"ControlPath={control}",
            "-o",
            "ControlPersist=900",
            "-o",
            "StrictHostKeyChecking=accept-new",
            "-fN",
            f"{args.user}@{args.host}",
        ]
    )


def close_ssh_master(control, target):
    run(
        ["ssh", "-o", f"ControlPath={control}", "-O", "exit", target],
        check=False,
        capture_output=True,
    )
    control.unlink(missing_ok=True)


def upload_and_link(args, control, target, stage, archive, compile_failures):
    remote_root = shlex.quote(args.remote_root)
    runtime_source = args.runtime_source
    runtime_h = args.runtime_header
    runtime_filename = runtime_source.name
    runtime_compile = (
        "g++ -O2 -std=c++17 -c sylib.cpp -o sylib.o"
        if runtime_filename.endswith(".cpp")
        else "gcc -O2 -x c -c sylib.c -o sylib.o"
    )
    remote_command(
        control,
        target,
        f"mkdir -p {remote_root} && find {remote_root} -mindepth 1 -maxdepth 1 "
        f"-exec rm -rf {{}} +",
    )
    run(
        [
            "scp",
            "-q",
            "-o",
            f"ControlPath={control}",
            archive,
            runtime_source,
            runtime_h,
            f"{target}:{args.remote_root}/",
        ]
    )
    remote_command(
        control,
        target,
        f"cd {remote_root} && tar -xzf stage.tar.gz && "
        f"{runtime_compile}",
    )

    for index, name in enumerate((stage / "manifest").read_text().splitlines(), start=1):
        print(f"[link    {index:02d}] {name}", flush=True)
        for implementation in ("clang", "macrohard"):
            if (name, implementation) in compile_failures:
                continue
            command = (
                f"cd {remote_root}/{shlex.quote(name)} && "
                f"g++ -O2 {implementation}.s ../sylib.o -lm "
                f"-o {implementation}.exe"
            )
            result = remote_command(
                control, target, command, check=False, capture_output=True
            )
            if result.returncode != 0:
                compile_failures[(name, implementation)] = result.stderr.strip()


def read_remote_run(args, control, target, name, implementation, cooldown):
    remote_case = f"{args.remote_root}/{name}"
    quoted_case = shlex.quote(remote_case)
    time_prefix = (
        f"{shlex.quote(args.time_binary)} -f '%e' -o {implementation}.wall "
        if args.time_binary
        else ""
    )
    command = (
        f"sleep {cooldown:d}; cd {quoted_case}; "
        f"{time_prefix}"
        f"timeout {args.timeout:d} ./{implementation}.exe "
        f"< input > {implementation}.stdout 2> {implementation}.stderr; "
        f"printf '%s\\n' $? > {implementation}.exit; exit 0"
    )
    remote_command(control, target, command)

    local_case = args.work_root / "results" / name
    local_case.mkdir(parents=True, exist_ok=True)
    files = [
        f"{implementation}.stdout",
        f"{implementation}.stderr",
        f"{implementation}.exit",
    ]
    if args.time_binary:
        files.append(f"{implementation}.wall")
    for filename in files:
        run(
            [
                "scp",
                "-q",
                "-o",
                f"ControlPath={control}",
                f"{target}:{remote_case}/{filename}",
                local_case / filename,
            ]
        )

    stdout = (local_case / f"{implementation}.stdout").read_text(
        encoding="utf-8", errors="replace"
    )
    stderr = (local_case / f"{implementation}.stderr").read_text(
        encoding="utf-8", errors="replace"
    )
    wall_path = local_case / f"{implementation}.wall"
    wall_text = wall_path.read_text().strip() if wall_path.is_file() else ""
    exit_code = int((local_case / f"{implementation}.exit").read_text().strip())
    wall_seconds = parse_wall_time(wall_text) if wall_text else 0.0
    timer_seconds = parse_timer(stderr)
    measured_seconds = timer_seconds if timer_seconds is not None else wall_seconds
    return {
        "stdout": stdout,
        "stderr": stderr,
        "exit_code": exit_code,
        "signal": parse_time_signal(wall_text),
        "wall_seconds": wall_seconds,
        "seconds": measured_seconds,
    }


def classify_run(expected, result):
    if result["exit_code"] == 124:
        return "TIMEOUT"
    if result.get("signal") is not None:
        return f"SIGNAL_{result['signal']}"
    if result["exit_code"] >= 128:
        return f"SIGNAL_{result['exit_code'] - 128}"
    actual = normalized_output(result["stdout"], result["exit_code"])
    return "AC" if output_matches(expected, actual) else "WRONG_OUTPUT"


def benchmark(args, sources, stage, control, target, compile_failures):
    previous = load_checkpoint(args.csv) if args.resume else {}
    rows = []
    first_execution = True

    for index, source in enumerate(sources, start=1):
        name = source.stem
        if name in previous:
            rows.append(previous[name])
            print(f"[run {index:02d}/{len(sources):02d}] {name:<28} CACHED", flush=True)
            continue

        expected = (stage / name / "expected").read_text(
            encoding="utf-8", errors="replace"
        )
        results = {}
        statuses = {}
        for implementation in ("clang", "macrohard"):
            failure = compile_failures.get((name, implementation))
            if failure is not None:
                results[implementation] = {
                    "seconds": 0.0,
                    "wall_seconds": 0.0,
                    "exit_code": -1,
                    "signal": None,
                }
                statuses[implementation] = "COMPILE_FAIL"
                continue

            samples = []
            for _ in range(args.repetitions):
                cooldown = args.initial_cooldown if first_execution else args.cooldown
                first_execution = False
                sample = read_remote_run(
                    args, control, target, name, implementation, cooldown
                )
                samples.append(sample)
                status = classify_run(expected, sample)
                if status != "AC":
                    break
            best = min(samples, key=lambda sample: sample["seconds"])
            results[implementation] = best
            statuses[implementation] = classify_run(expected, best)

        clang_seconds = results["clang"]["seconds"]
        macrohard_seconds = results["macrohard"]["seconds"]
        comparable = (
            statuses["clang"] == "AC"
            and statuses["macrohard"] == "AC"
            and clang_seconds > 0
            and macrohard_seconds > 0
        )
        time_ratio = macrohard_seconds / clang_seconds if comparable else 0.0
        speed_ratio = clang_seconds / macrohard_seconds if comparable else 0.0
        row = {
            "case": name,
            "clang_status": statuses["clang"],
            "clang_seconds": format_seconds(clang_seconds),
            "clang_wall_seconds": format_seconds(results["clang"]["wall_seconds"]),
            "clang_exit_code": results["clang"]["exit_code"],
            "macrohard_status": statuses["macrohard"],
            "macrohard_seconds": format_seconds(macrohard_seconds),
            "macrohard_wall_seconds": format_seconds(results["macrohard"]["wall_seconds"]),
            "macrohard_exit_code": results["macrohard"]["exit_code"],
            "macrohard_over_clang_time": f"{time_ratio:.6f}",
            "macrohard_speed_vs_clang": f"{speed_ratio:.6f}",
            "clang_asm_bytes": (stage / name / "clang.s").stat().st_size
            if (stage / name / "clang.s").is_file()
            else 0,
            "macrohard_asm_bytes": (stage / name / "macrohard.s").stat().st_size
            if (stage / name / "macrohard.s").is_file()
            else 0,
            "repetitions": args.repetitions,
        }
        rows.append(row)
        write_checkpoint(args.csv, rows)
        print(
            f"[run {index:02d}/{len(sources):02d}] {name:<28} "
            f"clang={clang_seconds:9.6f}s {statuses['clang']:<12} "
            f"ours={macrohard_seconds:9.6f}s {statuses['macrohard']:<12} "
            f"slowdown={time_ratio:7.3f}x",
            flush=True,
        )
    return rows


def main():
    args = parse_args()
    if args.report_only:
        rows = list(load_checkpoint(args.csv).values())
        if not rows:
            raise RuntimeError(f"no checkpoint rows in {args.csv}")
        geomean_slowdown, _ = generate_report(args, rows)
        print(f"report={args.report}")
        print(f"geometric_macrohard_over_clang={geomean_slowdown:.6f}x")
        return 0
    sources = discover_cases(args)
    args.work_root.mkdir(parents=True, exist_ok=True)
    if not args.compiler.is_file():
        raise RuntimeError(f"compiler is missing: {args.compiler}")

    stage, compile_failures = compile_assemblies(args, sources)
    archive = make_stage_archive(args, stage)
    control = args.work_root / "ssh-control"
    target = f"{args.user}@{args.host}"
    rows = []
    open_ssh_master(args, control)
    args.time_binary = detect_remote_time_binary(control, target)
    try:
        remote_root = shlex.quote(args.remote_root)
        ready = False
        if args.resume:
            probe = remote_command(
                control,
                target,
                f"cd {remote_root} 2>/dev/null && test -f manifest && "
                "while IFS= read -r name; do "
                "test -x \"$name/clang.exe\" && test -x \"$name/macrohard.exe\" || exit 1; "
                "done < manifest",
                check=False,
            )
            ready = probe.returncode == 0
        if ready:
            print(f"[resume] reusing linked programs in {args.remote_root}", flush=True)
        else:
            upload_and_link(args, control, target, stage, archive, compile_failures)
        rows = benchmark(args, sources, stage, control, target, compile_failures)
    finally:
        close_ssh_master(control, target)

    geomean_slowdown, failures = generate_report(args, rows)
    print(f"csv={args.csv}")
    print(f"report={args.report}")
    print(f"geometric_macrohard_over_clang={geomean_slowdown:.6f}x")
    return 1 if failures else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("interrupted; completed rows remain in the CSV checkpoint", file=sys.stderr)
        sys.exit(130)
    except Exception as error:
        print(f"error: {error}", file=sys.stderr)
        sys.exit(2)
