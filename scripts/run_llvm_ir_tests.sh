#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler="$root_dir/build/compiler"
runtime="$root_dir/build/libsysy_runtime.a"
artifact_root="$root_dir/artifacts/llvm"
timeout_seconds=${RUN_TIMEOUT:-10}
host_opt_level=${HOST_OPT_LEVEL:-0}
compiler_opt_level=${COMPILER_OPT_LEVEL:-0}
test_suites=${TEST_SUITES:-"functional h_functional performance"}
result_root="$root_dir/build/runtime-tests/compiler-O$compiler_opt_level-host-O$host_opt_level"

if [[ ! -x "$compiler" || ! -f "$runtime" ]]; then
  echo "error: build/compiler or build/libsysy_runtime.a is missing" >&2
  echo "run: cmake -S . -B build && cmake --build build" >&2
  exit 2
fi

rm -rf "$result_root"
mkdir -p "$result_root"

echo "validation: compiler O$compiler_opt_level IR, Clang host O$host_opt_level (not target codegen)"

passed=0
failed=0
timed_out=0
normalized=0
total=0
current=0
case_total=0

for suite in $test_suites; do
  count=$(find "$root_dir/cases/$suite" -maxdepth 1 -name '*.out' | wc -l | tr -d '[:space:]')
  case_total=$((case_total + count))
done

for suite in $test_suites; do
while IFS= read -r expected; do
  source=${expected%.out}.sy
  [[ -f "$source" ]] || continue

  relative=${source#"$root_dir/cases/"}
  stem=${relative%.sy}
  case_dir=$(dirname "$stem")
  name=$(basename "$stem")
  output_dir="$result_root/$case_dir"
  llvm_dir="$artifact_root/$case_dir"
  mkdir -p "$output_dir" "$llvm_dir"

  llvm="$llvm_dir/$name.ll"
  executable="$output_dir/$name.exe"
  stdout_file="$output_dir/$name.stdout"
  stderr_file="$output_dir/$name.stderr"
  actual="$output_dir/$name.actual"
  diff_file="$output_dir/$name.diff"
  input=${source%.sy}.in

  total=$((total + 1))
  current=$((current + 1))
  printf '[%d/%d] %s\n' "$current" "$case_total" "$stem"
  if ! "$compiler" --emit-llvm "$source" "-O$compiler_opt_level" -o "$llvm" >"$stderr_file" 2>&1; then
    echo "FAIL compile  $stem"
    failed=$((failed + 1))
    continue
  fi
  if ! clang++ -Wno-override-module "-O$host_opt_level" "$llvm" "$runtime" -o "$executable" \
      >>"$stderr_file" 2>&1; then
    echo "FAIL link     $stem"
    failed=$((failed + 1))
    continue
  fi

  if [[ -f "$input" ]]; then
    perl -e '$seconds = shift; alarm $seconds; exec @ARGV' "$timeout_seconds" \
      "$executable" <"$input" >"$stdout_file" 2>>"$stderr_file"
  else
    perl -e '$seconds = shift; alarm $seconds; exec @ARGV' "$timeout_seconds" \
      "$executable" </dev/null >"$stdout_file" 2>>"$stderr_file"
  fi
  return_code=$?

  if [[ $return_code -eq 142 ]]; then
    echo "TIMEOUT       $stem"
    timed_out=$((timed_out + 1))
    continue
  fi

  cp "$stdout_file" "$actual"
  if [[ -s "$actual" ]]; then
    last_byte=$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')
    if [[ "$last_byte" != "10" ]]; then
      printf '\n' >>"$actual"
    fi
  fi
  printf '%d\n' "$return_code" >>"$actual"

  if cmp -s "$expected" "$actual"; then
    passed=$((passed + 1))
  elif diff -q \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
    passed=$((passed + 1))
    normalized=$((normalized + 1))
  else
    diff -u "$expected" "$actual" >"$diff_file" || true
    echo "FAIL compare  $stem"
    failed=$((failed + 1))
  fi
done < <(find "$root_dir/cases/$suite" -maxdepth 1 -name '*.out' | sort)
done

echo
echo "total=$total passed=$passed failed=$failed timeout=$timed_out normalized=$normalized"
echo "compiler_opt_level=O$compiler_opt_level"
echo "host_opt_level=O$host_opt_level (validation only)"
echo "results=$result_root"

[[ $failed -eq 0 && $timed_out -eq 0 ]]
