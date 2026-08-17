#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler=${COMPILER:-"$root_dir/build/compiler"}
runtime=${RUNTIME:-"$root_dir/build/libsysy_runtime.a"}
pass=${MIR_PASS:-}
disable_profile=${MIR_DISABLE_PROFILE:-}
pass_mode=${MIR_PASS_MODE:-preset}
case_filter=${CASE_FILTER:-}
common_disable=${COMMON_MIR_DISABLE:-}
repetitions=${RUN_REPETITIONS:-3}
timeout_seconds=${RUN_TIMEOUT:-30}
initial_cooldown=${PERFORMANCE_INITIAL_COOLDOWN_SECONDS:-5}
case_cooldown=${PERFORMANCE_CASE_COOLDOWN_SECONDS:-1}
label=${BENCHMARK_LABEL:-"paired_${pass}"}
result_csv=${RESULT_CSV:-"$root_dir/.local-doc-archive/docs/performance/local/${label}.csv"}
work_root="$root_dir/build/mir-pass-paired/$label"

if [[ -z "$pass" && -z "$disable_profile" ]]; then
  echo "error: MIR_PASS or MIR_DISABLE_PROFILE is required" >&2
  exit 2
fi
if [[ "$pass_mode" != preset && "$pass_mode" != opt-in ]]; then
  echo "error: MIR_PASS_MODE must be preset or opt-in" >&2
  exit 2
fi
if [[ ! -x "$compiler" || ! -f "$runtime" ]]; then
  echo "error: compiler or runtime is missing; build the project first" >&2
  exit 2
fi
if [[ $repetitions -lt 1 ]]; then
  echo "error: RUN_REPETITIONS must be positive" >&2
  exit 2
fi
known_passes=$("$compiler" --list-mir-passes -O1 | cut -d, -f1)
if [[ -n "$pass" ]] &&
   ! grep -Fxq "$pass" <<<"$known_passes"; then
  echo "error: unknown O1 MIR pass: $pass" >&2
  exit 2
fi
if [[ -n "$disable_profile" ]]; then
  IFS=, read -r -a profile_passes <<<"$disable_profile"
  for profile_pass in "${profile_passes[@]}"; do
    if ! grep -Fxq "$profile_pass" <<<"$known_passes"; then
      echo "error: unknown O1 MIR pass in MIR_DISABLE_PROFILE: $profile_pass" >&2
      exit 2
    fi
  done
fi

mkdir -p "$(dirname "$result_csv")" "$work_root"
header='case,status,enabled_min_seconds,disabled_min_seconds,pass_benefit,output_match'
for ((run = 1; run <= repetitions; ++run)); do
  header+=",enabled_run${run}_seconds,disabled_run${run}_seconds"
done
printf '%s\n' "$header" >"$result_csv"

sources=()
while IFS= read -r source; do sources+=("$source"); done < <(
  find "$root_dir/cases/performance" -maxdepth 1 -name '*.sy' | sort | awk \
    -v filter="$case_filter" 'filter == "" || $0 ~ filter'
)
if [[ ${#sources[@]} -eq 0 ]]; then
  echo "error: no performance cases selected" >&2
  exit 2
fi

compile_variant() {
  local source=$1
  local variant=$2
  local assembly=$3
  local executable=$4
  local stderr_file=$5
  local -a args=(-S "$source" -O1 --target=apple-silicon)
  local disabled=$common_disable
  if [[ -n "$disable_profile" && "$variant" == disabled ]]; then
    if [[ -n "$disabled" ]]; then disabled+=","; fi
    disabled+="$disable_profile"
  elif [[ "$pass_mode" == opt-in && "$variant" == enabled ]]; then
    args+=("--mir-opt=$pass")
  elif [[ "$pass_mode" == preset && "$variant" == disabled ]]; then
    if [[ -n "$disabled" ]]; then disabled+=","; fi
    disabled+="$pass"
  fi
  if [[ -n "$disabled" ]]; then args+=("--mir-disable=$disabled"); fi
  "$compiler" "${args[@]}" -o "$assembly" >"$stderr_file" 2>&1 &&
    clang++ "$assembly" "$runtime" -o "$executable" >>"$stderr_file" 2>&1
}

run_variant() {
  local executable=$1
  local input=$2
  local stdout_file=$3
  local run_stderr=$4
  local time_file=$5
  : >"$run_stderr"
  if [[ -f "$input" ]]; then
    /usr/bin/time -p -o "$time_file" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
      "$timeout_seconds" "$executable" <"$input" >"$stdout_file" 2>"$run_stderr"
  else
    /usr/bin/time -p -o "$time_file" perl -e '$seconds = shift; alarm $seconds; exec @ARGV' \
      "$timeout_seconds" "$executable" </dev/null >"$stdout_file" 2>"$run_stderr"
  fi
}

record_sample() {
  local run_stderr=$1
  local time_file=$2
  local samples=$3
  local seconds
  seconds=$(perl -ne '
    if (/TOTAL:\s*(\d+)H-(\d+)M-(\d+)S-(\d+)us/) {
      $last = $1 * 3600 + $2 * 60 + $3 + $4 / 1000000;
    }
    END { printf "%.6f", $last if defined $last }
  ' "$run_stderr")
  if [[ -z "$seconds" ]]; then
    seconds=$(awk '$1 == "real" { print $2 }' "$time_file")
  fi
  printf '%s\n' "$seconds" >>"$samples"
}

echo "cooldown ${initial_cooldown}s before first performance sample"
sleep "$initial_cooldown"
failed=0
current=0
for source in "${sources[@]}"; do
  current=$((current + 1))
  name=$(basename "${source%.sy}")
  case_dir="$work_root/$name"
  mkdir -p "$case_dir"
  printf '[%d/%d] %s\n' "$current" "${#sources[@]}" "$name"

  compile_ok=true
  for variant in enabled disabled; do
    if ! compile_variant "$source" "$variant" "$case_dir/$variant.s" \
        "$case_dir/$variant.exe" "$case_dir/$variant.stderr"; then
      compile_ok=false
    fi
    : >"$case_dir/$variant.samples"
  done
  if [[ "$compile_ok" != true ]]; then
    printf '%s,COMPILE_FAIL,0,0,0,false' "$name" >>"$result_csv"
    for ((run = 1; run <= repetitions; ++run)); do printf ',0,0' >>"$result_csv"; done
    printf '\n' >>"$result_csv"
    failed=$((failed + 1))
    continue
  fi

  status=AC
  for ((run = 1; run <= repetitions; ++run)); do
    if ((run % 2)); then order=(enabled disabled); else order=(disabled enabled); fi
    for variant in "${order[@]}"; do
      sleep "$case_cooldown"
      run_stderr="$case_dir/$variant.run${run}.stderr"
      time_file="$case_dir/$variant.run${run}.time"
      if ! run_variant "$case_dir/$variant.exe" "${source%.sy}.in" \
          "$case_dir/$variant.stdout" "$run_stderr" "$time_file"; then
        status=RUNTIME_FAIL
      fi
      record_sample "$run_stderr" "$time_file" "$case_dir/$variant.samples"
    done
  done

  output_match=true
  for variant in enabled disabled; do
    actual="$case_dir/$variant.actual"
    cp "$case_dir/$variant.stdout" "$actual"
    if [[ -s "$actual" && "$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')" != 10 ]]; then
      printf '\n' >>"$actual"
    fi
    printf '0\n' >>"$actual"
    if ! cmp -s "${source%.sy}.out" "$actual" && ! diff -q \
        <(perl -0777 -pe 's/[ \t\r\n]+\z//' "${source%.sy}.out") \
        <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
      output_match=false
      status=WRONG_OUTPUT
    fi
  done

  enabled_min=$(sort -n "$case_dir/enabled.samples" | head -n 1)
  disabled_min=$(sort -n "$case_dir/disabled.samples" | head -n 1)
  benefit=$(awk -v enabled="$enabled_min" -v disabled="$disabled_min" \
    'BEGIN { if (enabled > 0) printf "%.6f", disabled / enabled; else print "0" }')
  printf '%s,%s,%s,%s,%s,%s' "$name" "$status" "$enabled_min" "$disabled_min" \
    "$benefit" "$output_match" >>"$result_csv"
  for ((run = 1; run <= repetitions; ++run)); do
    enabled_sample=$(sed -n "${run}p" "$case_dir/enabled.samples")
    disabled_sample=$(sed -n "${run}p" "$case_dir/disabled.samples")
    printf ',%s,%s' "$enabled_sample" "$disabled_sample" >>"$result_csv"
  done
  printf '\n' >>"$result_csv"
  if [[ "$status" != AC || "$output_match" != true ]]; then failed=$((failed + 1)); fi
done

geomean=$(awk -F, '
  NR > 1 && $2 == "AC" && $5 > 0 { count++; sum += log($5) }
  END { if (count) printf "%.6f", exp(sum / count); else print "0" }
' "$result_csv")
echo "results=$result_csv"
echo "geometric_pass_benefit=$geomean"
echo "total=${#sources[@]} failed=$failed"
[[ $failed -eq 0 ]]
