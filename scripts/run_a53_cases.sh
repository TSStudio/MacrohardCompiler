#!/usr/bin/env bash

set -euo pipefail

root_dir=$(cd "$(dirname "$0")/.." && pwd)
env_file="$root_dir/.a53.env"
if [[ -f "$env_file" ]]; then
  set -a
  # shellcheck disable=SC1090
  source "$env_file"
  set +a
fi

compiler=${COMPILER:-"$root_dir/build/compiler"}
host=${A53_HOST:-}
user=${A53_USER:-root}
remote_root=${A53_REMOTE_ROOT:-/tmp/macrohard-a53}
runtime_source="$root_dir/runtime/sylib.cpp"
if [[ ! -f "$runtime_source" ]]; then
  runtime_source="$root_dir/runtime/sylib.c"
fi
if [[ ! -f "$runtime_source" ]]; then
  echo "error: missing runtime source (runtime/sylib.cpp or runtime/sylib.c)" >&2
  exit 2
fi
repetitions=${A53_RUN_REPETITIONS:-1}
timeout_seconds=${A53_RUN_TIMEOUT:-30}
initial_cooldown=${A53_INITIAL_COOLDOWN_SECONDS:-0}
case_cooldown=${A53_CASE_COOLDOWN_SECONDS:-0}
timing_source=${A53_TIMING_SOURCE:-runtime}
result_csv=${A53_RESULT_CSV:-"$root_dir/.local-doc-archive/docs/performance/local/a53_remote_latest.csv"}
work_root=${A53_WORK_ROOT:-"$root_dir/build/a53-remote"}
mir_opt=${MIR_OPT:-}
mir_disable=${MIR_DISABLE:-}
assembly_dir=${A53_ASSEMBLY_DIR:-}
cpu_set=${A53_CPUSET:-}
password_helper="$root_dir/scripts/expect_password.exp"
target="$user@$host"
control="$work_root/ssh-control"

if [[ -z "$host" ]]; then
  echo "error: set A53_HOST (or define it in .a53.env)" >&2
  exit 2
fi
if [[ ! -x "$compiler" ]]; then
  echo "error: compiler is missing: $compiler" >&2
  exit 2
fi
if [[ ! -x "$password_helper" ]]; then
  echo "error: password helper is not executable: $password_helper" >&2
  exit 2
fi
if [[ -z ${A53_PASSWORD:-} ]]; then
  echo "error: set A53_PASSWORD in the environment" >&2
  exit 2
fi
if [[ $# -eq 0 ]]; then
  echo "usage: A53_PASSWORD=... $0 CASE [CASE ...]" >&2
  exit 2
fi
if ! [[ "$repetitions" =~ ^[1-9][0-9]*$ ]]; then
  echo "error: A53_RUN_REPETITIONS must be positive" >&2
  exit 2
fi
if [[ -n "$cpu_set" ]] && ! [[ "$cpu_set" =~ ^[0-9]+([,-][0-9]+)*$ ]]; then
  echo "error: A53_CPUSET must be a comma-separated CPU/range list" >&2
  exit 2
fi
if [[ "$timing_source" != runtime && "$timing_source" != wall ]]; then
  echo "error: A53_TIMING_SOURCE must be runtime or wall" >&2
  exit 2
fi

mkdir -p "$work_root" "$(dirname "$result_csv")"
rm -f "$control"

cleanup() {
  ssh -o ControlPath="$control" -O exit "$target" >/dev/null 2>&1 || true
  rm -f "$control"
}
trap cleanup EXIT

"$password_helper" ssh -M -o ControlPath="$control" -o ControlPersist=600 \
  -o StrictHostKeyChecking=accept-new -fN "$target"

ssh -o ControlPath="$control" "$target" \
  "mkdir -p '$remote_root' '$remote_root/inputs' && command -v g++ >/dev/null"
scp -q -o ControlPath="$control" "$runtime_source" \
  "$root_dir/runtime/sylib.h" "$target:$remote_root/"
runtime_basename=$(basename "$runtime_source")
ssh -o ControlPath="$control" "$target" \
  "cd '$remote_root' && if [ '$runtime_basename' = 'sylib.cpp' ]; then g++ -O2 -c sylib.cpp -o sylib.o; else gcc -O2 -x c -c sylib.c -o sylib.o; fi"
affinity_runner=
if [[ -n "$cpu_set" ]]; then
  scp -q -o ControlPath="$control" "$root_dir/tools/a53_affinity.c.in" \
    "$target:$remote_root/a53_affinity.c.in"
  ssh -o ControlPath="$control" "$target" \
    "cd '$remote_root' && gcc -D_GNU_SOURCE -O2 -x c a53_affinity.c.in -o a53_affinity"
  affinity_runner="'$remote_root/a53_affinity' '$cpu_set'"
fi
scp -q -o ControlPath="$control" "$root_dir/tools/a53_timeout.c.in" \
  "$target:$remote_root/a53_timeout.c.in"
ssh -o ControlPath="$control" "$target" \
  "cd '$remote_root' && gcc -O2 -x c -DMACROHARD_A53_TIMEOUT_STANDALONE=1 \
   a53_timeout.c.in -o a53_timeout"
timeout_runner="'$remote_root/a53_timeout'"

printf 'case,status,run_seconds,exit_code,output_match,repetitions\n' >"$result_csv"
first_execution=true
failed=0

for requested in "$@"; do
  if [[ -f "$requested" ]]; then
    source="$requested"
  else
    source="$root_dir/cases/performance/${requested%.sy}.sy"
  fi
  if [[ ! -f "$source" ]]; then
    echo "error: missing case source: $requested" >&2
    exit 2
  fi

  name=$(basename "${source%.sy}")
  input="${source%.sy}.in"
  expected="${source%.sy}.out"
  case_dir="$work_root/$name"
  remote_case="$remote_root/$name"
  assembly="$case_dir/$name.s"
  executable="$remote_case/$name.exe"
  mkdir -p "$case_dir"

  if [[ -n "$assembly_dir" ]]; then
    assembly_source="$assembly_dir/$name.s"
    if [[ ! -f "$assembly_source" ]]; then
      echo "error: missing pre-generated assembly: $assembly_source" >&2
      exit 2
    fi
    cp "$assembly_source" "$assembly"
  else
    compiler_args=(-S "$source" -O1 --target=cortex-a53 -o "$assembly")
    if [[ -n "$mir_opt" ]]; then compiler_args+=("--mir-opt=$mir_opt"); fi
    if [[ -n "$mir_disable" ]]; then compiler_args+=("--mir-disable=$mir_disable"); fi
    "$compiler" "${compiler_args[@]}"
  fi

  ssh -o ControlPath="$control" "$target" "mkdir -p '$remote_case'"
  upload=("$assembly")
  scp -q -o ControlPath="$control" "${upload[@]}" "$target:$remote_case/"
  if [[ -f "$input" ]]; then
    if command -v sha256sum >/dev/null; then
      input_hash=$(sha256sum "$input" | awk '{print $1}')
    elif command -v shasum >/dev/null; then
      input_hash=$(shasum -a 256 "$input" | awk '{print $1}')
    else
      echo "error: sha256sum and shasum are both missing" >&2
      exit 2
    fi
    cached_input="$remote_root/inputs/$input_hash.in"
    if ! ssh -o ControlPath="$control" "$target" "test -f '$cached_input'"; then
      compressed_input="$case_dir/$name.in.gz"
      gzip -c "$input" >"$compressed_input"
      scp -q -o ControlPath="$control" "$compressed_input" \
        "$target:$cached_input.tmp.gz"
      ssh -o ControlPath="$control" "$target" \
        "gzip -dc '$cached_input.tmp.gz' > '$cached_input.tmp' && \
         mv '$cached_input.tmp' '$cached_input' && rm -f '$cached_input.tmp.gz'"
    fi
    ssh -o ControlPath="$control" "$target" \
      "ln -sf '$cached_input' '$remote_case/$name.in'"
  fi
  ssh -o ControlPath="$control" "$target" \
    "cd '$remote_case' && g++ -O2 '$name.s' '$remote_root/sylib.o' -o '$name.exe'"

  samples="$case_dir/samples"
  : >"$samples"
  return_code=0
  for ((run = 1; run <= repetitions; ++run)); do
    if [[ "$first_execution" == true ]]; then
      sleep "$initial_cooldown"
      first_execution=false
    else
      sleep "$case_cooldown"
    fi
    remote_input=/dev/null
    if [[ -f "$input" ]]; then remote_input="$remote_case/$name.in"; fi
    ssh -o ControlPath="$control" "$target" \
      "cd '$remote_case'; $timeout_runner '$timeout_seconds' $affinity_runner '$executable' \
       < '$remote_input' > stdout 2> stderr; echo \$? > exit_code"
    scp -q -o ControlPath="$control" "$target:$remote_case/stdout" "$case_dir/stdout"
    scp -q -o ControlPath="$control" "$target:$remote_case/stderr" "$case_dir/stderr"
    scp -q -o ControlPath="$control" "$target:$remote_case/exit_code" "$case_dir/exit_code"
    return_code=$(tr -d '[:space:]' <"$case_dir/exit_code")
    if [[ "$timing_source" == wall ]]; then
      sample=$(perl -ne '
        if (/A53_WALL:\s*([0-9]+(?:\.[0-9]+)?)/) { $last = $1; }
        END { printf "%.6f", $last if defined $last }
      ' "$case_dir/stderr")
    else
      sample=$(perl -ne '
        if (/TOTAL:\s*(\d+)H-(\d+)M-(\d+)S-(\d+)us/) {
          $last = $1 * 3600 + $2 * 60 + $3 + $4 / 1000000;
        }
        END { printf "%.6f", $last if defined $last }
      ' "$case_dir/stderr")
    fi
    if [[ -z "$sample" ]]; then sample=0; fi
    printf '%s\n' "$sample" >>"$samples"
    if [[ "$return_code" -ne 0 ]]; then break; fi
  done

  run_seconds=$(sort -n "$samples" | head -1)
  actual="$case_dir/actual"
  cp "$case_dir/stdout" "$actual"
  if [[ -s "$actual" ]]; then
    last_byte=$(tail -c 1 "$actual" | od -An -tuC | tr -d '[:space:]')
    if [[ "$last_byte" != "10" ]]; then printf '\n' >>"$actual"; fi
  fi
  printf '%d\n' "$return_code" >>"$actual"
  output_match=false
  status=AC
  if [[ -f "$expected" ]] && cmp -s "$expected" "$actual"; then
    output_match=true
  elif [[ -f "$expected" ]] && diff -q \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$expected") \
      <(perl -0777 -pe 's/[ \t\r\n]+\z//' "$actual") >/dev/null; then
    output_match=true
  else
    status=WRONG_OUTPUT
  fi
  if [[ "$return_code" -ne 0 ]]; then status=RUNTIME_FAIL; fi
  if [[ "$status" != AC ]]; then failed=$((failed + 1)); fi
  printf '%s,%s,%s,%d,%s,%d\n' "$name" "$status" "$run_seconds" \
    "$return_code" "$output_match" "$repetitions" >>"$result_csv"
  printf '%-24s %-12s %10ss\n' "$name" "$status" "$run_seconds"
done

echo "results=$result_csv"
echo "failed=$failed"
[[ $failed -eq 0 ]]
