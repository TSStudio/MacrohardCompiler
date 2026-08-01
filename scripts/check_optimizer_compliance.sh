#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$root_dir"

optimizer_files=(
  src/mir/mir_pass*.cpp
  src/cfg/cfg_opt*.cpp
  src/machine/instruction_selection.cpp
  src/machine/instruction_selector_*.cpp
  src/machine/machine_opt*.cpp
  src/machine/register_allocation.cpp
  src/backend/aarch64/*.cpp
)

status=0

reject() {
  local description=$1
  local pattern=$2
  local matches
  matches=$(rg -n -i "$pattern" "${optimizer_files[@]}" || true)
  if [[ -n "$matches" ]]; then
    printf 'compliance error: %s\n%s\n' "$description" "$matches" >&2
    status=1
  fi
}

reject 'optimizer references source/test paths or test data files' \
  'cases/|performance/|functional/|[.]sy([^a-zA-Z_]|$)|[.](in|out)([^a-zA-Z_]|$)'
reject 'optimizer contains a public benchmark identifier' \
  'knapsack|huffman|many_mat_cal|matmul|conv2d|transpose|shuffle|(^|[^a-z])fft([^a-z]|$)|(^|[^a-z])crc[0-9]*([^a-z]|$)|(^|[^a-z])crypto([^a-z]|$)|01_mm|03_sort|h-[0-9]'
reject 'optimizer reintroduces the retired narrow even-run matcher' \
  'collapse-even-runs|collapseEvenTailBackedge|matchHalvingAssignment|collapsed_even_run'
reject 'optimizer reintroduces a retired whole-algorithm matcher' \
  'affine-recurrence-summary|append-only-aggregate|closed-hash-range-widen|sparse-affine-array-demand|observable-storage-contract|terminal-matrix-aggregate'

source_path_references=$(rg -n -i 'source_?path' "${optimizer_files[@]}" || true)
unexpected_source_path_references=$(printf '%s\n' "$source_path_references" | \
  rg -v 'result[.]sourcePath = cfg[.]sourcePath' || true)
if [[ -n "$unexpected_source_path_references" ]]; then
  printf 'compliance error: optimizer reads the source path\n%s\n' \
    "$unexpected_source_path_references" >&2
  status=1
fi

# The source-level name `main` is used only as the language entry-point ABI exclusion for
# inlining. Any additional literal function-name comparison in optimization code requires
# an explicit review and an ABI justification here.
name_comparisons=$(rg -n '(function|fn)[.]name[[:space:]]*[!=]=[[:space:]]*"' \
  "${optimizer_files[@]}" || true)
unexpected_name_comparisons=$(printf '%s\n' "$name_comparisons" | \
  rg -v 'function[.]name != "main"' || true)
if [[ -n "$unexpected_name_comparisons" ]]; then
  printf 'compliance error: literal source function-name comparison\n%s\n' \
    "$unexpected_name_comparisons" >&2
  status=1
fi

fixed_statement_shape_fingerprints=$(rg -n \
  'statements[.]size[(][)][[:space:]]*[!=]=|statements\[[0-9]+\]' \
  src/mir/mir_pass_row_recurrence_interchange.cpp \
  src/mir/mir_pass_recurrence.cpp \
  src/mir/mir_pass_partition_rows.cpp \
  src/mir/mir_pass_persistent_parallel.cpp \
  src/mir/mir_pass_parallel_rows.cpp \
  src/mir/mir_pass_vector_rows.cpp \
  src/mir/mir_pass_axis_swap.cpp \
  src/mir/mir_pass_affine_summary.cpp \
  src/mir/mir_pass_aggregate_deforest.cpp \
  src/mir/mir_pass_hash_widen.cpp \
  src/mir/mir_pass_sparse_array_proof.cpp \
  src/mir/mir_pass_sparse_array_transform.cpp || true)
if [[ -n "$fixed_statement_shape_fingerprints" ]]; then
  printf '%s\n%s\n' \
    'compliance error: semantic loop optimization uses a fixed statement shape' \
    "$fixed_statement_shape_fingerprints" >&2
  status=1
fi

raw_body_shape_fingerprints=$(rg -n \
  '(body|thenStmt|elseStmt)(->|[.])statements([.]size[(][)]|\[[0-9]+\])' \
  src/mir/mir_pass_vector_basic.cpp \
  src/mir/mir_pass_vector_copy.cpp \
  src/mir/mir_pass_loop_canon.cpp \
  src/mir/mir_pass_stage_recurrence_cache.cpp || true)
if [[ -n "$raw_body_shape_fingerprints" ]]; then
  printf '%s\n%s\n' \
    'compliance error: vector/guard matcher depends on raw MIR child positions' \
    "$raw_body_shape_fingerprints" >&2
  status=1
fi

if ! rg -q 'proveStableReadIdempotentCacheEffect\(module, function\)' \
  src/mir/mir_pass_pure_call.cpp; then
  printf '%s\n' \
    'compliance error: compiler cache effects need a structural pure-call proof' >&2
  status=1
fi
if ! rg -q 'single-word-idempotent-encoded' \
  src/mir/mir_pass_affine_summary.cpp src/mir/mir_pass_pure_call.cpp; then
  printf '%s\n' \
    'compliance error: idempotent cache must bind its single-word publication contract' >&2
  status=1
fi
if ! rg -q 'affine_state_cache_storage' \
  src/mir/mir_pass_affine_summary.cpp src/mir/mir_pass_pure_call.cpp; then
  printf '%s\n' \
    'compliance error: affine state cache proof must bind its private object' >&2
  status=1
fi

if [[ $status -eq 0 ]]; then
  echo 'optimizer compliance static audit: passed'
fi
exit "$status"
