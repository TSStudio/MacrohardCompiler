#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
functional_timeout=${FUNCTIONAL_TIMEOUT:-20}
performance_timeout=${PERFORMANCE_TIMEOUT:-30}
functional_jobs=${FUNCTIONAL_JOBS:-4}
performance_report=${FULL_TEST_REPORT:-"$root_dir/docs/performance/local/latest_full_test.csv"}

echo '=== optimizer compliance audit ==='
"$root_dir/scripts/check_optimizer_compliance.sh"
compliance_status=$?

echo
echo '=== O1 optimizer compliance correctness ==='
RUN_TIMEOUT="$functional_timeout" "$root_dir/scripts/run_optimizer_compliance_tests.sh"
optimizer_status=$?

echo
echo '=== O0 functional correctness ==='
TEST_SUITES="functional h_functional" COMPILER_OPT_LEVEL=0 \
  RUN_TIMEOUT="$functional_timeout" RUN_JOBS="$functional_jobs" \
  "$root_dir/scripts/run_apple_asm_tests.sh"
functional_status=$?

echo
echo '=== O1 performance correctness and timing ==='
TEST_SUITES="performance" COMPILER_OPT_LEVEL=1 \
  RUN_TIMEOUT="$performance_timeout" RUN_JOBS=1 TEST_REPORT_CSV="$performance_report" \
  "$root_dir/scripts/run_apple_asm_tests.sh"
performance_status=$?

echo
printf 'full-test status: compliance=%d optimizer-O1=%d functional-O0=%d performance-O1=%d\n' \
  "$compliance_status" "$optimizer_status" "$functional_status" "$performance_status"
echo "performance-report=$performance_report"

[[ $compliance_status -eq 0 && $optimizer_status -eq 0 && \
   $functional_status -eq 0 && $performance_status -eq 0 ]]
