#!/usr/bin/env python3

from __future__ import annotations

import csv
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path

sys.dont_write_bytecode = True

from asm_test_cache import (
    AssemblyResultCache,
    make_cache_key,
    sha256_bytes,
    sha256_file,
)


RUNNER_VERSION = "apple-asm-runner-v2-cache-v1"
TIMER_PATTERN = re.compile(r":\s*(\d+)H-(\d+)M-(\d+)S-(\d+)us")
TRAILING_WHITESPACE = b" \t\r\n"
print_lock = threading.Lock()


def env_flag(name: str, default: bool) -> bool:
    value = os.environ.get(name)
    if value is None:
        return default
    return value.lower() not in {"0", "false", "no", "off"}


def append_exit_code(stdout: bytes, return_code: int) -> bytes:
    actual = stdout
    if actual and not actual.endswith(b"\n"):
        actual += b"\n"
    return actual + f"{return_code}\n".encode("ascii")


def shell_return_code(return_code: int) -> int:
    return 128 - return_code if return_code < 0 else return_code


def compare_output(expected: bytes, actual: bytes) -> str:
    if expected == actual:
        return "passed"
    if expected.rstrip(TRAILING_WHITESPACE) == actual.rstrip(TRAILING_WHITESPACE):
        return "normalized"
    return "failed"


def program_seconds(stderr: bytes) -> float | None:
    matches = TIMER_PATTERN.findall(stderr.decode("utf-8", errors="replace"))
    if not matches:
        return None
    hours, minutes, seconds, microseconds = (int(value) for value in matches[-1])
    return hours * 3600 + minutes * 60 + seconds + microseconds / 1_000_000


def toolchain_fingerprint() -> str:
    result = subprocess.run(
        ["clang++", "--version"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    payload = {
        "runner": RUNNER_VERSION,
        "platform": sys.platform,
        "machine": platform.machine(),
        "clang": result.stdout.decode("utf-8", errors="replace"),
    }
    return make_cache_key(payload)


@dataclass(frozen=True)
class TestCase:
    index: int
    suite: str
    source: Path
    expected: Path
    stem: str


@dataclass
class TestResult:
    case: TestCase
    status: str
    return_code: int = 0
    run_seconds: float = 0.0
    wall_seconds: float = 0.0
    measurement: str = "wall"
    cache_hit: bool = False


class PerformanceCooldown:
    def __init__(self, initial: float, between: float) -> None:
        self.initial = initial
        self.between = between
        self.executions = 0
        self.lock = threading.Lock()

    def before_execution(self) -> None:
        with self.lock:
            delay = self.initial if self.executions == 0 else self.between
            if self.executions == 0:
                print(
                    f"cooldown {delay:g}s before first performance execution",
                    flush=True,
                )
            time.sleep(delay)
            self.executions += 1


class Runner:
    def __init__(self) -> None:
        self.root = Path(__file__).resolve().parent.parent
        self.compiler = self.root / "build/compiler"
        self.runtime = self.root / "build/libsysy_runtime.a"
        self.artifact_root = self.root / "artifacts/asm/apple"
        self.timeout = float(os.environ.get("RUN_TIMEOUT", "10"))
        self.suites = os.environ.get(
            "TEST_SUITES", "functional h_functional performance"
        ).split()
        self.opt_level = int(os.environ.get("COMPILER_OPT_LEVEL", "0"))
        self.jobs = int(os.environ.get("RUN_JOBS", "1"))
        self.result_root = self.root / f"build/asm-tests/compiler-O{self.opt_level}"
        default_report = self.result_root / "report.csv"
        if self.suites == ["performance"]:
            default_report = (
                self.root
                / ".local-doc-archive/docs/performance/local/apple_asm_performance_latest.csv"
            )
        self.report = Path(os.environ.get("TEST_REPORT_CSV", str(default_report)))
        self.filter = re.compile(os.environ.get("TEST_CASE_FILTER", ".*"))
        self.cache_enabled = env_flag("TEST_CACHE_ENABLED", True)
        self.cache_refresh = env_flag("TEST_CACHE_REFRESH", False)
        self.cache_database = Path(
            os.environ.get(
                "TEST_CACHE_DB",
                str(self.root / "artifacts/test-cache/apple_asm_results.sqlite3"),
            )
        )
        self.cache = (
            AssemblyResultCache(self.cache_database) if self.cache_enabled else None
        )
        if self.cache and env_flag("TEST_CACHE_CLEAR", False):
            print(f"cache cleared entries={self.cache.clear()}")
        self.runtime_hash = sha256_file(self.runtime) if self.runtime.exists() else ""
        self.fingerprint = toolchain_fingerprint()
        self.cooldown = PerformanceCooldown(
            float(os.environ.get("PERFORMANCE_INITIAL_COOLDOWN_SECONDS", "5")),
            float(os.environ.get("PERFORMANCE_CASE_COOLDOWN_SECONDS", "1")),
        )

    def validate(self) -> None:
        if self.jobs <= 0:
            raise ValueError("RUN_JOBS must be a positive integer")
        if self.timeout <= 0:
            raise ValueError("RUN_TIMEOUT must be positive")
        if "performance" in self.suites and self.jobs != 1:
            raise ValueError("performance tests require RUN_JOBS=1")
        if not self.compiler.is_file() or not os.access(self.compiler, os.X_OK):
            raise ValueError("build/compiler is missing or not executable")
        if not self.runtime.is_file():
            raise ValueError("build/libsysy_runtime.a is missing")
        for suite in self.suites:
            if not (self.root / "cases" / suite).is_dir():
                raise ValueError(f"unknown or missing test suite: {suite}")

    def discover(self) -> list[TestCase]:
        cases: list[TestCase] = []
        for suite in self.suites:
            for expected in sorted((self.root / "cases" / suite).glob("*.out")):
                source = expected.with_suffix(".sy")
                if not source.is_file():
                    continue
                stem = str(source.relative_to(self.root / "cases").with_suffix(""))
                if not self.filter.search(stem):
                    continue
                cases.append(TestCase(len(cases) + 1, suite, source, expected, stem))
        return cases

    def cache_identity(
        self, assembly_hash: str, input_hash: str, expected_hash: str
    ) -> tuple[str, dict[str, str]]:
        parts = {
            "assembly_hash": assembly_hash,
            "input_hash": input_hash,
            "expected_hash": expected_hash,
            "runtime_hash": self.runtime_hash,
            "runner_fingerprint": self.fingerprint,
            "timeout_seconds": f"{self.timeout:.9g}",
        }
        return make_cache_key(parts), parts

    def paths(self, case: TestCase) -> dict[str, Path]:
        case_path = Path(case.stem)
        output_dir = self.result_root / case_path.parent
        asm_dir = self.artifact_root / case_path.parent
        output_dir.mkdir(parents=True, exist_ok=True)
        asm_dir.mkdir(parents=True, exist_ok=True)
        name = case_path.name
        return {
            "assembly": asm_dir / f"{name}.s",
            "executable": output_dir / f"{name}.exe",
            "stdout": output_dir / f"{name}.stdout",
            "stderr": output_dir / f"{name}.stderr",
            "actual": output_dir / f"{name}.actual",
            "diff": output_dir / f"{name}.diff",
            "metadata": output_dir / f"{name}.result.json",
        }

    def write_result_artifacts(
        self,
        paths: dict[str, Path],
        stdout: bytes,
        return_code: int,
        status: str,
        cache_hit: bool,
        run_seconds: float,
        wall_seconds: float,
        measurement: str,
    ) -> None:
        paths["stdout"].write_bytes(stdout)
        actual = append_exit_code(stdout, return_code)
        paths["actual"].write_bytes(actual)
        paths["metadata"].write_text(
            json.dumps(
                {
                    "status": status,
                    "return_code": return_code,
                    "run_seconds": run_seconds,
                    "wall_seconds": wall_seconds,
                    "measurement": measurement,
                    "cache_hit": cache_hit,
                },
                indent=2,
                sort_keys=True,
            )
            + "\n",
            encoding="utf-8",
        )

    def run_case(self, case: TestCase, total: int) -> TestResult:
        with print_lock:
            print(f"[{case.index}/{total}] {case.stem}", flush=True)
        paths = self.paths(case)
        compile_result = subprocess.run(
            [
                str(self.compiler),
                "-S",
                str(case.source),
                f"-O{self.opt_level}",
                "--target=apple-silicon",
                "-o",
                str(paths["assembly"]),
            ],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        paths["stderr"].write_bytes(compile_result.stdout)
        if compile_result.returncode != 0:
            with print_lock:
                print(f"FAIL compile  {case.stem}", flush=True)
            return TestResult(case, "failed", compile_result.returncode)

        input_path = case.source.with_suffix(".in")
        input_bytes = input_path.read_bytes() if input_path.is_file() else b""
        expected_bytes = case.expected.read_bytes()
        assembly_hash = sha256_file(paths["assembly"])
        input_hash = (
            sha256_bytes(input_bytes) if input_path.is_file() else "missing-input"
        )
        expected_hash = sha256_bytes(expected_bytes)
        cache_key, identity = self.cache_identity(
            assembly_hash, input_hash, expected_hash
        )
        cached = (
            None
            if not self.cache or self.cache_refresh
            else self.cache.lookup(cache_key)
        )
        if cached is not None:
            stdout = bytes(cached["stdout"])
            status = str(cached["status"])
            return_code = int(cached["return_code"])
            run_seconds = float(cached["run_seconds"])
            wall_seconds = float(cached["wall_seconds"])
            measurement = str(cached["measurement"])
            with paths["stderr"].open("ab") as stream:
                stream.write(f"assembly test cache hit: {cache_key}\n".encode("ascii"))
            self.write_result_artifacts(
                paths,
                stdout,
                return_code,
                status,
                True,
                run_seconds,
                wall_seconds,
                measurement,
            )
            with print_lock:
                print(f"CACHE HIT     {case.stem}", flush=True)
            return TestResult(
                case,
                status,
                return_code,
                run_seconds,
                wall_seconds,
                measurement,
                True,
            )

        link_result = subprocess.run(
            ["clang++", str(paths["assembly"]), str(self.runtime), "-o", str(paths["executable"])],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        with paths["stderr"].open("ab") as stream:
            stream.write(link_result.stdout)
        if link_result.returncode != 0:
            with print_lock:
                print(f"FAIL assemble {case.stem}", flush=True)
            return TestResult(case, "failed", link_result.returncode)

        if case.suite == "performance":
            self.cooldown.before_execution()
        start = time.perf_counter()
        try:
            execution = subprocess.run(
                [str(paths["executable"])],
                input=input_bytes,
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=self.timeout,
            )
            wall_seconds = time.perf_counter() - start
            return_code = shell_return_code(execution.returncode)
            stdout = execution.stdout
            runtime_stderr = execution.stderr
        except subprocess.TimeoutExpired as error:
            wall_seconds = time.perf_counter() - start
            stdout = error.stdout or b""
            runtime_stderr = error.stderr or b""
            with paths["stderr"].open("ab") as stream:
                stream.write(runtime_stderr)
            paths["stdout"].write_bytes(stdout)
            with print_lock:
                print(f"TIMEOUT       {case.stem}", flush=True)
            return TestResult(case, "timeout", 142, wall_seconds, wall_seconds, "wall")

        with paths["stderr"].open("ab") as stream:
            stream.write(runtime_stderr)
        actual = append_exit_code(stdout, return_code)
        status = compare_output(expected_bytes, actual)
        measured = program_seconds(runtime_stderr)
        measurement = "program_timer" if measured is not None else "wall"
        run_seconds = measured if measured is not None else wall_seconds
        self.write_result_artifacts(
            paths,
            stdout,
            return_code,
            status,
            False,
            run_seconds,
            wall_seconds,
            measurement,
        )
        if status == "failed":
            paths["diff"].write_text(
                "expected and actual output differ; inspect the adjacent files\n",
                encoding="utf-8",
            )
            with print_lock:
                print(f"FAIL compare  {case.stem}", flush=True)
        elif self.cache:
            self.cache.store(
                cache_key=cache_key,
                assembly_hash=identity["assembly_hash"],
                input_hash=identity["input_hash"],
                expected_hash=identity["expected_hash"],
                runtime_hash=identity["runtime_hash"],
                runner_fingerprint=identity["runner_fingerprint"],
                status=status,
                return_code=return_code,
                stdout=stdout,
                run_seconds=run_seconds,
                wall_seconds=wall_seconds,
                measurement=measurement,
            )
        return TestResult(
            case,
            status,
            return_code,
            run_seconds,
            wall_seconds,
            measurement,
            False,
        )

    def write_report(self, results: list[TestResult]) -> None:
        self.report.parent.mkdir(parents=True, exist_ok=True)
        with self.report.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.writer(stream)
            writer.writerow(
                [
                    "case",
                    "status",
                    "run_seconds",
                    "wall_seconds",
                    "measurement",
                    "output_match",
                    "cache_hit",
                ]
            )
            for result in results:
                writer.writerow(
                    [
                        result.case.stem,
                        result.status,
                        f"{result.run_seconds:.6f}",
                        f"{result.wall_seconds:.6f}",
                        result.measurement,
                        str(result.status in {"passed", "normalized"}).lower(),
                        str(result.cache_hit).lower(),
                    ]
                )

    def run(self) -> int:
        self.validate()
        cases = self.discover()
        if not cases:
            raise ValueError("no test cases selected")
        if self.result_root.exists():
            shutil.rmtree(self.result_root)
        self.result_root.mkdir(parents=True)
        print(
            f"validation: handwritten Apple AArch64 assembly, compiler O{self.opt_level}"
        )
        print(f"parallel_jobs={self.jobs}")
        print(
            f"cache={'enabled' if self.cache else 'disabled'}"
            + (f" database={self.cache_database}" if self.cache else "")
        )

        results: list[TestResult] = []
        if self.jobs == 1:
            results = [self.run_case(case, len(cases)) for case in cases]
        else:
            with ThreadPoolExecutor(max_workers=self.jobs) as executor:
                futures = {
                    executor.submit(self.run_case, case, len(cases)): case for case in cases
                }
                for future in as_completed(futures):
                    results.append(future.result())
            results.sort(key=lambda result: result.case.index)

        self.write_report(results)
        passed = sum(result.status in {"passed", "normalized"} for result in results)
        normalized = sum(result.status == "normalized" for result in results)
        failed = sum(result.status == "failed" for result in results)
        timed_out = sum(result.status == "timeout" for result in results)
        cache_hits = sum(result.cache_hit for result in results)
        print()
        print(
            f"total={len(results)} passed={passed} failed={failed} "
            f"timeout={timed_out} normalized={normalized}"
        )
        print(f"cache_hits={cache_hits} cache_misses={len(results) - cache_hits}")
        print(f"compiler_opt_level=O{self.opt_level}")
        print(f"results={self.result_root}")
        print(f"report={self.report}")
        return 0 if failed == 0 and timed_out == 0 else 1


def main() -> int:
    try:
        return Runner().run()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
