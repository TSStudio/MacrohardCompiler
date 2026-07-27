#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler="$root_dir/build/compiler"
mir_dir="$root_dir/build/optimizer-compliance-mir"

TEST_SUITES=optimizer_compliance COMPILER_OPT_LEVEL=1 RUN_TIMEOUT=${RUN_TIMEOUT:-10} \
  RUN_JOBS=1 "$root_dir/scripts/run_apple_asm_tests.sh"
status=$?

mkdir -p "$mir_dir"
check_proof() {
  local source=$1
  local output=$2
  local proof=$3
  if ! "$compiler" --emit-mir -O1 "$source" -o "$output"; then
    echo "FAIL MIR generation: $source" >&2
    status=1
  elif ! rg -q "$proof" "$output"; then
    echo "FAIL expected proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_absent() {
  local source=$1
  local output=$2
  local proof=$3
  if ! "$compiler" --emit-mir -O1 "$source" -o "$output"; then
    echo "FAIL MIR generation: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_opt_in() {
  local source=$1
  local output=$2
  local pass=$3
  local proof=$4
  if ! "$compiler" --emit-mir -O1 --mir-opt="$pass" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-opt=$pass: $source" >&2
    status=1
  elif ! rg -q "$proof" "$output"; then
    echo "FAIL expected opt-in proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_absent_opt_in() {
  local source=$1
  local output=$2
  local pass=$3
  local proof=$4
  if ! "$compiler" --emit-mir -O1 --mir-opt="$pass" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-opt=$pass: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected opt-in proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_llvm_absent() {
  local source=$1
  local output=$2
  local forbidden=$3
  if ! "$compiler" --emit-llvm -O1 "$source" -o "$output"; then
    echo "FAIL LLVM generation: $source" >&2
    status=1
  elif rg -q "$forbidden" "$output"; then
    echo "FAIL forbidden optimized LLVM pattern '$forbidden': $source" >&2
    status=1
  fi
}

check_asm_absent() {
  local source=$1
  local output=$2
  local forbidden=$3
  if ! "$compiler" -S -O1 "$source" -o "$output"; then
    echo "FAIL A53 assembly generation: $source" >&2
    status=1
  elif rg -q "$forbidden" "$output"; then
    echo "FAIL forbidden optimized assembly pattern '$forbidden': $source" >&2
    status=1
  fi
}

check_asm_present() {
  local source=$1
  local output=$2
  local required=$3
  if ! "$compiler" -S -O1 "$source" -o "$output"; then
    echo "FAIL A53 assembly generation: $source" >&2
    status=1
  elif ! rg -q "$required" "$output"; then
    echo "FAIL expected optimized assembly pattern '$required': $source" >&2
    status=1
  fi
}

check_proof "$root_dir/cases/optimizer_compliance/general_bitwise.sy" \
  "$mir_dir/general_bitwise.mir.xml" 'bitwise_idiom_proof='
check_proof "$root_dir/cases/optimizer_compliance/bitwise_truth_table.sy" \
  "$mir_dir/bitwise_truth_table.mir.xml" \
  'predicate_proof="complete_two_bit_truth_table"'
check_proof_absent "$root_dir/cases/optimizer_compliance/bitwise_reject.sy" \
  "$mir_dir/bitwise_reject.mir.xml" 'bitwise_idiom_proof='
check_proof "$root_dir/cases/optimizer_compliance/general_modmul.sy" \
  "$mir_dir/general_modmul.mir.xml" 'modular_multiply_proof='
check_proof "$root_dir/cases/optimizer_compliance/modular_multiply_generalized.sy" \
  "$mir_dir/modular_multiply_generalized.mir.xml" \
  'modular_multiply_proof="binary_iterative_state_transition'
check_proof "$root_dir/cases/optimizer_compliance/modular_multiply_generalized.sy" \
  "$mir_dir/modular_multiply_generalized.mir.xml" \
  'modular_multiply_proof="binary_recursive_state_transition'
check_proof_absent "$root_dir/cases/optimizer_compliance/modular_multiply_reject.sy" \
  "$mir_dir/modular_multiply_reject.mir.xml" 'modular_multiply_proof='
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_generalized.sy" \
  "$mir_dir/arithmetic_recurrence_generalized.mir.xml" \
  'arithmetic_recurrence_kind="gcd-reduction"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_generalized.sy" \
  "$mir_dir/arithmetic_recurrence_generalized.mir.xml" \
  'arithmetic_recurrence_kind="modular-exponentiation"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_generalized.sy" \
  "$mir_dir/arithmetic_recurrence_generalized.mir.xml" \
  'arithmetic_recurrence_kind="checksum-reduction"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_generalized.sy" \
  "$mir_dir/arithmetic_recurrence_generalized.mir.xml" \
  'arithmetic_recurrence_kind="polynomial-rolling-hash"'
check_proof_absent "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_reject.sy" \
  "$mir_dir/arithmetic_recurrence_reject.mir.xml" \
  'arithmetic_recurrence_kind='
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  'arithmetic_recurrence_kind="power-of-two-division"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  '<ArithmeticRecurrence'
check_proof_absent "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  'RepeatedDivRemPow2'
check_proof_absent "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division_reject.sy" \
  "$mir_dir/arithmetic_recurrence_division_reject.mir.xml" \
  'recurrence_closed_form="signed-divide-power-of-two"'
check_llvm_absent "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.ll" \
  '__macrohard.repeat.divrem.pow2'
check_proof "$root_dir/cases/optimizer_compliance/loop_guard_clamp_bidirectional.sy" \
  "$mir_dir/loop_guard_clamp_bidirectional.mir.xml" \
  'guard_clamp_direction="lower"'
check_proof "$root_dir/cases/optimizer_compliance/loop_guard_clamp_bidirectional.sy" \
  "$mir_dir/loop_guard_clamp_bidirectional.mir.xml" \
  'guard_clamp_direction="upper"'
check_proof "$root_dir/cases/optimizer_compliance/loop_guard_clamp_bidirectional.sy" \
  "$mir_dir/loop_guard_clamp_bidirectional.mir.xml" \
  'loop_guard_clamp_restore='
check_proof_absent "$root_dir/cases/optimizer_compliance/loop_guard_clamp_reject.sy" \
  "$mir_dir/loop_guard_clamp_reject.mir.xml" \
  'guard_clamped="true"'
check_proof "$root_dir/cases/optimizer_compliance/constant_global_modular_product.sy" \
  "$mir_dir/constant_global_modular_product.mir.xml" 'modular_multiply_proof='
check_asm_absent "$root_dir/cases/optimizer_compliance/constant_global_modular_product.sy" \
  "$mir_dir/constant_global_modular_product.s" 'sdiv x'
check_proof "$root_dir/cases/optimizer_compliance/memo_invocation_scope.sy" \
  "$mir_dir/memo_invocation_scope.mir.xml" \
  'memo_cache_scope="dynamic_outermost_invocation"'
check_proof "$root_dir/cases/optimizer_compliance/affine_recurrence_summary.sy" \
  "$mir_dir/affine_recurrence_summary.mir.xml" \
  'affine_summary="iterative-path-compression-v1"'
check_proof "$root_dir/cases/optimizer_compliance/observable_storage_contract.sy" \
  "$mir_dir/observable_storage_contract.mir.xml" \
  'observable_storage_contract="constant-init-lexicographic-ring"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/observable_storage_contract_reject.sy" \
  "$mir_dir/observable_storage_contract_reject.mir.xml" \
  'observable_storage_contract='
check_proof "$root_dir/cases/optimizer_compliance/affine_recurrence_summary.sy" \
  "$mir_dir/affine_recurrence_summary.mir.xml" \
  'affine_summary_publication="single-word-release-encoded"'
check_proof "$root_dir/cases/optimizer_compliance/affine_recurrence_summary.sy" \
  "$mir_dir/affine_recurrence_summary.mir.xml" \
  'affine_summary_global_keys="write-once-before-calls"'
check_asm_present "$root_dir/cases/optimizer_compliance/affine_recurrence_summary.sy" \
  "$mir_dir/affine_recurrence_summary.s" \
  'ldar|stlr'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/affine_recurrence_summary_reject.sy" \
  "$mir_dir/affine_recurrence_summary_reject.mir.xml" \
  'affine_summary="iterative-path-compression-v1"'
check_proof "$root_dir/cases/optimizer_compliance/general_modular_reduction.sy" \
  "$mir_dir/general_modular_reduction.mir.xml" \
  'parallel_version="nonnegative_modular_reduction"'
check_proof "$root_dir/cases/optimizer_compliance/general_modular_reduction.sy" \
  "$mir_dir/general_modular_reduction.mir.xml" \
  'modular_reduction_guard="runtime_range"'
check_proof "$root_dir/cases/optimizer_compliance/exact_divisibility.sy" \
  "$mir_dir/exact_divisibility.mir.xml" \
  'exact_power_of_two_division="true"'
check_proof "$root_dir/cases/optimizer_compliance/guarded_recurrence_batching_basic.sy" \
  "$mir_dir/guarded_recurrence_batching_basic.mir.xml" \
  'recurrence_batch="guarded-exact-shift-affine-v1"'
check_proof "$root_dir/cases/optimizer_compliance/guarded_recurrence_batching.sy" \
  "$mir_dir/guarded_recurrence_batching.mir.xml" \
  'recurrence_fact_divisor="8"'
check_proof "$root_dir/cases/optimizer_compliance/guarded_recurrence_batching.sy" \
  "$mir_dir/guarded_recurrence_batching.mir.xml" \
  'recurrence_fact_affine_state_count="2"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/guarded_recurrence_batching_reject.sy" \
  "$mir_dir/guarded_recurrence_batching_reject.mir.xml" \
  'recurrence_batch="guarded-exact-shift-affine-v1"'
check_proof "$root_dir/cases/optimizer_compliance/pure_call_cse.sy" \
  "$mir_dir/pure_call_cse.mir.xml" \
  'pure_call_cse="closed_world_scalar_inputs"'
check_proof "$root_dir/cases/optimizer_compliance/pure_call_cse_read_snapshot.sy" \
  "$mir_dir/pure_call_cse_read_snapshot.mir.xml" \
  'pure_call_cse="same_statement_read_snapshot"'
check_proof "$root_dir/cases/optimizer_compliance/pure_call_cse_memory_only.sy" \
  "$mir_dir/pure_call_cse_memory_only.mir.xml" \
  'pure_call_cse="closed_world_scalar_inputs"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/pure_call_cse_scalar_clobber_reject.sy" \
  "$mir_dir/pure_call_cse_scalar_clobber_reject.mir.xml" \
  'pure_call_cse="closed_world_scalar_inputs"'
check_proof "$root_dir/cases/optimizer_compliance/axis_swapped_shadow_deep.sy" \
  "$mir_dir/axis_swapped_shadow_deep.mir.xml" \
  'axis_swapped_shadow="deep-single-strided-reduction"'
check_proof "$root_dir/cases/optimizer_compliance/axis_swapped_shadow_deep.sy" \
  "$mir_dir/axis_swapped_shadow_deep.mir.xml" \
  'axis_swapped_shadow="row-update-final-sync"'
check_proof "$root_dir/cases/optimizer_compliance/dead_global_store.sy" \
  "$mir_dir/dead_global_store.mir.xml" \
  'dead_global_store_count="1"'
check_proof_absent "$root_dir/cases/optimizer_compliance/dead_global_store.sy" \
  "$mir_dir/dead_global_store.mir.xml" \
  'name="discarded"'
check_proof_absent "$root_dir/cases/optimizer_compliance/dead_global_store_reject.sy" \
  "$mir_dir/dead_global_store_reject.mir.xml" \
  'dead_global_store_count='
check_proof "$root_dir/cases/optimizer_compliance/ordered_recurrence_unroll.sy" \
  "$mir_dir/ordered_recurrence_unroll.mir.xml" \
  'partial_unroll="2-ordered-recurrence-main-tail"'
check_proof "$root_dir/cases/optimizer_compliance/unroll_jam_generalized.sy" \
  "$mir_dir/unroll_jam_generalized.mir.xml" \
  'unroll_jam_proof="semantic-roles-affine-disjoint-v2"'
check_proof_absent "$root_dir/cases/optimizer_compliance/unroll_jam_reject.sy" \
  "$mir_dir/unroll_jam_reject.mir.xml" \
  'unroll_jam_proof='
check_proof "$root_dir/cases/optimizer_compliance/row_recurrence_interchange.sy" \
  "$mir_dir/row_recurrence_interchange.mir.xml" \
  'row_recurrence_interchange="affine-row-partition-closed-world-v2"'
check_proof "$root_dir/cases/optimizer_compliance/row_recurrence_interchange.sy" \
  "$mir_dir/row_recurrence_interchange.mir.xml" \
  'alias_guard="proven-noalias"'
check_proof "$root_dir/cases/optimizer_compliance/row_recurrence_interchange_generalized.sy" \
  "$mir_dir/row_recurrence_interchange_generalized.mir.xml" \
  'row_recurrence_interchange="affine-row-partition-closed-world-v2"'
check_proof_absent "$root_dir/cases/optimizer_compliance/row_recurrence_interchange_reject.sy" \
  "$mir_dir/row_recurrence_interchange_reject.mir.xml" \
  'row_recurrence_interchange="affine-row-partition-closed-world-v2"'
check_proof "$root_dir/cases/optimizer_compliance/row_update_interchange.sy" \
  "$mir_dir/row_update_interchange.mir.xml" \
  'row_update_interchange="k_outer"'
check_proof "$root_dir/cases/optimizer_compliance/annihilator_recurrence.sy" \
  "$mir_dir/annihilator_recurrence.mir.xml" \
  'annihilator_recurrence_skip="true"'
check_proof "$root_dir/cases/optimizer_compliance/fixed_point_loop.sy" \
  "$mir_dir/fixed_point_loop.mir.xml" \
  'fixed_point_collapsed="runtime"'
check_proof "$root_dir/cases/optimizer_compliance/fixed_point_loop.sy" \
  "$mir_dir/fixed_point_loop.mir.xml" \
  'fixed_point_collapsed="static"'
check_proof "$root_dir/cases/optimizer_compliance/transpose_conditional_dot.sy" \
  "$mir_dir/transpose_conditional_dot.mir.xml" \
  'axis_swap_relation="proven_complete_no_intervening_write"'
check_proof \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_generalized.sy" \
  "$mir_dir/sparse_affine_array_demand_generalized.mir.xml" \
  'sparse_array_demand="versioned"'
check_proof \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_generalized.sy" \
  "$mir_dir/sparse_affine_array_demand_generalized.mir.xml" \
  'sparse_affine_resolver="mixed_radix_copy"'
check_proof \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_generalized.sy" \
  "$mir_dir/sparse_affine_array_demand_generalized.mir.xml" \
  'sparse_array_validation="mixed_radix_no_overflow"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_reject.sy" \
  "$mir_dir/sparse_affine_array_demand_reject.mir.xml" \
  'sparse_array_demand="versioned"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/terminal_matrix_aggregate.sy" \
  "$mir_dir/terminal_matrix_aggregate.mir.xml" \
  "terminal-matrix-aggregate" \
  'terminal_matrix_aggregate="broadcast-axis-negation-sum-to-row-min"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/terminal_matrix_aggregate.sy" \
  "$mir_dir/terminal_matrix_aggregate.mir.xml" \
  "terminal-matrix-aggregate" \
  'mode="conditional-dot-row-min-i32"'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/terminal_matrix_aggregate_reject.sy" \
  "$mir_dir/terminal_matrix_aggregate_reject.mir.xml" \
  "terminal-matrix-aggregate" \
  'terminal_matrix_aggregate='
check_proof \
  "$root_dir/cases/optimizer_compliance/closed_hash_range_generalized.sy" \
  "$mir_dir/closed_hash_range_generalized.mir.xml" \
  'closed_hash_range="2048"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/closed_hash_range_reject.sy" \
  "$mir_dir/closed_hash_range_reject.mir.xml" \
  'closed_hash_range='
check_proof "$root_dir/cases/optimizer_compliance/local_array_init.sy" \
  "$mir_dir/local_array_init.mir.xml" \
  'dead_zero_initializer="complete_write_before_read"'
check_proof "$root_dir/cases/optimizer_compliance/local_array_init.sy" \
  "$mir_dir/local_array_init.mir.xml" \
  'initializer_sunk="after_terminating_guard"'
check_proof \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'partitioned_parallel_fusion="partition-independent-v1"'
check_proof \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'parallel_persistent="partition-independent-v1"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  "partitioned-row-recurrence-block" \
  'partitioned_row_recurrence_block="four-row-delta-correction-v1"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  "partitioned-row-recurrence-block" \
  'partitioned_row_block_guard="column-count-multiple-of-four"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/row_recurrence_interchange_reject.sy" \
  "$mir_dir/partitioned_parallel_fusion_reject.mir.xml" \
  'partitioned_parallel_fusion='
check_llvm_absent "$root_dir/cases/optimizer_compliance/constant_argument_region_inline.sy" \
  "$mir_dir/constant_argument_region_inline.ll" \
  'call i32 @advance_window'

exit "$status"
