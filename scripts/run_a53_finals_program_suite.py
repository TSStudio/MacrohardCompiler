#!/usr/bin/env python3

import argparse
import csv
import os
import pathlib
import shutil
import subprocess
import tempfile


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


def materialize_cases(work_dir, suite_sources, expected, profiles):
    case_dir = work_dir / "cases"
    if case_dir.exists():
        shutil.rmtree(case_dir)
    case_dir.mkdir(parents=True)

    cases = []
    for source in suite_sources:
        for profile in profiles:
            case_name = f"{source.stem}__{profile}"
            materialized_source = case_dir / f"{case_name}.sy"
            shutil.copy2(source, materialized_source)
            shutil.copy2(
                SUITE / "data" / f"{profile}.in",
                materialized_source.with_suffix(".in"),
            )
            wanted = expected[(source.stem, profile)]
            materialized_source.with_suffix(".out").write_text(
                f"{wanted}\n0\n", encoding="utf-8"
            )
            cases.append(materialized_source)
    return cases


def validate_result_csv(result_csv, expected_cases):
    with result_csv.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) != expected_cases:
        raise RuntimeError(
            f"A53 runner produced {len(rows)} rows; expected {expected_cases}"
        )
    failures = [row for row in rows if row["status"] != "AC"]
    if failures:
        failed_names = ", ".join(row["case"] for row in failures)
        raise RuntimeError(f"A53 suite failures: {failed_names}")


def load_successful_rows(result_csv, expected_names):
    if not result_csv.is_file():
        return {}
    with result_csv.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    return {
        row["case"]: row
        for row in rows
        if row.get("case") in expected_names and row.get("status") == "AC"
    }


def write_result_rows(result_csv, ordered_names, rows_by_name):
    fieldnames = (
        "case",
        "status",
        "run_seconds",
        "exit_code",
        "output_match",
        "repetitions",
    )
    with result_csv.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=fieldnames)
        writer.writeheader()
        for name in ordered_names:
            if name in rows_by_name:
                writer.writerow(rows_by_name[name])


def main():
    parser = argparse.ArgumentParser(
        description="Run the provisional finals program suite on the configured A53."
    )
    parser.add_argument(
        "--build-dir",
        type=pathlib.Path,
        default=ROOT / "build-vector",
        help="vector-enabled Macrohard CMake build directory",
    )
    parser.add_argument(
        "--work-dir",
        type=pathlib.Path,
        default=ROOT / "build" / "a53f",
        help="project-local directory for materialized cases and remote artifacts",
    )
    parser.add_argument(
        "--result-csv",
        type=pathlib.Path,
        default=ROOT
        / "docs"
        / "performance"
        / "local"
        / "finals_programs_a53.csv",
        help="A53 result CSV destination",
    )
    parser.add_argument(
        "--profile",
        action="append",
        choices=PROFILES,
        dest="profiles",
        help="profile to run; repeat to select several (default: all)",
    )
    parser.add_argument(
        "--program",
        action="append",
        dest="programs",
        help="program stem to run; may be repeated (default: all)",
    )
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=30)
    parser.add_argument("--initial-cooldown", type=float, default=5.0)
    parser.add_argument("--case-cooldown", type=float, default=1.0)
    parser.add_argument(
        "--resume",
        action="store_true",
        help="reuse AC rows already present in --result-csv and run only missing cases",
    )
    args = parser.parse_args()

    if args.repetitions <= 0:
        parser.error("--repetitions must be positive")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.initial_cooldown < 0 or args.case_cooldown < 0:
        parser.error("cooldown values must be non-negative")

    build_dir = args.build_dir.resolve()
    compiler = build_dir / "compiler"
    if not compiler.is_file():
        raise RuntimeError(f"Macrohard compiler not found: {compiler}")

    profiles = tuple(args.profiles or PROFILES)
    suite_sources = sources()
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
    missing = [
        (source.stem, profile)
        for source in suite_sources
        for profile in profiles
        if (source.stem, profile) not in expected
    ]
    if missing:
        raise RuntimeError(f"missing expected outputs: {missing}")

    work_dir = args.work_dir.resolve()
    cases = materialize_cases(work_dir, suite_sources, expected, profiles)
    result_csv = args.result_csv.resolve()
    result_csv.parent.mkdir(parents=True, exist_ok=True)

    ordered_names = [case.stem for case in cases]
    successful_rows = (
        load_successful_rows(result_csv, set(ordered_names)) if args.resume else {}
    )
    pending_cases = [case for case in cases if case.stem not in successful_rows]
    if not pending_cases:
        validate_result_csv(result_csv, len(cases))
        print(f"PASS: resumed A53 suite already contains all {len(cases)} cases")
        return

    temporary_fd, temporary_name = tempfile.mkstemp(
        prefix="finals-a53-", suffix=".csv", dir=result_csv.parent
    )
    os.close(temporary_fd)
    temporary_result = pathlib.Path(temporary_name)

    environment = os.environ.copy()
    environment.update(
        {
            "COMPILER": str(compiler),
            "A53_RUN_REPETITIONS": str(args.repetitions),
            "A53_RUN_TIMEOUT": str(args.timeout),
            "A53_INITIAL_COOLDOWN_SECONDS": str(args.initial_cooldown),
            "A53_CASE_COOLDOWN_SECONDS": str(args.case_cooldown),
            "A53_TIMING_SOURCE": "wall",
            "A53_RESULT_CSV": str(temporary_result),
            "A53_WORK_ROOT": str(work_dir / "remote"),
        }
    )

    try:
        subprocess.run(
            [str(ROOT / "scripts" / "run_a53_cases.sh"), *map(str, pending_cases)],
            cwd=ROOT,
            env=environment,
            check=True,
        )
    finally:
        if temporary_result.stat().st_size:
            with temporary_result.open(newline="", encoding="utf-8") as stream:
                new_rows = {row["case"]: row for row in csv.DictReader(stream)}
            successful_rows.update(new_rows)
            write_result_rows(result_csv, ordered_names, successful_rows)
        temporary_result.unlink(missing_ok=True)
    validate_result_csv(result_csv, len(cases))
    print(
        f"PASS: {len(suite_sources)} programs x {len(profiles)} profiles "
        f"on A53 ({args.repetitions} repetitions, minimum recorded)"
    )


if __name__ == "__main__":
    main()
