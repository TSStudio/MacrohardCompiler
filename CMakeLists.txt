cmake_minimum_required(VERSION 3.16)

project(MacrohardCompiler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(pugixml STATIC
  third_party/pugixml/pugixml.cpp
)

target_include_directories(pugixml
  PUBLIC
    third_party/pugixml
)

add_executable(compiler
  src/backend/aarch64/aarch64_emit_address.cpp
  src/backend/aarch64/aarch64_emit_call.cpp
  src/backend/aarch64/aarch64_emit_control.cpp
  src/backend/aarch64/aarch64_emit_instruction.cpp
  src/backend/aarch64/aarch64_emit_scalar.cpp
  src/backend/aarch64/aarch64_emit_vector_conditional.cpp
  src/backend/aarch64/aarch64_emit_vector_dot.cpp
  src/backend/aarch64/aarch64_emit_vector_row_block.cpp
  src/backend/aarch64/aarch64_emit_vector_stencil.cpp
  src/backend/aarch64/aarch64_emit_vector_elementwise.cpp
  src/backend/aarch64/aarch64_emit_vector_misc.cpp
  src/backend/aarch64/aarch64_emit_vector_muladd.cpp
  src/backend/aarch64/aarch64_emit_vector_map_reduce.cpp
  src/backend/aarch64/aarch64_emitter.cpp
  src/backend/aarch64/aarch64_emitter_utils.cpp
  src/backend/aarch64/aarch64_function_emitter.cpp
  src/backend/aarch64/aarch64_module_emitter.cpp
  src/cfg/cfg_format.cpp
  src/cfg/cfg_ir.cpp
  src/cfg/cfg_lowering_expr.cpp
  src/cfg/cfg_lowering_function.cpp
  src/cfg/cfg_lowering_module.cpp
  src/cfg/cfg_lowering_stmt.cpp
  src/cfg/cfg_lowering_utils.cpp
  src/cfg/cfg_lowering_vector.cpp
  src/cfg/cfg_opt_common.cpp
  src/cfg/cfg_opt_globals.cpp
  src/cfg/cfg_opt_graph.cpp
  src/cfg/cfg_opt_inline.cpp
  src/cfg/cfg_opt_loop_analysis.cpp
  src/cfg/cfg_opt_loop_strength.cpp
  src/cfg/cfg_opt_memory.cpp
  src/cfg/cfg_opt_scalar.cpp
  src/cfg/cfg_opt_sccp.cpp
  src/cfg/cfg_optimizations.cpp
  src/cfg/cfg_xml.cpp
  src/common/diagnostic.cpp
  src/common/type.cpp
  src/common/xml_writer.cpp
  src/frontend/ast.cpp
  src/frontend/lexer.cpp
  src/frontend/parser.cpp
  src/frontend/parser_decl.cpp
  src/frontend/parser_expr.cpp
  src/frontend/parser_stmt.cpp
  src/frontend/semantic.cpp
  src/frontend/semantic_const.cpp
  src/frontend/semantic_expr.cpp
  src/frontend/semantic_scope.cpp
  src/frontend/semantic_stmt.cpp
  src/frontend/token.cpp
  src/llvm/llvm_writer.cpp
  src/machine/instruction_selection.cpp
  src/machine/instruction_selector_block.cpp
  src/machine/instruction_selector_core.cpp
  src/machine/instruction_selector_gep.cpp
  src/machine/instruction_selector_ops.cpp
  src/machine/instruction_selector_phi.cpp
  src/machine/instruction_selector_utils.cpp
  src/machine/machine_opt_analysis.cpp
  src/machine/machine_opt_common.cpp
  src/machine/machine_opt_control_flow.cpp
  src/machine/machine_opt_division.cpp
  src/machine/machine_opt_postalloc.cpp
  src/machine/machine_opt_pressure.cpp
  src/machine/machine_opt_scheduler.cpp
  src/machine/machine_opt_sinking.cpp
  src/machine/machine_optimizations.cpp
  src/machine/register_allocation.cpp
  src/main.cpp
  src/mir/ir_builder.cpp
  src/mir/mir_clone.cpp
  src/mir/mir_pass_algebra.cpp
  src/mir/mir_pass_affine_summary.cpp
  src/mir/mir_pass_affine_cache_fastpath.cpp
  src/mir/mir_pass_affine_storage.cpp
  src/mir/mir_pass_affine_storage_transform.cpp
  src/mir/mir_pass_aggregate_deforest.cpp
  src/mir/mir_pass_symmetric_contraction.cpp
  src/mir/mir_pass_affine_aggregate.cpp
  src/mir/mir_pass_arithmetic_recurrence.cpp
  src/mir/mir_pass_arithmetic_recurrence_collapse.cpp
  src/mir/mir_pass_arithmetic_recurrence_loops.cpp
  src/mir/mir_pass_axis_swap.cpp
  src/mir/mir_pass_common.cpp
  src/mir/mir_pass_const_fold.cpp
  src/mir/mir_pass_const_prop.cpp
  src/mir/mir_pass_control.cpp
  src/mir/mir_pass_dead_global_store.cpp
  src/mir/mir_pass_fixed_point.cpp
  src/mir/mir_pass_guarded_recurrence.cpp
  src/mir/mir_pass_guarded_recurrence_path.cpp
  src/mir/mir_pass_hash_widen.cpp
  src/mir/mir_pass_inline.cpp
  src/mir/mir_pass_integer_idioms.cpp
  src/mir/mir_pass_licm.cpp
  src/mir/mir_pass_lexicographic_sweep.cpp
  src/mir/mir_pass_loop_canon.cpp
  src/mir/mir_pass_loop_unroll.cpp
  src/mir/mir_pass_local_init.cpp
  src/mir/mir_pass_memoize.cpp
  src/mir/mir_pass_memory.cpp
  src/mir/mir_pass_modular_add.cpp
  src/mir/mir_pass_modular_multiply.cpp
  src/mir/mir_pass_modular_multiply_support.cpp
  src/mir/mir_pass_modular_multiply_recursive.cpp
  src/mir/mir_pass_modular_multiply_loop.cpp
  src/mir/mir_pass_modular_multiply_inline.cpp
  src/mir/mir_pass_nonnegative_range.cpp
  src/mir/mir_pass_recursive_modular_range.cpp
  src/mir/mir_pass_stage_recurrence_cache.cpp
  src/mir/mir_pass_parallel_access.cpp
  src/mir/mir_pass_parallel_alias.cpp
  src/mir/mir_pass_parallel_calls.cpp
  src/mir/mir_pass_parallel_mark.cpp
  src/mir/mir_pass_parallel_ordered.cpp
  src/mir/mir_pass_parallel_outline.cpp
  src/mir/mir_pass_parallel_range.cpp
  src/mir/mir_pass_persistent_parallel.cpp
  src/mir/mir_pass_partition_proof.cpp
  src/mir/mir_pass_partition_rows.cpp
  src/mir/mir_pass_row_recurrence_interchange.cpp
  src/mir/mir_pass_shadow_layout.cpp
  src/mir/mir_pass_parallel_rows.cpp
  src/mir/mir_pass_parallel_support.cpp
  src/mir/mir_pass_parallel_worker.cpp
  src/mir/mir_pass_vector_map_reduce.cpp
  src/mir/mir_pass_partial_unroll.cpp
  src/mir/mir_pass_pure_call.cpp
  src/mir/mir_pass_recurrence.cpp
  src/mir/mir_pass_recursion.cpp
  src/mir/mir_pass_reductions.cpp
  src/mir/mir_pass_sparse_array_proof.cpp
  src/mir/mir_pass_sparse_array_transform.cpp
  src/mir/mir_pass_registry.cpp
  src/mir/mir_pass_stencil.cpp
  src/mir/mir_pass_tail_inline.cpp
  src/mir/mir_pass_triangular_frontier.cpp
  src/mir/mir_pass_partitioned_row_update.cpp
  src/mir/mir_pass_unroll_jam.cpp
  src/mir/mir_pass_vector_basic.cpp
  src/mir/mir_pass_vector_copy.cpp
  src/mir/mir_pass_vector_fill.cpp
  src/mir/mir_pass_vector_rows.cpp
  src/mir/mir_pass_wrapping_affine.cpp
  src/mir/mir_passes.cpp
  src/mir/mir_xml.cpp
)

target_include_directories(compiler
  PRIVATE
    src
    src/backend/aarch64
    src/cfg
    src/common
    src/frontend
    src/llvm
    src/machine
    src/mir
)

target_link_libraries(compiler
  PRIVATE
    pugixml
)

add_library(sysy_runtime STATIC
  runtime/sylib.cpp
)

target_include_directories(sysy_runtime
  PUBLIC
    runtime
)

if(MSVC)
  target_compile_options(compiler PRIVATE /W4)
else()
  target_compile_options(compiler PRIVATE -Wall -Wextra -pedantic)
endif()
