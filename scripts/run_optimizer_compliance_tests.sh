#!/usr/bin/env bash

set -u

root_dir=$(cd "$(dirname "$0")/.." && pwd)
compiler="$root_dir/build/compiler"
mir_dir="$root_dir/build/optimizer-compliance-mir"
full_strength_opts='const-fold,const-prop,algebraic-simplify,cf-simplify,dce,inline-simple,pure-call-cse,pure-call-licm,licm-lite,loop-unroll,partial-unroll'

TEST_SUITES=optimizer_compliance COMPILER_OPT_LEVEL=1 RUN_TIMEOUT=${RUN_TIMEOUT:-10} \
  RUN_JOBS=1 "$root_dir/scripts/run_apple_asm_tests.sh"
status=$?

mkdir -p "$mir_dir"
check_proof() {
  local source=$1
  local output=$2
  local proof=$3
  if ! "$compiler" --emit-mir -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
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
  if ! "$compiler" --emit-mir -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
    echo "FAIL MIR generation: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_with_disable() {
  local source=$1
  local output=$2
  local disabled=$3
  local proof=$4
  if ! "$compiler" --emit-mir -O1 --mir-opt="$full_strength_opts" \
      --mir-disable="$disabled" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-disable=$disabled: $source" >&2
    status=1
  elif ! rg -q "$proof" "$output"; then
    echo "FAIL expected proof metadata '$proof' with disabled '$disabled': $source" >&2
    status=1
  fi
}

check_proof_absent_with_disable() {
  local source=$1
  local output=$2
  local disabled=$3
  local proof=$4
  if ! "$compiler" --emit-mir -O1 --mir-opt="$full_strength_opts" \
      --mir-disable="$disabled" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-disable=$disabled: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected proof metadata '$proof' with disabled '$disabled': $source" >&2
    status=1
  fi
}

check_proof_opt_in() {
  local source=$1
  local output=$2
  local pass=$3
  local proof=$4
  if ! "$compiler" --emit-mir -O1 \
      --mir-opt="$full_strength_opts,$pass" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-opt=$pass: $source" >&2
    status=1
  elif ! rg -q "$proof" "$output"; then
    echo "FAIL expected opt-in proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_opt_in_with_disable() {
  local source=$1
  local output=$2
  local pass=$3
  local disabled=$4
  local proof=$5
  if ! "$compiler" --emit-mir -O1 \
      --mir-opt="$full_strength_opts,$pass" --mir-disable="$disabled" \
      "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-opt=$pass and --mir-disable=$disabled: $source" >&2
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
  if ! "$compiler" --emit-mir -O1 \
      --mir-opt="$full_strength_opts,$pass" "$source" -o "$output"; then
    echo "FAIL MIR generation with --mir-opt=$pass: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected opt-in proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_pipeline() {
  local source=$1
  local output=$2
  local pipeline=$3
  local proof=$4
  if ! "$compiler" --emit-mir --mir-pipeline="$pipeline" "$source" \
      -o "$output"; then
    echo "FAIL MIR generation with --mir-pipeline=$pipeline: $source" >&2
    status=1
  elif ! rg -q "$proof" "$output"; then
    echo "FAIL expected pipeline proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof_absent_pipeline() {
  local source=$1
  local output=$2
  local pipeline=$3
  local proof=$4
  if ! "$compiler" --emit-mir --mir-pipeline="$pipeline" "$source" \
      -o "$output"; then
    echo "FAIL MIR generation with --mir-pipeline=$pipeline: $source" >&2
    status=1
  elif rg -q "$proof" "$output"; then
    echo "FAIL unexpected pipeline proof metadata '$proof': $source" >&2
    status=1
  fi
}

check_proof "$root_dir/cases/optimizer_compliance/interval_wavefront_generalized.sy" \
  "$mir_dir/interval_wavefront_generalized.mir.xml" \
  'interval_wavefront="contained-subinterval-tiled"'
check_proof "$root_dir/cases/optimizer_compliance/interval_wavefront_initializer_list.sy" \
  "$mir_dir/interval_wavefront_initializer_list.mir.xml" \
  'interval_wavefront="contained-subinterval-tiled"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/interval_wavefront_same_rank_reject.sy" \
  "$mir_dir/interval_wavefront_same_rank_reject.mir.xml" \
  'interval_wavefront="contained-subinterval-tiled"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/interval_wavefront_noncontained_reject.sy" \
  "$mir_dir/interval_wavefront_noncontained_reject.mir.xml" \
  'interval_wavefront="contained-subinterval-tiled"'

check_llvm_absent() {
  local source=$1
  local output=$2
  local forbidden=$3
  if ! "$compiler" --emit-llvm -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
    echo "FAIL LLVM generation: $source" >&2
    status=1
  elif rg -q "$forbidden" "$output"; then
    echo "FAIL forbidden optimized LLVM pattern '$forbidden': $source" >&2
    status=1
  fi
}

check_llvm_pattern_count() {
  local source=$1
  local output=$2
  local pattern=$3
  local expected=$4
  if ! "$compiler" --emit-llvm -O1 --mir-pipeline=const-fold "$source" \
      -o "$output"; then
    echo "FAIL LLVM generation: $source" >&2
    status=1
    return
  fi
  local actual
  actual=$(rg -c "$pattern" "$output" || true)
  if [[ "$actual" != "$expected" ]]; then
    echo "FAIL expected $expected LLVM matches for '$pattern', got $actual: $source" >&2
    status=1
  fi
}

check_asm_absent() {
  local source=$1
  local output=$2
  local forbidden=$3
  if ! "$compiler" -S -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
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
  if ! "$compiler" -S -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
    echo "FAIL A53 assembly generation: $source" >&2
    status=1
  elif ! rg -q "$required" "$output"; then
    echo "FAIL expected optimized assembly pattern '$required': $source" >&2
    status=1
  fi
}

check_cfg_instrumentation_barriers() {
  local source=$1
  local output=$2
  if ! "$compiler" --emit-cfg -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
    echo "FAIL CFG generation: $source" >&2
    status=1
    return
  fi
  local barrier_count
  barrier_count=$(rg -c 'instrumentation_barrier="true"' "$output" || true)
  if [[ "$barrier_count" != 2 ]]; then
    echo "FAIL expected two CFG instrumentation barriers, got $barrier_count: $source" >&2
    status=1
  fi
  if rg 'getint.*instrumentation_barrier|instrumentation_barrier.*getint' "$output"; then
    echo "FAIL ordinary getint call marked as an instrumentation barrier: $source" >&2
    status=1
  fi
}

check_asm_pattern_order() {
  local source=$1
  local output=$2
  local first=$3
  local second=$4
  local first_occurrence=${5:-1}
  if ! "$compiler" -S -O1 --mir-opt="$full_strength_opts" "$source" \
      -o "$output"; then
    echo "FAIL A53 assembly generation: $source" >&2
    status=1
    return
  fi
  local first_line second_line
  first_line=$(rg -n "$first" "$output" | sed -n "${first_occurrence}p" | cut -d: -f1)
  second_line=$(rg -n -m1 "$second" "$output" | cut -d: -f1)
  if [[ -z "$first_line" || -z "$second_line" || "$first_line" -ge "$second_line" ]]; then
    echo "FAIL expected '$first' before '$second': $source" >&2
    status=1
  fi
}

check_proof \
  "$root_dir/cases/optimizer_compliance/instrumentation_sink_boundary.sy" \
  "$mir_dir/instrumentation_sink_boundary.mir.xml" \
  'instrumentation_barrier="true"'
check_cfg_instrumentation_barriers \
  "$root_dir/cases/optimizer_compliance/instrumentation_sink_boundary.sy" \
  "$mir_dir/instrumentation_sink_boundary.cfg.xml"
check_cfg_instrumentation_barriers \
  "$root_dir/cases/optimizer_compliance/instrumentation_cse_boundary.sy" \
  "$mir_dir/instrumentation_cse_boundary.cfg.xml"
if [[ $(rg -c 'opcode="mul"' \
    "$mir_dir/instrumentation_cse_boundary.cfg.xml" || true) != 2 ]]; then
  echo "FAIL CSE crossed an instrumentation barrier" >&2
  status=1
fi
check_asm_pattern_order \
  "$root_dir/cases/optimizer_compliance/instrumentation_sink_boundary.sy" \
  "$mir_dir/instrumentation_sink_boundary.s" \
  '^[[:space:]]+mul[[:space:]]' 'bl _sysy_starttime'
check_asm_pattern_order \
  "$root_dir/cases/optimizer_compliance/ordinary_extcall_sink.sy" \
  "$mir_dir/ordinary_extcall_sink.s" \
  'bl getint' '^[[:space:]]+madd[[:space:]]' 2

check_proof "$root_dir/cases/optimizer_compliance/general_bitwise.sy" \
  "$mir_dir/general_bitwise.mir.xml" 'bitwise_idiom_proof='
check_proof "$root_dir/cases/optimizer_compliance/bitwise_truth_table.sy" \
  "$mir_dir/bitwise_truth_table.mir.xml" \
  'predicate_proof="complete_two_bit_truth_table"'
check_proof "$root_dir/cases/optimizer_compliance/bitwise_reject.sy" \
  "$mir_dir/bitwise_complement_generalized.mir.xml" \
  'bitwise_idiom_proof="exact_fixed_width_radix2_boolean_expression_predicate'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/bitwise_weight_order_reject.sy" \
  "$mir_dir/bitwise_weight_order_reject.mir.xml" 'bitwise_idiom_proof='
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
check_proof "$root_dir/cases/optimizer_compliance/modular_multiply_negative_domain.sy" \
  "$mir_dir/modular_multiply_negative_domain.mir.xml" \
  'modular_negative_multiplier_result="zero"'
check_proof "$root_dir/cases/optimizer_compliance/modular_inline_guard_origin.sy" \
  "$mir_dir/modular_inline_guard_origin.mir.xml" \
  'modular_fastpath_guard="multiplier_nonnegative"'
check_proof "$root_dir/cases/optimizer_compliance/modular_inline_guard_origin.sy" \
  "$mir_dir/modular_inline_guard_origin.mir.xml" \
  'modular_negative_domain="proved_zero_by_truncating_halving"'
check_proof "$root_dir/cases/optimizer_compliance/modular_inline_guard_origin.sy" \
  "$mir_dir/modular_inline_guard_origin.mir.xml" \
  'modular_fastpath_guard="combined_safety_checks"'
check_proof "$root_dir/cases/optimizer_compliance/modular_inline_guard_origin.sy" \
  "$mir_dir/modular_inline_guard_origin.mir.xml" \
  'modular_fastpath_inlined="true"'
check_proof "$root_dir/cases/optimizer_compliance/recursive_base_array_independent.sy" \
  "$mir_dir/recursive_base_array_independent.mir.xml" \
  'recursive_base_original="suffix_sum"'
check_proof_absent "$root_dir/cases/optimizer_compliance/recursive_base_array_parameter.sy" \
  "$mir_dir/recursive_base_array_parameter.mir.xml" \
  'recursive_base_original="first_zero"'
check_proof "$root_dir/cases/optimizer_compliance/integer_range_generalized.sy" \
  "$mir_dir/integer_range_generalized.mir.xml" \
  'range_return_lower="0"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/integer_range_generalized.sy" \
  "$mir_dir/integer_range_generalized.mir.xml" 'op="%"'
check_llvm_pattern_count \
  "$root_dir/cases/optimizer_compliance/cfg_range_generalized.sy" \
  "$mir_dir/cfg_range_generalized.ll" 'srem i32' 1
check_proof "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/recursive_modular_range_generalized.mir.xml" \
  'recursive_modular_range="power_of_two_recursive_coverage"'
check_proof "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_default.mir.xml" \
  'modular_domain_producer="array-region-range-prop"'
check_proof "$root_dir/cases/optimizer_compliance/array_region_range_nonrecursive.sy" \
  "$mir_dir/array_region_range_nonrecursive.mir.xml" \
  'modular_domain_producer="array-region-range-prop"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_producer_only.mir.xml" \
  'divide-conquer-modular-domain' \
  'modular_domain_access_pattern="paired_contiguous_halves"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_producer_only.mir.xml" \
  'divide-conquer-modular-domain' \
  'modular_domain_consumer="bounded-remainder-reduce"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_consumer_only.mir.xml" \
  'bounded-remainder-reduce' \
  'modular_domain_consumer="bounded-remainder-reduce"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_composed.mir.xml" \
  'divide-conquer-modular-domain,bounded-remainder-reduce' \
  'modular_domain_consumer="bounded-remainder-reduce"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/recursive_modular_range_legacy.mir.xml" \
  'recursive-modular-range' \
  'modular_domain_consumer="bounded-remainder-reduce"'
check_proof_absent_with_disable \
  "$root_dir/cases/optimizer_compliance/recursive_modular_range_generalized.sy" \
  "$mir_dir/modular_domain_legacy_disabled.mir.xml" \
  'recursive-modular-range' \
  'modular_domain_producer="array-region-range-prop"'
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
check_proof "$root_dir/cases/optimizer_compliance/constant_affine_reduction.sy" \
  "$mir_dir/constant_affine_reduction.mir.xml" \
  'constant_affine_reduction_collapsed="true"'
check_proof_absent "$root_dir/cases/optimizer_compliance/constant_affine_reduction_reject.sy" \
  "$mir_dir/constant_affine_reduction_reject.mir.xml" \
  'constant_affine_reduction_collapsed="true"'
check_proof "$root_dir/cases/optimizer_compliance/vector_stencil_generalized.sy" \
  "$mir_dir/vector_stencil_generalized.mir.xml" \
  'stencil_proof="canonical-affine-zero-padding-distinct-objects"'
check_proof_absent "$root_dir/cases/optimizer_compliance/vector_stencil_alias_reject.sy" \
  "$mir_dir/vector_stencil_alias_reject.mir.xml" \
  'stencil_proof="canonical-affine-zero-padding-distinct-objects"'
check_proof "$root_dir/cases/optimizer_compliance/vector_copy_generalized.sy" \
  "$mir_dir/vector_copy_generalized.mir.xml" \
  'vector_copy="forward-i32-runtime-overlap-v1"'
check_proof "$root_dir/cases/optimizer_compliance/vector_copy_temporary.sy" \
  "$mir_dir/vector_copy_temporary.mir.xml" \
  'vector_copy="forward-i32-runtime-overlap-v1"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/vector_copy_variant_base_reject.sy" \
  "$mir_dir/vector_copy_variant_base_reject.mir.xml" \
  'vector_copy="forward-i32-runtime-overlap-v1"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  'arithmetic_recurrence_kind="power-of-two-division"'
check_proof "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  '<ArithmeticRecurrence'
check_proof_absent "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division.sy" \
  "$mir_dir/arithmetic_recurrence_division.mir.xml" \
  'RepeatedDivRemPow2'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/arithmetic_recurrence_division_reject.sy" \
  "$mir_dir/arithmetic_recurrence_division_reject.mir.xml" \
  'loop-canon,arithmetic-recurrence-collapse' \
  'recurrence_closed_form="signed-divide-power-of-two"'
check_proof \
  "$root_dir/cases/optimizer_compliance/piecewise_affine_floor_sum_generalized.sy" \
  "$mir_dir/piecewise_affine_floor_sum_generalized.mir.xml" \
  'piecewise-affine-signed-mod-sum'
check_proof \
  "$root_dir/cases/optimizer_compliance/piecewise_affine_floor_sum_generalized.sy" \
  "$mir_dir/piecewise_affine_floor_sum_generalized.mir.xml" \
  'affine_segment_count="[12]"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/piecewise_affine_floor_sum_reject.sy" \
  "$mir_dir/piecewise_affine_floor_sum_reject.mir.xml" \
  'piecewise-affine-signed-mod-sum'
check_proof \
  "$root_dir/cases/optimizer_compliance/piecewise_affine_segments.sy" \
  "$mir_dir/piecewise_affine_segments.mir.xml" \
  'affine_segment_count="1"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_floor_sum_generalized.sy" \
  "$mir_dir/affine_floor_sum_generalized.mir.xml" \
  'operation="affine-floor-sum"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/affine_floor_sum_reject.sy" \
  "$mir_dir/affine_floor_sum_reject.mir.xml" \
  'operation="affine-floor-sum"'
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
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_generalized.sy" \
  "$mir_dir/affine_state_cache_generalized.mir.xml" \
  'affine-state-cache' \
  'affine_state_cache="iterative-path-compression-v1"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_generalized.sy" \
  "$mir_dir/affine_cache_fastpath_generalized.mir.xml" \
  'affine_cache_fastpath="wrapper-v1"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_generalized.sy" \
  "$mir_dir/affine_cache_fastpath_generalized.mir.xml" \
  'affine_state_cache_publication="single-word-idempotent-encoded"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_generalized.sy" \
  "$mir_dir/affine_cache_fastpath_generalized.mir.xml" \
  '__macrohard_atomic_(load|store)'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_reject.sy" \
  "$mir_dir/affine_state_cache_reject.mir.xml" \
  'affine-state-cache' \
  'affine_state_cache="iterative-path-compression-v1"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_reject.sy" \
  "$mir_dir/affine_cache_fastpath_reject.mir.xml" \
  'affine_cache_fastpath="wrapper-v1"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/representative_aggregate_generalized.sy" \
  "$mir_dir/representative_aggregate_generalized.mir.xml" \
  'representative-aggregate-forwarding' \
  'representative_aggregate_forwarding="closed-object-use-wrapping-add"'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/representative_aggregate_reject.sy" \
  "$mir_dir/representative_aggregate_reject.mir.xml" \
  'representative-aggregate-forwarding' \
  'representative_aggregate_forwarding="closed-object-use-wrapping-add"'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/representative_aggregate_nested_root_reject.sy" \
  "$mir_dir/representative_aggregate_nested_root_reject.mir.xml" \
  'representative-aggregate-forwarding' \
  'representative_aggregate_forwarding="closed-object-use-wrapping-add"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/closed_container_repartition_generalized.sy" \
  "$mir_dir/closed_container_repartition_generalized.mir.xml" \
  'closed-container-repartition' \
  'closed_container_repartition="nonnegative-power-of-two-with-signed-fallback"'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/closed_container_repartition_reject.sy" \
  "$mir_dir/closed_container_repartition_reject.mir.xml" \
  'closed-container-repartition' \
  'closed_container_repartition="nonnegative-power-of-two-with-signed-fallback"'
check_proof_absent_opt_in \
  "$root_dir/cases/optimizer_compliance/closed_container_hidden_hash_call_reject.sy" \
  "$mir_dir/closed_container_hidden_hash_call_reject.mir.xml" \
  'closed-container-repartition' \
  'closed_container_repartition="nonnegative-power-of-two-with-signed-fallback"'
check_proof \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_generalized.sy" \
  "$mir_dir/demand_driven_affine_replay.mir.xml" \
  'sparse_array_demand="versioned"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/sparse_affine_array_demand_reject.sy" \
  "$mir_dir/demand_driven_affine_replay_reject.mir.xml" \
  'sparse_array_demand="versioned"'
check_proof \
  "$root_dir/cases/optimizer_compliance/sparse_affine_generated_name_collision.sy" \
  "$mir_dir/sparse_affine_generated_name_collision.mir.xml" \
  'sparse_array_demand="versioned"'
check_proof "$root_dir/cases/optimizer_compliance/general_modular_reduction.sy" \
  "$mir_dir/general_modular_reduction.mir.xml" \
  'parallel_version="nonnegative_modular_reduction"'
check_proof_absent "$root_dir/cases/optimizer_compliance/general_modular_reduction.sy" \
  "$mir_dir/general_modular_reduction.mir.xml" \
  'bounded_remainder_strength_reduced="runtime"'
check_proof "$root_dir/cases/optimizer_compliance/exact_divisibility.sy" \
  "$mir_dir/exact_divisibility.mir.xml" \
  'exact_power_of_two_division="true"'
check_proof_with_disable \
  "$root_dir/cases/optimizer_compliance/guarded_recurrence_batching_basic.sy" \
  "$mir_dir/guarded_recurrence_batching_basic.mir.xml" \
  'affine-state-cache' \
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
check_proof "$root_dir/cases/optimizer_compliance/unroll_jam_generalized.sy" \
  "$mir_dir/unroll_jam_generalized.mir.xml" \
  'unroll_jam_proof="semantic-roles-affine-disjoint-v2"'
check_proof_absent "$root_dir/cases/optimizer_compliance/unroll_jam_reject.sy" \
  "$mir_dir/unroll_jam_reject.mir.xml" \
  'unroll_jam_proof='
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/unroll_jam_variant_inner_init_reject.sy" \
  "$mir_dir/unroll_jam_variant_inner_init_reject.mir.xml" \
  'unroll_jam_proof='
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/ordered_recurrence_dynamic_bound_reject.sy" \
  "$mir_dir/ordered_recurrence_dynamic_bound_reject.mir.xml" \
  'partial_unroll="2-ordered-recurrence'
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
check_proof \
  "$root_dir/cases/optimizer_compliance/row_update_interchange_transparent_blocks.sy" \
  "$mir_dir/row_update_interchange_transparent_blocks.mir.xml" \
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
check_proof "$root_dir/cases/optimizer_compliance/transpose_conditional_dot.sy" \
  "$mir_dir/symmetric_contraction.mir.xml" \
  'symmetric_pair_domain="upper_mirrored"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/symmetric_contraction_reject.sy" \
  "$mir_dir/symmetric_contraction_reject.mir.xml" \
  'symmetric_pair_domain="upper_mirrored"'
check_proof \
  "$root_dir/cases/optimizer_compliance/transpose_conditional_dot_transparent_blocks.sy" \
  "$mir_dir/transpose_conditional_dot_transparent_blocks.mir.xml" \
  'axis_swap_relation="proven_complete_no_intervening_write"'
check_proof "$root_dir/cases/optimizer_compliance/local_array_init.sy" \
  "$mir_dir/local_array_init.mir.xml" \
  'dead_zero_initializer="complete_write_before_read"'
check_proof_pipeline "$root_dir/cases/optimizer_compliance/local_array_init.sy" \
  "$mir_dir/local_array_init_isolated.mir.xml" \
  'loop-canon,local-array-init' \
  'initializer_sunk="after_terminating_guard"'
check_proof \
  "$root_dir/cases/optimizer_compliance/local_array_init_ranges.sy" \
  "$mir_dir/local_array_init_ranges.mir.xml" \
  'zero_init_ranges="2:3"'
check_proof \
  "$root_dir/cases/optimizer_compliance/power_of_two_digit_helper_signed.sy" \
  "$mir_dir/power_of_two_digit_helper_signed.mir.xml" \
  'power_of_two_digit_lowering="signed-truncating"'
check_proof \
  "$root_dir/cases/optimizer_compliance/power_of_two_digit_helper_signed.sy" \
  "$mir_dir/power_of_two_digit_helper_signed.mir.xml" \
  'power_of_two_digit_lowering="nonnegative-shift-mask"'
check_proof "$root_dir/cases/optimizer_compliance/recursive_void_base_guard.sy" \
  "$mir_dir/recursive_void_base_guard.mir.xml" \
  'recursive_base_inline="discarded-call-guard"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/recursive_void_base_guard_reject.sy" \
  "$mir_dir/recursive_void_base_guard_reject.mir.xml" \
  'recursive_base_inline="discarded-call-guard"'
check_proof "$root_dir/cases/optimizer_compliance/recursive_void_base_version.sy" \
  "$mir_dir/recursive_void_base_version.mir.xml" \
  'recursive_base_version="guard-proven-entry"'
check_proof "$root_dir/cases/optimizer_compliance/vector_dot_reduction.sy" \
  "$mir_dir/vector_dot_reduction.mir.xml" \
  'reduction_proof="canonical-unit-stride-wrapping-i32"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/vector_dot_reduction_reject.sy" \
  "$mir_dir/vector_dot_reduction_reject.mir.xml" \
  'reduction_proof="canonical-unit-stride-wrapping-i32"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_propagation.sy" \
  "$mir_dir/affine_aggregate_propagation.mir.xml" \
  'affine_aggregate_propagation="partition-sum-coefficient"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_propagation.sy" \
  "$mir_dir/affine_aggregate_propagation.mir.xml" \
  'producer_consumer_deforestation="pure-map-additive-fold"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_propagation_reject.sy" \
  "$mir_dir/affine_aggregate_propagation_reject.mir.xml" \
  'affine_aggregate_propagation="partition-sum-coefficient"'
check_proof_absent_with_disable \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_propagation_barrier.sy" \
  "$mir_dir/affine_aggregate_propagation_barrier.mir.xml" \
  'inline-simple' \
  'producer_consumer_deforestation="pure-map-additive-fold"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_2d.sy" \
  "$mir_dir/affine_array_contraction_2d.mir.xml" \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_2d.sy" \
  "$mir_dir/affine_array_contraction_2d_isolated.mir.xml" \
  'loop-canon,lexicographic-wavefront,lexicographic-sweep-forward,affine-array-contraction' \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_fill_call_reject.sy" \
  "$mir_dir/affine_array_contraction_fill_call_reject.mir.xml" \
  'loop-canon,lexicographic-wavefront,lexicographic-sweep-forward,affine-array-contraction' \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_intervening_call_reject.sy" \
  "$mir_dir/affine_array_contraction_intervening_call_reject.mir.xml" \
  'loop-canon,lexicographic-wavefront,lexicographic-sweep-forward,affine-array-contraction' \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_shadow_reject.sy" \
  "$mir_dir/affine_array_contraction_shadow_reject.mir.xml" \
  'loop-canon,lexicographic-wavefront,lexicographic-sweep-forward,affine-array-contraction' \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_array_contraction_2d.sy" \
  "$mir_dir/affine_array_contraction_2d.mir.xml" \
  'wavefront_sweep="affine-scheduled-ring"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/lexicographic_wavefront_weighted.sy" \
  "$mir_dir/lexicographic_wavefront_weighted.mir.xml" \
  'loop-canon,lexicographic-wavefront' \
  'wavefront_weights="2,1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/lexicographic_wavefront_rank4.sy" \
  "$mir_dir/lexicographic_wavefront_rank4.mir.xml" \
  'loop-canon,lexicographic-wavefront' \
  'affine_wavefront_schedule="positive-affine-form"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/lexicographic_wavefront_rank4.sy" \
  "$mir_dir/lexicographic_wavefront_rank4.mir.xml" \
  'loop-canon,lexicographic-wavefront' \
  'wavefront_axes="0,1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/lexicographic_wavefront_nonleading_axes.sy" \
  "$mir_dir/lexicographic_wavefront_nonleading_axes.mir.xml" \
  'loop-canon,lexicographic-wavefront' \
  'wavefront_axes="0,2"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/lexicographic_wavefront_nonleading_axes.sy" \
  "$mir_dir/lexicographic_wavefront_nonleading_axes.mir.xml" \
  'loop-canon,lexicographic-wavefront' \
  'wavefront_sweep="schedule-driven-affine-dependence"'
check_proof \
  "$root_dir/cases/optimizer_compliance/observable_storage_contract.sy" \
  "$mir_dir/affine_array_contraction_3d.mir.xml" \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/observable_storage_contract_reject.sy" \
  "$mir_dir/affine_array_contraction_reject.mir.xml" \
  'affine_array_contraction="bounded-distance-ring-with-observable-snapshots"'
check_proof_opt_in_with_disable \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'triangular-frontier,partitioned-parallel-fusion' \
  'persistent-parallel-fusion' \
  'partitioned_parallel_fusion="partition-independent-v1"'
check_proof_opt_in \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'triangular-frontier' \
  'parallel_persistent="partition-independent-v1"'
check_proof_opt_in_with_disable \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'triangular-frontier,partitioned-parallel-fusion' \
  'persistent-parallel-fusion' \
  'partitioned_row_recurrence_block="four-row-delta-correction-v1"'
check_proof_opt_in_with_disable \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion.sy" \
  "$mir_dir/persistent_parallel_fusion.mir.xml" \
  'triangular-frontier,partitioned-parallel-fusion' \
  'persistent-parallel-fusion' \
  'partitioned_row_block_guard="column-count-multiple-of-four"'
check_proof_opt_in_with_disable \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion_separated.sy" \
  "$mir_dir/persistent_parallel_fusion_separated.mir.xml" \
  'triangular-frontier,partitioned-parallel-fusion' \
  'persistent-parallel-fusion' \
  'partitioned_parallel_fusion="partition-independent-v1"'
check_proof_opt_in_with_disable \
  "$root_dir/cases/optimizer_compliance/persistent_parallel_fusion_separated.sy" \
  "$mir_dir/persistent_parallel_fusion_separated.mir.xml" \
  'triangular-frontier,partitioned-parallel-fusion' \
  'persistent-parallel-fusion' \
  'partitioned_row_recurrence_block="four-row-delta-correction-v1"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/row_recurrence_interchange_reject.sy" \
  "$mir_dir/partitioned_parallel_fusion_reject.mir.xml" \
  'partitioned_parallel_fusion='
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/partition_global_alias_reject.sy" \
  "$mir_dir/partition_global_alias_reject.mir.xml" \
  'partitioned_parallel_fusion='
check_llvm_absent "$root_dir/cases/optimizer_compliance/constant_argument_region_inline.sy" \
  "$mir_dir/constant_argument_region_inline.ll" \
  'call i32 @advance_window'
check_proof "$root_dir/cases/optimizer_compliance/ordered_state_stream_unroll.sy" \
  "$mir_dir/ordered_state_stream_unroll.mir.xml" \
  'partial_unroll="8-ordered-call-main-tail"'
check_proof_with_disable \
  "$root_dir/cases/optimizer_compliance/ordered_signed_modular_map.sy" \
  "$mir_dir/ordered_signed_modular_map.mir.xml" \
  'parallel-modular-versioning' \
  'ordered_parallel_map="true"'
check_proof_absent \
  "$root_dir/cases/optimizer_compliance/stage_recurrence_cache_generalized.sy" \
  "$mir_dir/stage_recurrence_cache_default.mir.xml" \
  'stage_recurrence_cache="power_of_two_version"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/stage_recurrence_cache_generalized.sy" \
  "$mir_dir/stage_recurrence_cache_generalized.mir.xml" \
  'stage-recurrence-cache' \
  'stage_recurrence_cache="power_of_two_version"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/stage_recurrence_cache_reject.sy" \
  "$mir_dir/stage_recurrence_cache_reject.mir.xml" \
  'stage-recurrence-cache' \
  'stage_recurrence_cache="power_of_two_version"'

# Generalization checks deliberately perturb statement counts, source-array
# counts, temporary expressions, and canonical loop lower bounds.
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_bitwise_three_input.sy" \
  "$mir_dir/luna_bitwise_three_input.mir.xml" \
  'bitwise-loop-idiom' \
  'predicate_proof="lane_boolean_expression_over_3_radix2_inputs"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_bitwise_countup.sy" \
  "$mir_dir/luna_bitwise_countup.mir.xml" \
  'bitwise-loop-idiom' \
  'predicate_proof="complete_two_bit_truth_table"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_repeated_modular_add_transparent.sy" \
  "$mir_dir/luna_repeated_modular_add_transparent.mir.xml" \
  'repeat-modular-add' \
  'repeat_modular_add_proof="unique-induction-unique-modular-state-transparent-body"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_radix_recurrence.sy" \
  "$mir_dir/luna_radix_recurrence.mir.xml" \
  'loop-canon,integer-range-prop,arithmetic-recurrence-collapse' \
  'recurrence_radix="4"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_general_scalar_recurrence.sy" \
  "$mir_dir/luna_general_scalar_recurrence.mir.xml" \
  'loop-canon,integer-range-prop,arithmetic-recurrence-collapse' \
  'bounded_recurrence_unrolled="pure-scalar-step"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_vector_axpy_nonzero_temp.sy" \
  "$mir_dir/luna_vector_axpy_nonzero_temp.mir.xml" \
  'loop-canon,vectorize-axpy' \
  'vector_lower="3"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/vector_address_temporary.sy" \
  "$mir_dir/vector_address_temporary.mir.xml" \
  'loop-canon,vectorize-axpy' \
  '<VectorAxpy'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/vector_bound_write_reject.sy" \
  "$mir_dir/vector_bound_write_reject.mir.xml" \
  'loop-canon,vectorize-axpy' \
  '<VectorAxpy'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_vector_dot_nonzero_temp.sy" \
  "$mir_dir/luna_vector_dot_nonzero_temp.mir.xml" \
  'loop-canon,vectorize-dot-reduction' \
  'vector_lower="2"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_vector_fill_nonzero_transparent.sy" \
  "$mir_dir/luna_vector_fill_nonzero_transparent.mir.xml" \
  'loop-canon,vectorize-fill' \
  'vector_lower="3"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/vector_fill_side_effect_reject.sy" \
  "$mir_dir/vector_fill_side_effect_reject.mir.xml" \
  'loop-canon,vectorize-fill' \
  '<VectorFill'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/vector_divadd_invariant.sy" \
  "$mir_dir/vector_divadd_invariant.mir.xml" \
  'loop-canon,vectorize-divadd' \
  '<VectorDivAdd'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/vector_divadd_alias_reject.sy" \
  "$mir_dir/vector_divadd_alias_reject.mir.xml" \
  'loop-canon,vectorize-divadd' \
  '<VectorDivAdd'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/static_table_generalized.sy" \
  "$mir_dir/static_table_generalized.mir.xml" \
  'loop-canon,static-table-init' \
  'constant_table_init="fixed-induction-sweep-v1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/static_table_effect_barrier.sy" \
  "$mir_dir/static_table_effect_barrier.mir.xml" \
  'loop-canon,static-table-init' \
  'constant_table_init="materialized-at-original-site-v1"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/loop_canon_effect_barrier_reject.sy" \
  "$mir_dir/loop_canon_effect_barrier_reject.mir.xml" \
  'loop-canon' \
  'canonical="true"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/pure_call_licm_effect_barrier_reject.sy" \
  "$mir_dir/pure_call_licm_effect_barrier_reject.mir.xml" \
  'pure-call-licm' \
  'pure_call_licm='
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_vector_periodic_iota_nonzero.sy" \
  "$mir_dir/luna_vector_periodic_iota_nonzero.mir.xml" \
  'loop-canon,vectorize-fill' \
  'mode="periodic-iota"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_vector_periodic_iota_nonzero.sy" \
  "$mir_dir/luna_vector_periodic_iota_nonzero.mir.xml" \
  'loop-canon,vectorize-fill' \
  'vector_lower="3"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_fixed_vector_multi_source.sy" \
  "$mir_dir/luna_fixed_vector_multi_source.mir.xml" \
  'vectorize-fixed-update' \
  'fixed_vector_update="lane-wise-pure-noalias-v1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/fixed_vector_entry_state.sy" \
  "$mir_dir/fixed_vector_entry_state.mir.xml" \
  'vectorize-fixed-update' \
  'fixed_vector_update="lane-wise-pure-noalias-v1"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/fixed_vector_induction_value_reject.sy" \
  "$mir_dir/fixed_vector_induction_value_reject.mir.xml" \
  'vectorize-fixed-update' \
  'fixed_vector_update="lane-wise-pure-noalias-v1"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/fixed_vector_prefix_induction_reject.sy" \
  "$mir_dir/fixed_vector_prefix_induction_reject.mir.xml" \
  'vectorize-fixed-update' \
  'fixed_vector_update="lane-wise-pure-noalias-v1"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/fixed_vector_mixed_type_reject.sy" \
  "$mir_dir/fixed_vector_mixed_type_reject.mir.xml" \
  'vectorize-fixed-update' \
  'fixed_vector_update="lane-wise-pure-noalias-v1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/luna_affine_aggregate_multi_update.sy" \
  "$mir_dir/luna_affine_aggregate_multi_update.mir.xml" \
  'loop-canon,affine-aggregate-propagation' \
  'partition_update_passes="2"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/local_array_init_nested_shadow.sy" \
  "$mir_dir/local_array_init_nested_shadow.mir.xml" \
  'loop-canon,local-array-init' \
  'dead_zero_initializer="no_read_before_definite_write"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/local_array_init_constant_shadow.sy" \
  "$mir_dir/local_array_init_constant_shadow.mir.xml" \
  'loop-canon,local-array-init' \
  'dead_zero_initializer="no_read_before_definite_write"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/memory_cell_indirect_index_reject.sy" \
  "$mir_dir/memory_cell_indirect_index_reject.mir.xml" \
  'loop-canon,memory-cell-promote,loop-invariant-cell-promote' \
  'memoryssa_(promoted_cell|loop_invariant_cell)="values"'
check_proof \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_generated_name_collision.sy" \
  "$mir_dir/affine_state_cache_generated_name_collision.mir.xml" \
  'affine_state_cache="iterative-path-compression-v1"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_state_cache_aggregate_call_reject.sy" \
  "$mir_dir/affine_state_cache_aggregate_call_reject.mir.xml" \
  'affine-state-cache,affine-cache-fastpath' \
  'affine_state_cache="iterative-path-compression-v1"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_explicit_return.sy" \
  "$mir_dir/affine_aggregate_explicit_return.mir.xml" \
  'loop-canon,affine-aggregate-propagation' \
  'producer_consumer_deforestation="pure-map-additive-fold"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/affine_aggregate_side_effect_context_reject.sy" \
  "$mir_dir/affine_aggregate_side_effect_context_reject.mir.xml" \
  'loop-canon,affine-aggregate-propagation' \
  'producer_consumer_deforestation="pure-map-additive-fold"'
check_proof_pipeline \
  "$root_dir/cases/optimizer_compliance/parallel_mark_reanalysis.sy" \
  "$mir_dir/parallel_mark_reanalysis_before.mir.xml" \
  'loop-canon,parallel-mark' \
  'parallel_reduction_op="mod\+"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/parallel_mark_reanalysis.sy" \
  "$mir_dir/parallel_mark_reanalysis_after.mir.xml" \
  'loop-canon,parallel-mark,const-fold,cf-simplify,dce,loop-canon,parallel-mark' \
  'parallel_reduction_op="mod\+"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/ordered_parallel_map_reentrant_reject.sy" \
  "$mir_dir/ordered_parallel_map_reentrant_reject.mir.xml" \
  'loop-canon,parallel-mark,modular-add-strength-reduce,parallel-ordered-map' \
  'ordered_parallel_map="true"'
check_proof_absent_pipeline \
  "$root_dir/cases/optimizer_compliance/parallel_local_init_alias_reject.sy" \
  "$mir_dir/parallel_local_init_alias_reject.mir.xml" \
  'loop-canon,parallel-mark' \
  'parallel_candidate="true"'

exit "$status"
