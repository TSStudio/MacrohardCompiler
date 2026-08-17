#!/usr/bin/env python3

from __future__ import annotations

import argparse
import csv
import hashlib
import io
import subprocess
import tarfile
import tempfile
from collections import defaultdict
from pathlib import Path


def run(command: list[str], cwd: Path | None = None) -> None:
    subprocess.run(command, cwd=cwd, check=True)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_rows(csv_path: Path, requested: set[str]) -> list[dict[str, str]]:
    with csv_path.open(newline="", encoding="utf-8") as source:
        rows = list(csv.DictReader(source))
    known = {row["case"] for row in rows}
    missing = requested - known
    if missing:
        raise SystemExit("unknown performance case(s): " + ", ".join(sorted(missing)))
    return [row for row in rows if not requested or row["case"] in requested]


def extract_revision(root: Path, revision: str, destination: Path) -> None:
    archive = subprocess.run(
        ["git", "archive", "--format=tar", revision],
        cwd=root,
        check=True,
        stdout=subprocess.PIPE,
    ).stdout
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as tar:
        tar.extractall(destination, filter="data")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Rebuild historically fastest compiler assemblies and verify hashes."
    )
    parser.add_argument("cases", nargs="*", help="performance case names; default: all")
    parser.add_argument(
        "--manifest",
        default=".local-doc-archive/docs/performance/local/historical_fastest_official.csv",
    )
    parser.add_argument("--output", default="artifacts/historical-asm-recovery")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    manifest = root / args.manifest
    output_root = root / args.output
    rows = load_rows(manifest, set(args.cases))
    by_revision: dict[str, list[dict[str, str]]] = defaultdict(list)
    for row in rows:
        by_revision[row["selected_best_revision"]].append(row)

    failures = 0
    with tempfile.TemporaryDirectory(prefix="macrohard-history-") as temporary:
        temporary_root = Path(temporary)
        for revision, revision_rows in sorted(by_revision.items()):
            checkout = temporary_root / revision
            checkout.mkdir()
            extract_revision(root, revision, checkout)
            build = checkout / "build"
            run(["cmake", "-S", str(checkout), "-B", str(build), "-G", "Ninja"])
            run(["cmake", "--build", str(build), "-j4"])
            compiler = build / "compiler"
            revision_output = output_root / revision
            revision_output.mkdir(parents=True, exist_ok=True)

            for row in revision_rows:
                case = row["case"]
                source = root / "cases" / "performance" / f"{case}.sy"
                assembly = revision_output / f"{case}.s"
                run([str(compiler), "-S", str(source), "-O1", "-o", str(assembly)])
                actual = sha256(assembly)
                expected = row["best_assembly_sha256"]
                status = "MATCH" if actual == expected else "MISMATCH"
                print(f"{status:8} {case:24} {revision[:8]} {actual}")
                failures += actual != expected

    print(f"verified={len(rows) - failures} failed={failures} output={output_root}")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
