#!/usr/bin/env bash

set -u

if [[ $# -lt 2 || $# -gt 3 ]]; then
  echo "usage: $0 before.csv after.csv [comparison.csv]" >&2
  exit 2
fi

comparison=${3:-}
if [[ -n "$comparison" ]]; then
  mkdir -p "$(dirname "$comparison")"
fi

awk -F, -v output="$comparison" '
  BEGIN {
    if (output != "") print "case,before_seconds,after_seconds,speedup" > output
  }
  NR == FNR {
    if (FNR > 1 && $2 == "AC" && $4 > 0) before[$1] = $4
    next
  }
  FNR == 1 { next }
  $2 == "AC" && $4 > 0 && ($1 in before) {
    ratio = before[$1] / $4
    count++
    log_sum += log(ratio)
    if (output != "") printf "%s,%s,%s,%.6g\n", $1, before[$1], $4, ratio > output
    if (ratio < 0.95) {
      regressions++
      printf "REGRESSION %-28s before=%8.3f after=%8.3f speedup=%6.3fx\n", $1, before[$1], $4, ratio
    }
  }
  END {
    if (count == 0) exit 2
    printf "compared=%d regressions=%d geometric_speedup=%.4fx\n", count, regressions, exp(log_sum / count)
  }
' "$1" "$2"
