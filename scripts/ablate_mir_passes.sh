#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler=${COMPILER:-"$root_dir/build/compiler"}
runtime=${RUNTIME:-"$root_dir/build/libsysy_runtime.a"}
scope=${ABLATE_SCOPE:-all}
timeout_seconds=${RUN_TIMEOUT:-30}
repetitions=${RUN_REPETITIONS:-3}
case_filter=${CASE_FILTER:-}
pass_filter=${PASS_FILTER:-}
start_pass=${START_PASS:-}
start_case=${START_CASE:-}
label=${ABLATION_LABEL:-mir_pass_ablation}
detail_csv=${RESULT_CSV:-"$root_dir/.local-doc-archive/docs/performance/local/${label}.csv"}
summary_csv=${SUMMARY_CSV:-"$root_dir/.local-doc-archive/docs/performance/local/${label}_summary.csv"}
work_root="$root_dir/build/mir-pass-ablation/$label"
initial_cooldown=${PERFORMANCE_INITIAL_COOLDOWN_SECONDS:-5}
case_cooldown=${PERFORMANCE_CASE_COOLDOWN_SECONDS:-1}

if [[ ! -x "$compiler" || ! -f "$runtime" ]]; then
  echo "error: compiler or runtime is missing; build the project first" >&2
  exit 2
fi
if [[ "$scope" != all && "$scope" != preset ]]; then
  echo "error: ABLATE_SCOPE must be 'all' or 'preset'" >&2
  exit 2
fi
if [[ "$repetitions" -lt 1 ]]; then
  echo "error: RUN_REPETITIONS must be positive" >&2
  exit 2
fi
if [[ -z "$start_pass" && -n "$start_case" ]]; then
  echo "error: START_CASE requires START_PASS" >&2
  exit 2
fi

mkdir -p "$(dirname "$detail_csv")" "$(dirname "$summary_csv")" "$work_root"

pass_table="$work_root/passes.csv"
"$compiler" --list-mir-passes -O1 >"$pass_table"
enabled_passes="$work_root/enabled-passes.txt"
awk -F, -v scope="$scope" '
  scope == "all" || $2 == "enabled" { print $1 }
' "$pass_table" >"$enabled_passes"
passes="$work_root/selected-passes.txt"
awk -v filter="$pass_filter" 'filter == "" || $0 ~ filter' "$enabled_passes" >"$passes"
if [[ ! -s "$passes" ]]; then
  echo "error: no MIR passes selected" >&2
  exit 2
fi

if [[ -n "$start_pass" ]]; then
  remaining_passes="$work_root/remaining-passes.txt"
  awk -v start="$start_pass" '
    $0 == start { found = 1 }
    found { print }
  ' "$passes" >"$remaining_passes"
  if [[ ! -s "$remaining_passes" || "$(head -n 1 "$remaining_passes")" != "$start_pass" ]]; then
    echo "error: START_PASS is not in the selected pass set: $start_pass" >&2
    exit 2
  fi
  passes="$remaining_passes"
fi

all_enabled=$(awk 'BEGIN { first = 1 } { if (!first) printf ","; printf "%s", $0; first = 0 } END { print "" }' "$enabled_passes")
cases="$work_root/cases.txt"
find "$root_dir/cases/performance" -maxdepth 1 -name '*.sy' | sort | awk \
  -v filter="$case_filter" 'filter == "" || $0 ~ filter' >"$cases"
if [[ ! -s "$cases" ]]; then
  echo "error: no performance cases selected" >&2
  exit 2
fi

pass_count=$(wc -l <"$passes" | tr -d '[:space:]')
case_count=$(wc -l <"$cases" | tr -d '[:space:]')
first_case_count=$case_count
if [[ -n "$start_case" ]]; then
  first_case_count=$(awk -v start="$start_case" '
    { name = $0; sub(/^.*\//, "", name); sub(/\.sy$/, "", name) }
    name == start { found = 1 }
    found { count++ }
    END { print count + 0 }
  ' "$cases")
  if [[ "$first_case_count" -eq 0 ]]; then
    echo "error: START_CASE was not found: $start_case" >&2
    exit 2
  fi
fi
if [[ -n "$start_pass" ]]; then
  total=$(((pass_count - 1) * case_count + first_case_count))
else
  total=$(((pass_count + 1) * case_count))
fi
current=0
failed=0
sample_count=0

if [[ -z "$start_pass" ]]; then
  header='variant,disabled_pass,case,status,compile_seconds'
  for ((run = 1; run <= repetitions; ++run)); do header+=",run${run}_seconds"; done
  header+=',mean_seconds,exit_code,output_match'
  printf '%s\n' "$header" >"$detail_csv"
elif [[ ! -f "$detail_csv" ]]; then
  echo "error: resume detail CSV does not exist: $detail_csv" >&2
  exit 2
fi

run_variant() {
  local variant=$1
  local disabled=$2
  local variant_dir="$work_root/$variant"
  mkdir -p "$variant_dir"

  while IFS= read -r source; do
    local name
    name=$(basename "${source%.sy}")
    if [[ "$disabled" == "$start_pass" && -n "$start_case" && "$name" != "$start_case" &&
          $current -eq 0 ]]; then
      continue
    fi
    current=$((current + 1))
    local expected=${source%.sy}.out
    local input=${source%.sy}.in
    local assembly="$variant_dir/$name.s"
    local executable="$variant_dir/$name.exe"
    local stdout_file="$variant_dir/$name.stdout"
    local actual="$variant_dir/$name.actual"
    local stderr_file="$variant_dir/$name.stderr"
    local compile_time="$variant_dir/$name.compile.time"
    local samples="$variant_dir/$name.samples"
    printf '[%d/%d] %-24s %s\n' "$current" "$total" "$variant" "$name"

    local pass_args=("--mir-opt=$all_enabled")
    if [[ -n "$disabled" ]]; then pass_args+=("--mir-disable=$disabled"); fi
    /usr/bin/time -p -o "$compile_time" "$compiler" -S "$source" -O1 \
      --target=apple-silicon "${pass_args[@]}" -o "$assembly" >"$stderr_file" 2>&1
    local compile_status=$?
    local compile_seconds
    compile_seconds=$(awk '$1 == "real" { print $2 }' "$compile_time")
    if [[ $compile_status -ne 0 ]]; then
      printf '%s,%s,%s,COMPILE_FAIL,%s' "$variant" "$disabled" "$name" \
        "$compile_seconds" >>"$detail_csv"
      for ((run = 1; run <= repetitions; ++run)); do printf ',0' >>"$detail_csv"; done
      printf ',0,%d,false\n' "$compile_status" >>"$detail_csv"
      failed=$((failed + 1))
      continue
    fi
    if ! clang++ "$assembly" "$runtime" -o "$executable" >>"$stderr_file" 2>&1; then
      printf '%s,%s,%s,ASSEMBLE_FAIL,%s' "$variant" "$disabled" "$name" \
        "$compile_seconds" >>"$detail_csv"
      for ((run = 1; run <= repetitions; ++run)); do printf ',0' >>"$detail_csv"; done
      printf ',0,1,false\n' >>"$detail_csv"
      failed=$((failed + 1))
      continue
    fi

    : >"$samples"
    local return_code=0
    local status=AC
    for ((run = 1; run <= repetitions; ++run)); do
      local run_time="$variant_dir/$name.run${run}.time"
      if [[ $sample_count -eq 0 ]]; then
        echo "cooldown ${initial_cooldown}s before first performance sample"
        sleep "$initial_cooldown"
      else
        sleep "$case_cooldown"
      fi
      sample_count=$((sample_count + 1))
      if [[ -f "$input" ]]; then
        /usr/bin/time -p -o "$run_time" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
          "$timeout_seconds" "$executable" <"$input" >"$stdout_file" 2>>"$stderr_file"
      else
        /usr/bin/time -p -o "$run_time" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
          "$timeout_seconds" "$executable" </dev/null >"$stdout_file" 2>>"$stderr_file"
      fi
      return_code=$?
      awk '$1 == "real" { print $2 }' "$run_time" >>"$samples"
      if [[ $return_code -eq 142 ]]; then status=TIMEOUT; break; fi
      if [[ $return_code -ne 0 ]]; then status=RUNTIME_FAIL; break; fi
    done
    while [[ $(wc -l <"$samples" | tr -d '[:space:]') -lt $repetitions ]]; do
      printf '0\n' >>"$samples"
    done
    local mean_seconds
    mean_seconds=$(awk '{ sum += $1 } END { if (NR) printf "%.6f", sum / NR; else print "0" }' "$samples")
    if [[ "$status" != AC ]]; then mean_seconds=0; fi

    cp "$stdout_file" "$actual"
    if [[ -s "$actual" ]]; then
      local last_byte
      last_byte=$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')
      if [[ "$last_byte" != 10 ]]; then printf '\n' >>"$actual"; fi
    fi
    printf '%d\n' "$return_code" >>"$actual"
    local output_match=false
    if [[ "$status" == AC ]]; then
      if cmp -s "$expected" "$actual" || diff -q \
          <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
          <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
        output_match=true
      else
        status=WRONG_OUTPUT
      fi
    fi
    if [[ "$status" != AC || "$output_match" != true ]]; then failed=$((failed + 1)); fi

    printf '%s,%s,%s,%s,%s' "$variant" "$disabled" "$name" "$status" \
      "$compile_seconds" >>"$detail_csv"
    while IFS= read -r sample; do printf ',%s' "$sample" >>"$detail_csv"; done <"$samples"
    printf ',%s,%d,%s\n' "$mean_seconds" "$return_code" "$output_match" >>"$detail_csv"
  done <"$cases"
}

if [[ -z "$start_pass" ]]; then run_variant baseline ''; fi
while IFS= read -r pass; do run_variant "without_$pass" "$pass"; done <"$passes"

mean_column=$((6 + repetitions))
awk -F, -v mean_column="$mean_column" '
  BEGIN { print "disabled_pass,comparable_cases,geometric_pass_benefit" }
  NR == 1 { next }
  $1 == "baseline" && $4 == "AC" && $mean_column > 0 {
    baseline[$3] = $mean_column
    next
  }
  $1 != "baseline" && $4 == "AC" && $mean_column > 0 && ($3 in baseline) {
    key = $2
    count[key]++
    log_sum[key] += log($mean_column / baseline[$3])
  }
  END {
    for (key in count) printf "%s,%d,%.6f\n", key, count[key], exp(log_sum[key] / count[key])
  }
' "$detail_csv" | { IFS= read -r header; printf '%s\n' "$header"; sort; } >"$summary_csv"

echo "details=$detail_csv"
echo "summary=$summary_csv"
echo "passes=$pass_count cases=$case_count repetitions=$repetitions failed=$failed"
if [[ -n "$start_pass" ]]; then
  echo "resumed_from_pass=$start_pass resumed_from_case=${start_case:-first}"
fi
echo "geometric_pass_benefit > 1 means disabling the pass made programs slower"
[[ $failed -eq 0 ]]
