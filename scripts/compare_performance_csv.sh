#!/usr/bin/env bash

set -u

if [[ $# -lt 2 || $# -gt 3 ]]; then
  echo "usage: $0 before.csv after.csv [comparison.csv]" >&2
  exit 2
fi

comparison=${3:-}
before_metric=${BEFORE_METRIC:-run_seconds}
after_metric=${AFTER_METRIC:-run_seconds}
if [[ -n "$comparison" ]]; then
  mkdir -p "$(dirname "$comparison")"
fi

awk -F, -v output="$comparison" \
    -v before_metric="$before_metric" -v after_metric="$after_metric" '
  function accepted(status) {
    return status == "AC" || status == "passed" || status == "normalized"
  }
  function normalized_case(name) {
    sub(/^(performance|functional|h_functional)\//, "", name)
    return name
  }
  function find_columns(metric,    i) {
    status_column = 0
    metric_column = 0
    case_column = 0
    for (i = 1; i <= NF; i++) {
      if ($i == "status" || $i == "result") status_column = i
      if ($i == metric) metric_column = i
      if ($i == "case") case_column = i
    }
    if (status_column == 0 || metric_column == 0 || case_column == 0) {
      printf "missing case, status, or %s column\n", metric > "/dev/stderr"
      exit 2
    }
  }
  BEGIN {
    if (output != "") print "case,before_seconds,after_seconds,speedup" > output
  }
  NR == FNR {
    if (FNR == 1) {
      find_columns(before_metric)
      before_status_column = status_column
      before_metric_column = metric_column
      before_case_column = case_column
      next
    }
    case_name = normalized_case($(before_case_column))
    if (accepted($(before_status_column)) && $(before_metric_column) > 0) {
      before[case_name] = $(before_metric_column)
    }
    next
  }
  FNR == 1 {
    find_columns(after_metric)
    after_status_column = status_column
    after_metric_column = metric_column
    after_case_column = case_column
    next
  }
  {
    case_name = normalized_case($(after_case_column))
  }
  accepted($(after_status_column)) && $(after_metric_column) > 0 && (case_name in before) {
    ratio = before[case_name] / $(after_metric_column)
    count++
    log_sum += log(ratio)
    if (output != "") {
      printf "%s,%s,%s,%.6g\n", case_name, before[case_name], \
          $(after_metric_column), ratio > output
    }
    if (ratio < 0.95) {
      regressions++
      printf "REGRESSION %-28s before=%8.3f after=%8.3f speedup=%6.3fx\n", \
          case_name, before[case_name], $(after_metric_column), ratio
    }
  }
  END {
    if (count == 0) exit 2
    printf "compared=%d regressions=%d geometric_speedup=%.4fx before_metric=%s after_metric=%s\n", \
        count, regressions, exp(log_sum / count), before_metric, after_metric
  }
' "$1" "$2"
