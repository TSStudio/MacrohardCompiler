#!/usr/bin/env bash

set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 ]]; then
  echo "usage: $0 INPUT.sy [OUTPUT.s]" >&2
  exit 2
fi

root_dir=$(cd "$(dirname "$0")/.." && pwd)
source=$1
name=$(basename "${source%.sy}")
output=${2:-"$root_dir/build/clang-reference/$name.s"}

mkdir -p "$(dirname "$output")"
clang -x c -S -O2 -target aarch64-linux-gnu -mcpu=cortex-a53 \
  -fwrapv -fno-strict-aliasing -fno-addrsig -Wno-incompatible-pointer-types \
  -include "$root_dir/tools/sysy_clang_compat.h" "$source" -o "$output"

echo "$output"
