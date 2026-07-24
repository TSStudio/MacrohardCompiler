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
  src/aarch64_emitter.cpp
  src/aarch64_emitter_utils.cpp
  src/aarch64_function_emitter.cpp
  src/aarch64_emit_address.cpp
  src/aarch64_emit_call.cpp
  src/aarch64_emit_scalar.cpp
  src/aarch64_emit_vector_muladd.cpp
  src/aarch64_emit_vector_conditional.cpp
  src/aarch64_emit_vector_elementwise.cpp
  src/aarch64_emit_vector_dot.cpp
  src/aarch64_emit_vector_misc.cpp
  src/aarch64_emit_instruction.cpp
  src/aarch64_emit_control.cpp
  src/aarch64_module_emitter.cpp
  src/ast.cpp
  src/cfg_format.cpp
  src/cfg_ir.cpp
  src/cfg_lowering_expr.cpp
  src/cfg_lowering_function.cpp
  src/cfg_lowering_module.cpp
  src/cfg_lowering_stmt.cpp
  src/cfg_lowering_utils.cpp
  src/cfg_lowering_vector.cpp
  src/cfg_opt_common.cpp
  src/cfg_opt_globals.cpp
  src/cfg_opt_graph.cpp
  src/cfg_opt_inline.cpp
  src/cfg_opt_loop_analysis.cpp
  src/cfg_opt_loop_strength.cpp
  src/cfg_opt_memory.cpp
  src/cfg_opt_scalar.cpp
  src/cfg_opt_sccp.cpp
  src/cfg_optimizations.cpp
  src/cfg_xml.cpp
  src/diagnostic.cpp
  src/ir_builder.cpp
  src/instruction_selection.cpp
  src/instruction_selector_utils.cpp
  src/instruction_selector_core.cpp
  src/instruction_selector_gep.cpp
  src/instruction_selector_ops.cpp
  src/instruction_selector_block.cpp
  src/instruction_selector_phi.cpp
  src/lexer.cpp
  src/llvm_writer.cpp
  src/machine_optimizations.cpp
  src/machine_opt_common.cpp
  src/machine_opt_control_flow.cpp
  src/machine_opt_sinking.cpp
  src/machine_opt_analysis.cpp
  src/machine_opt_postalloc.cpp
  src/machine_opt_scheduler.cpp
  src/machine_opt_pressure.cpp
  src/main.cpp
  src/mir_clone.cpp
  src/mir_passes.cpp
  src/mir_pass_registry.cpp
  src/mir_pass_common.cpp
  src/mir_pass_const_fold.cpp
  src/mir_pass_algebra.cpp
  src/mir_pass_const_prop.cpp
  src/mir_pass_control.cpp
  src/mir_pass_inline.cpp
  src/mir_pass_integer_idioms.cpp
  src/mir_pass_wrapping_affine.cpp
  src/mir_pass_memoize.cpp
  src/mir_pass_recursion.cpp
  src/mir_pass_tail_inline.cpp
  src/mir_pass_modular_multiply.cpp
  src/mir_pass_reductions.cpp
  src/mir_pass_modular_add.cpp
  src/mir_pass_loop_canon.cpp
  src/mir_pass_fixed_point.cpp
  src/mir_pass_loop_unroll.cpp
  src/mir_pass_pure_call.cpp
  src/mir_pass_licm.cpp
  src/mir_pass_memory.cpp
  src/mir_pass_vector_basic.cpp
  src/mir_pass_vector_rows.cpp
  src/mir_pass_vector_fill.cpp
  src/mir_pass_partial_unroll.cpp
  src/mir_pass_unroll_jam.cpp
  src/mir_pass_parallel_access.cpp
  src/mir_pass_parallel_alias.cpp
  src/mir_pass_parallel_calls.cpp
  src/mir_pass_recurrence.cpp
  src/mir_pass_axis_swap.cpp
  src/mir_pass_parallel_mark.cpp
  src/mir_pass_parallel_support.cpp
  src/mir_pass_parallel_outline.cpp
  src/mir_pass_parallel_worker.cpp
  src/mir_pass_parallel_rows.cpp
  src/mir_xml.cpp
  src/parser.cpp
  src/parser_decl.cpp
  src/parser_expr.cpp
  src/parser_stmt.cpp
  src/register_allocation.cpp
  src/semantic.cpp
  src/semantic_const.cpp
  src/semantic_expr.cpp
  src/semantic_scope.cpp
  src/semantic_stmt.cpp
  src/token.cpp
  src/type.cpp
  src/xml_writer.cpp
)

target_include_directories(compiler
  PRIVATE
    src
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
