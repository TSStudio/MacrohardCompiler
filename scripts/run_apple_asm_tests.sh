#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler="$root_dir/build/compiler"
runtime="$root_dir/build/libsysy_runtime.a"
artifact_root="$root_dir/artifacts/asm/apple"
timeout_seconds=${RUN_TIMEOUT:-10}
test_suites=${TEST_SUITES:-"functional h_functional performance"}
compiler_opt_level=${COMPILER_OPT_LEVEL:-0}
run_jobs=${RUN_JOBS:-1}
result_root="$root_dir/build/asm-tests/compiler-O$compiler_opt_level"

case "$run_jobs" in
  ''|*[!0-9]*|0)
    echo "error: RUN_JOBS must be a positive integer" >&2
    exit 2
    ;;
esac

if [[ ! -x "$compiler" || ! -f "$runtime" ]]; then
  echo "error: build/compiler or build/libsysy_runtime.a is missing" >&2
  echo "run: cmake -S . -B build && cmake --build build" >&2
  exit 2
fi

rm -rf "$result_root"
mkdir -p "$result_root"

echo "validation: handwritten Apple AArch64 assembly, compiler O$compiler_opt_level"
echo "parallel_jobs=$run_jobs"

manifest="$result_root/manifest.tsv"
status_dir="$result_root/status"
mkdir -p "$status_dir"
current=0
for suite in $test_suites; do
  while IFS= read -r expected; do
    source=${expected%.out}.sy
    [[ -f "$source" ]] || continue
    current=$((current + 1))
    printf '%d\t%s\t%s\n' "$current" "$suite" "$expected" >>"$manifest"
  done < <(find "$root_dir/cases/$suite" -maxdepth 1 -name '*.out' | sort)
done
case_total=$current

run_case() {
    local current=$1
    local suite=$2
    local expected=$3
    local source=${expected%.out}.sy

    relative=${source#"$root_dir/cases/"}
    stem=${relative%.sy}
    case_dir=$(dirname "$stem")
    name=$(basename "$stem")
    output_dir="$result_root/$case_dir"
    asm_dir="$artifact_root/$case_dir"
    mkdir -p "$output_dir" "$asm_dir"

    assembly="$asm_dir/$name.s"
    executable="$output_dir/$name.exe"
    stdout_file="$output_dir/$name.stdout"
    stderr_file="$output_dir/$name.stderr"
    actual="$output_dir/$name.actual"
    diff_file="$output_dir/$name.diff"
    input=${source%.sy}.in
    status_file="$status_dir/$current.status"

    printf '[%d/%d] %s\n' "$current" "$case_total" "$stem"
    if ! "$compiler" -S "$source" "-O$compiler_opt_level" --target=apple-silicon -o "$assembly" \
        >"$stderr_file" 2>&1; then
      echo "FAIL compile  $stem"
      printf 'failed\n' >"$status_file"
      return
    fi
    if ! clang++ "$assembly" "$runtime" -o "$executable" >>"$stderr_file" 2>&1; then
      echo "FAIL assemble $stem"
      printf 'failed\n' >"$status_file"
      return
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
      printf 'timeout\n' >"$status_file"
      return
    fi

    cp "$stdout_file" "$actual"
    if [[ -s "$actual" ]]; then
      last_byte=$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')
      if [[ "$last_byte" != "10" ]]; then printf '\n' >>"$actual"; fi
    fi
    printf '%d\n' "$return_code" >>"$actual"

    if cmp -s "$expected" "$actual"; then
      printf 'passed\n' >"$status_file"
    elif diff -q \
        <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
        <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
      printf 'normalized\n' >"$status_file"
    else
      diff -u "$expected" "$actual" >"$diff_file" || true
      echo "FAIL compare  $stem"
      printf 'failed\n' >"$status_file"
    fi
}

export -f run_case
export root_dir compiler runtime artifact_root timeout_seconds compiler_opt_level result_root
export status_dir case_total
while IFS=$'\t' read -r index suite expected; do
  printf '%s\0%s\0%s\0' "$index" "$suite" "$expected"
done <"$manifest" | xargs -0 -n3 -P "$run_jobs" bash -c 'run_case "$1" "$2" "$3"' _

passed=0
failed=0
timed_out=0
normalized=0
for status_file in "$status_dir"/*.status; do
  status=$(<"$status_file")
  case "$status" in
    passed) passed=$((passed + 1)) ;;
    normalized)
      passed=$((passed + 1))
      normalized=$((normalized + 1))
      ;;
    timeout) timed_out=$((timed_out + 1)) ;;
    *) failed=$((failed + 1)) ;;
  esac
done
total=$((passed + failed + timed_out))
if [[ $total -lt $case_total ]]; then
  failed=$((failed + case_total - total))
  total=$case_total
fi

echo
echo "total=$total passed=$passed failed=$failed timeout=$timed_out normalized=$normalized"
echo "compiler_opt_level=O$compiler_opt_level"
echo "results=$result_root"

[[ $failed -eq 0 && $timed_out -eq 0 ]]
