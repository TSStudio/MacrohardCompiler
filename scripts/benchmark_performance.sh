#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler=${COMPILER:-"$root_dir/build/compiler"}
runtime=${RUNTIME:-"$root_dir/build/libsysy_runtime.a"}
label=${BENCHMARK_LABEL:-local}
timeout_seconds=${RUN_TIMEOUT:-30}
run_repetitions=${RUN_REPETITIONS:-1}
case_filter=${CASE_FILTER:-}
result_csv=${RESULT_CSV:-"$root_dir/.local-doc-archive/docs/performance/local/${label}.csv"}
work_root="$root_dir/build/performance-benchmark/$label"
initial_cooldown=${PERFORMANCE_INITIAL_COOLDOWN_SECONDS:-5}
case_cooldown=${PERFORMANCE_CASE_COOLDOWN_SECONDS:-1}

if [[ ! -x "$compiler" || ! -f "$runtime" ]]; then
  echo "error: compiler or runtime is missing" >&2
  exit 2
fi

mkdir -p "$(dirname "$result_csv")" "$work_root"
printf 'case,status,compile_seconds,run_seconds,exit_code,output_match\n' >"$result_csv"

sources=()
while IFS= read -r source; do sources+=("$source"); done < <(
  find "$root_dir/cases/performance" -maxdepth 1 -name '*.sy' | sort | awk \
    -v filter="$case_filter" 'filter == "" || $0 ~ filter'
)
if [[ ${#sources[@]} -eq 0 ]]; then
  echo "error: no performance cases selected" >&2
  exit 2
fi
total=${#sources[@]}
current=0
failed=0

for source in "${sources[@]}"; do
  current=$((current + 1))
  name=$(basename "${source%.sy}")
  expected=${source%.sy}.out
  input=${source%.sy}.in
  assembly="$work_root/$name.s"
  executable="$work_root/$name.exe"
  stdout_file="$work_root/$name.stdout"
  actual="$work_root/$name.actual"
  stderr_file="$work_root/$name.stderr"
  compile_time="$work_root/$name.compile.time"
  run_time="$work_root/$name.run.time"
  printf '[%d/%d] %s\n' "$current" "$total" "$name"

  /usr/bin/time -p -o "$compile_time" "$compiler" -S "$source" -O1 \
    --target=apple-silicon -o "$assembly" >"$stderr_file" 2>&1
  compile_status=$?
  compile_seconds=$(awk '$1 == "real" { print $2 }' "$compile_time")
  if [[ $compile_status -ne 0 ]]; then
    printf '%s,COMPILE_FAIL,%s,0,%d,false\n' "$name" "$compile_seconds" \
      "$compile_status" >>"$result_csv"
    failed=$((failed + 1))
    continue
  fi
  if ! clang++ "$assembly" "$runtime" -o "$executable" >>"$stderr_file" 2>&1; then
    printf '%s,ASSEMBLE_FAIL,%s,0,1,false\n' "$name" "$compile_seconds" >>"$result_csv"
    failed=$((failed + 1))
    continue
  fi

  samples="$work_root/$name.run.samples"
  : >"$samples"
  return_code=0
  for ((run = 1; run <= run_repetitions; ++run)); do
    if [[ $current -eq 1 && $run -eq 1 ]]; then
      echo "cooldown ${initial_cooldown}s before first performance sample"
      sleep "$initial_cooldown"
    else
      sleep "$case_cooldown"
    fi
    if [[ -f "$input" ]]; then
      /usr/bin/time -p -o "$run_time" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
        "$timeout_seconds" "$executable" <"$input" >"$stdout_file" 2>>"$stderr_file"
    else
      /usr/bin/time -p -o "$run_time" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
        "$timeout_seconds" "$executable" </dev/null >"$stdout_file" 2>>"$stderr_file"
    fi
    return_code=$?
    sample_seconds=$(perl -ne '
      if (/TOTAL:\s*(\d+)H-(\d+)M-(\d+)S-(\d+)us/) {
        $last = $1 * 3600 + $2 * 60 + $3 + $4 / 1000000;
      }
      END { printf "%.6f", $last if defined $last }
    ' "$stderr_file")
    if [[ -z "$sample_seconds" ]]; then
      sample_seconds=$(awk '$1 == "real" { print $2 }' "$run_time")
    fi
    printf '%s\n' "$sample_seconds" >>"$samples"
    if [[ $return_code -ne 0 ]]; then break; fi
  done
  run_seconds=$(sort -n "$samples" | awk '{ sample[NR] = $1 } END {
    if (NR % 2) print sample[(NR + 1) / 2];
    else print (sample[NR / 2] + sample[NR / 2 + 1]) / 2;
  }')
  status=AC
  if [[ $return_code -eq 142 ]]; then status=TIMEOUT; fi

  cp "$stdout_file" "$actual"
  if [[ -s "$actual" ]]; then
    last_byte=$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')
    if [[ "$last_byte" != "10" ]]; then printf '\n' >>"$actual"; fi
  fi
  printf '%d\n' "$return_code" >>"$actual"
  output_match=false
  if cmp -s "$expected" "$actual" || diff -q \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
    output_match=true
  else
    status=WRONG_OUTPUT
  fi
  if [[ "$status" != AC || "$output_match" != true ]]; then failed=$((failed + 1)); fi
  printf '%s,%s,%s,%s,%d,%s\n' "$name" "$status" "$compile_seconds" "$run_seconds" \
    "$return_code" "$output_match" >>"$result_csv"
done

echo "results=$result_csv"
echo "total=$total failed=$failed"
[[ $failed -eq 0 ]]
