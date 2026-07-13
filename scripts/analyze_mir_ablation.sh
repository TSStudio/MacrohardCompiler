#!/usr/bin/env bash

set -euo pipefail

if [[ $# -lt 1 || $# -gt 3 ]]; then
  echo "usage: $0 DETAIL_CSV [SUMMARY_CSV] [CASE_CSV]" >&2
  exit 2
fi

detail_csv=$1
summary_csv=${2:-${detail_csv%.csv}_min_summary.csv}
case_csv=${3:-${detail_csv%.csv}_min_cases.csv}
min_baseline_seconds=${MIN_BASELINE_SECONDS:-0}

if [[ ! -f "$detail_csv" ]]; then
  echo "error: detail CSV does not exist: $detail_csv" >&2
  exit 2
fi

mkdir -p "$(dirname "$summary_csv")" "$(dirname "$case_csv")"

awk -F, -v summary="$summary_csv" -v cases="$case_csv" \
  -v threshold="$min_baseline_seconds" '
  function minimum_run(    i, value, result) {
    result = -1
    for (i = first_run; i <= last_run; ++i) {
      value = $(i) + 0
      if (result < 0 || value < result) result = value
    }
    return result
  }

  NR == 1 {
    for (i = 1; i <= NF; ++i) {
      if ($i ~ /^run[0-9]+_seconds$/) {
        if (!first_run) first_run = i
        last_run = i
      }
    }
    if (!first_run) {
      print "error: no runN_seconds columns found" > "/dev/stderr"
      exit 2
    }
    next
  }

  $1 == "baseline" && $4 == "AC" && $NF == "true" {
    value = minimum_run()
    if (value >= 0) baseline[$3] = value
    next
  }

  $1 != "baseline" {
    pass = $2
    seen[pass]++
    if ($4 != "AC" || $NF != "true") {
      failed[pass]++
      next
    }
    value = minimum_run()
    if (!(($3) in baseline) || value <= 0 || baseline[$3] <= 0 || baseline[$3] < threshold) next
    ratio = value / baseline[$3]
    count[pass]++
    log_sum[pass] += log(ratio)
    arithmetic_sum[pass] += ratio
    if (!(pass in worst) || ratio < worst[pass]) worst[pass] = ratio
    if (!(pass in best) || ratio > best[pass]) best[pass] = ratio
    case_line[++case_count] = pass "," $3 "," baseline[$3] "," value "," ratio
  }

  END {
    print "disabled_pass,total_cases,comparable_cases,failed_cases,geometric_pass_benefit,arithmetic_pass_benefit,min_case_ratio,max_case_ratio" > summary
    for (pass in seen) {
      geometric = count[pass] ? exp(log_sum[pass] / count[pass]) : 0
      arithmetic = count[pass] ? arithmetic_sum[pass] / count[pass] : 0
      printf "%s,%d,%d,%d,%.6f,%.6f,%.6f,%.6f\n", pass, seen[pass], count[pass], failed[pass] + 0, geometric, arithmetic, worst[pass] + 0, best[pass] + 0 >> summary
    }
    print "disabled_pass,case,baseline_min_seconds,disabled_min_seconds,pass_benefit" > cases
    for (i = 1; i <= case_count; ++i) print case_line[i] >> cases
  }
' "$detail_csv"

{
  IFS= read -r header
  printf '%s\n' "$header"
  sort
} <"$summary_csv" >"$summary_csv.tmp"
mv "$summary_csv.tmp" "$summary_csv"

{
  IFS= read -r header
  printf '%s\n' "$header"
  sort -t, -k1,1 -k5,5nr
} <"$case_csv" >"$case_csv.tmp"
mv "$case_csv.tmp" "$case_csv"

echo "summary=$summary_csv"
echo "cases=$case_csv"
echo "minimum_baseline_seconds=$min_baseline_seconds"
echo "pass_benefit > 1 means disabling the pass made programs slower"
