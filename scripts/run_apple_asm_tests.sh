#!/usr/bin/env bash

set -euo pipefail

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler=${COMPILER:-"$root_dir/build/compiler"}
runtime=${RUNTIME:-"$root_dir/build/libsysy_runtime.a"}
opt_level=${COMPILER_OPT_LEVEL:-0}
target=${APPLE_TARGET:-apple-silicon}
custom_case_dir=${CUSTOM_CASE_DIR:-"$root_dir/build/custom-apple-cases"}
timeout_seconds=${RUN_TIMEOUT:-10}

run_custom_case() {
  local source=$1
  local source_abs expected input assembly executable
  local stdout_file stderr_file actual_file case_name
  local rc return_code output_match status elapsed

  source_abs=$(cd "$(dirname "$source")" && pwd)/"$(basename "$source")"
  if [[ ${source_abs##*.} != "sy" ]]; then
    echo "error: not a .sy file: $source" >&2
    return 1
  fi
  if [[ ! -f "$source_abs" ]]; then
    echo "error: missing custom case source: $source" >&2
    return 1
  fi

  case_name=$(basename "${source_abs%.sy}")
  if [[ -z "$case_name" ]]; then
    echo "error: unable to derive case name from $source" >&2
    return 1
  fi

  mkdir -p "$custom_case_dir"
  assembly="$custom_case_dir/$case_name.s"
  executable="$custom_case_dir/$case_name.exe"
  expected="${source_abs%.sy}.out"
  input="${source_abs%.sy}.in"
  stdout_file="$custom_case_dir/$case_name.stdout"
  stderr_file="$custom_case_dir/$case_name.stderr"
  actual_file="$custom_case_dir/$case_name.actual"

  if [[ ! -x "$compiler" ]]; then
    echo "error: compiler is missing: $compiler" >&2
    return 1
  fi
  if [[ ! -f "$runtime" ]]; then
    echo "error: runtime is missing: $runtime" >&2
    return 1
  fi

  "$compiler" -S "$source_abs" -O"$opt_level" --target="$target" -o "$assembly"
  clang++ "$assembly" "$runtime" -o "$executable"

  output_match=false
  status=AC
  if command -v timeout >/dev/null 2>&1; then
    if [[ -f "$input" ]]; then
      if timeout "$timeout_seconds" "$executable" < "$input" > "$stdout_file" 2> "$stderr_file"; then
        rc=0
      else
        rc=$?
      fi
    else
      if timeout "$timeout_seconds" "$executable" > "$stdout_file" 2> "$stderr_file"; then
        rc=0
      else
        rc=$?
      fi
    fi
  else
    if [[ -f "$input" ]]; then
      if "$executable" < "$input" > "$stdout_file" 2> "$stderr_file"; then
        rc=0
      else
        rc=$?
      fi
    else
      if "$executable" > "$stdout_file" 2> "$stderr_file"; then
        rc=0
      else
        rc=$?
      fi
    fi
  fi

  cp "$stdout_file" "$actual_file"
  if [[ -s "$actual_file" ]]; then
    last_byte=$(tail -c 1 "$actual_file" | od -An -tuC | tr -d '[:space:]')
    if [[ "$last_byte" != "10" ]]; then
      printf '\n' >> "$actual_file"
    fi
  fi
  printf '%d\n' "$rc" >> "$actual_file"

  if [[ -f "$expected" ]]; then
    if cmp -s "$expected" "$actual_file"; then
      output_match=true
    elif diff -q \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual_file") >/dev/null; then
      output_match=true
    else
      status=WRONG_OUTPUT
    fi
  fi
  if [[ "$rc" -ne 0 ]]; then
    status=RUNTIME_FAIL
  fi
  if [[ "$status" != AC ]]; then
    status="${status}(match=${output_match})"
  else
    status="${status}(match=${output_match})"
  fi
  if [[ "$status" == AC\(* ]] && [[ ! -f "$expected" ]]; then
    status=AC_NO_EXPECTATION
  fi

  printf '%-24s %-18s return=%d source=%s\n' "$case_name" "$status" "$rc" "$source_abs"
  if [[ "$status" == AC || "$status" == AC_NO_EXPECTATION ]]; then
    return 0
  fi
  return 1
}

if [[ $# -eq 0 ]]; then
  PYTHONDONTWRITEBYTECODE=1 exec python3 "$root_dir/scripts/run_apple_asm_tests.py"
fi

if [[ ! -x "$compiler" ]]; then
  echo "error: compiler is missing: $compiler" >&2
  exit 2
fi
if [[ ! -f "$runtime" ]]; then
  echo "error: runtime is missing: $runtime" >&2
  exit 2
fi

failures=0
for source in "$@"; do
  if ! run_custom_case "$source"; then
    failures=$((failures + 1))
  fi
done

exit $((failures > 0 ? 1 : 0))
