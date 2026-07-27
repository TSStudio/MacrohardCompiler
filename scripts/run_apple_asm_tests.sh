#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
PYTHONDONTWRITEBYTECODE=1 exec python3 "$root_dir/scripts/run_apple_asm_tests.py"
