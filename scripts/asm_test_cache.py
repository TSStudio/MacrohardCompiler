#!/usr/bin/env python3

from __future__ import annotations

import argparse
import hashlib
import json
import sqlite3
from pathlib import Path
from typing import Any, Mapping


SCHEMA_VERSION = 1


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def make_cache_key(parts: Mapping[str, Any]) -> str:
    encoded = json.dumps(parts, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return sha256_bytes(encoded)


class AssemblyResultCache:
    def __init__(self, database: Path) -> None:
        self.database = database
        self.database.parent.mkdir(parents=True, exist_ok=True)
        self._initialize()

    def _connect(self) -> sqlite3.Connection:
        connection = sqlite3.connect(self.database, timeout=30)
        connection.row_factory = sqlite3.Row
        connection.execute("PRAGMA busy_timeout = 30000")
        return connection

    def _initialize(self) -> None:
        with self._connect() as connection:
            connection.execute("PRAGMA journal_mode = WAL")
            connection.executescript(
                """
                CREATE TABLE IF NOT EXISTS metadata (
                    name TEXT PRIMARY KEY,
                    value TEXT NOT NULL
                );
                CREATE TABLE IF NOT EXISTS successful_runs (
                    cache_key TEXT PRIMARY KEY,
                    assembly_hash TEXT NOT NULL,
                    input_hash TEXT NOT NULL,
                    expected_hash TEXT NOT NULL,
                    runtime_hash TEXT NOT NULL,
                    runner_fingerprint TEXT NOT NULL,
                    status TEXT NOT NULL,
                    return_code INTEGER NOT NULL,
                    stdout BLOB NOT NULL,
                    run_seconds REAL NOT NULL,
                    wall_seconds REAL NOT NULL,
                    measurement TEXT NOT NULL,
                    created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
                    last_used_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
                    hit_count INTEGER NOT NULL DEFAULT 0
                );
                CREATE INDEX IF NOT EXISTS successful_runs_assembly
                    ON successful_runs(assembly_hash);
                """
            )
            connection.execute(
                "INSERT OR REPLACE INTO metadata(name, value) VALUES('schema_version', ?)",
                (str(SCHEMA_VERSION),),
            )

    def lookup(self, cache_key: str) -> dict[str, Any] | None:
        with self._connect() as connection:
            row = connection.execute(
                """
                SELECT status, return_code, stdout, run_seconds, wall_seconds, measurement
                FROM successful_runs
                WHERE cache_key = ?
                """,
                (cache_key,),
            ).fetchone()
            if row is None:
                return None
            connection.execute(
                """
                UPDATE successful_runs
                SET hit_count = hit_count + 1, last_used_at = CURRENT_TIMESTAMP
                WHERE cache_key = ?
                """,
                (cache_key,),
            )
            return dict(row)

    def store(
        self,
        *,
        cache_key: str,
        assembly_hash: str,
        input_hash: str,
        expected_hash: str,
        runtime_hash: str,
        runner_fingerprint: str,
        status: str,
        return_code: int,
        stdout: bytes,
        run_seconds: float,
        wall_seconds: float,
        measurement: str,
    ) -> None:
        if status not in {"passed", "normalized"}:
            return
        with self._connect() as connection:
            connection.execute(
                """
                INSERT INTO successful_runs(
                    cache_key, assembly_hash, input_hash, expected_hash, runtime_hash,
                    runner_fingerprint, status, return_code, stdout, run_seconds,
                    wall_seconds, measurement
                ) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(cache_key) DO UPDATE SET
                    status = excluded.status,
                    return_code = excluded.return_code,
                    stdout = excluded.stdout,
                    run_seconds = excluded.run_seconds,
                    wall_seconds = excluded.wall_seconds,
                    measurement = excluded.measurement,
                    created_at = CURRENT_TIMESTAMP,
                    last_used_at = CURRENT_TIMESTAMP,
                    hit_count = 0
                """,
                (
                    cache_key,
                    assembly_hash,
                    input_hash,
                    expected_hash,
                    runtime_hash,
                    runner_fingerprint,
                    status,
                    return_code,
                    stdout,
                    run_seconds,
                    wall_seconds,
                    measurement,
                ),
            )

    def clear(self) -> int:
        with self._connect() as connection:
            count = connection.execute("SELECT COUNT(*) FROM successful_runs").fetchone()[0]
            connection.execute("DELETE FROM successful_runs")
            return int(count)

    def stats(self) -> dict[str, Any]:
        with self._connect() as connection:
            row = connection.execute(
                """
                SELECT COUNT(*) AS entries,
                       COALESCE(SUM(hit_count), 0) AS hits,
                       COALESCE(SUM(LENGTH(stdout)), 0) AS stdout_bytes,
                       MIN(created_at) AS oldest,
                       MAX(last_used_at) AS newest
                FROM successful_runs
                """
            ).fetchone()
            return dict(row)


def main() -> int:
    parser = argparse.ArgumentParser(description="Inspect the persistent assembly-test cache")
    parser.add_argument(
        "--db",
        type=Path,
        default=Path("artifacts/test-cache/apple_asm_results.sqlite3"),
    )
    parser.add_argument("command", choices=("stats", "clear"))
    args = parser.parse_args()
    cache = AssemblyResultCache(args.db)
    if args.command == "clear":
        print(f"cleared={cache.clear()} database={args.db}")
        return 0
    stats = cache.stats()
    print(f"database={args.db}")
    for key, value in stats.items():
        print(f"{key}={value}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
