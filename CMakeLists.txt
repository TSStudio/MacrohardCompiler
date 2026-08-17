cmake_minimum_required(VERSION 3.16)

project(MacrohardCompiler LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX "internal-explicit" CACHE STRING
    "Single accepted vector type grammar")
set_property(CACHE MACROHARD_FINALS_VECTOR_TYPE_SYNTAX PROPERTY STRINGS
  internal-explicit
  compact
  lane-prefixed
  element-lane
  nested-lane
  fixed-element
  bracket-lane
  lane-first
  bare-i32x4
)

set(MACROHARD_FINALS_VECTOR_DOT_SYNTAX "function" CACHE STRING
    "Single accepted vector dot-product grammar")
set_property(CACHE MACROHARD_FINALS_VECTOR_DOT_SYNTAX PROPERTY STRINGS
  none
  function
  caret
)

option(MACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS
       "Allow lane-wise implicit int/float vector conversions" ON)
if(MACROHARD_FINALS_VECTOR_IMPLICIT_CONVERSIONS)
  set(MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID 1)
else()
  set(MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID 0)
endif()

if(MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "none")
  set(MACROHARD_VECTOR_DOT_SYNTAX_ID 0)
  set(MACROHARD_TEST_VECTOR_DOT_I32_EXPR "0")
  set(MACROHARD_TEST_VECTOR_DOT_F32_EXPR "0.0")
  set(MACROHARD_TEST_VECTOR_DOT_INACTIVE_EXPR "dot(a, b)")
elseif(MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "function")
  set(MACROHARD_VECTOR_DOT_SYNTAX_ID 1)
  set(MACROHARD_TEST_VECTOR_DOT_I32_EXPR "dot(a, b)")
  set(MACROHARD_TEST_VECTOR_DOT_F32_EXPR "dot(x, y)")
  set(MACROHARD_TEST_VECTOR_DOT_INACTIVE_EXPR "a ^ b")
elseif(MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "caret")
  set(MACROHARD_VECTOR_DOT_SYNTAX_ID 2)
  set(MACROHARD_TEST_VECTOR_DOT_I32_EXPR "a ^ b")
  set(MACROHARD_TEST_VECTOR_DOT_F32_EXPR "x ^ y")
  set(MACROHARD_TEST_VECTOR_DOT_INACTIVE_EXPR "dot(a, b)")
else()
  message(FATAL_ERROR
    "Unknown MACROHARD_FINALS_VECTOR_DOT_SYNTAX: "
    "${MACROHARD_FINALS_VECTOR_DOT_SYNTAX}")
endif()

if(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "internal-explicit")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 0)
  set(MACROHARD_TEST_I32X4_TYPE "__macrohard_vec<int, 4>")
  set(MACROHARD_TEST_F32_TYPE "__macrohard_vec<float, 2>")
  set(MACROHARD_TEST_F32X4_TYPE "__macrohard_vec<float, 4>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "compact")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 1)
  set(MACROHARD_TEST_I32X4_TYPE "int4")
  set(MACROHARD_TEST_F32_TYPE "float2")
  set(MACROHARD_TEST_F32X4_TYPE "float4")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "lane-prefixed")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 2)
  set(MACROHARD_TEST_I32X4_TYPE "Vec4<int>")
  set(MACROHARD_TEST_F32_TYPE "Vec2<float>")
  set(MACROHARD_TEST_F32X4_TYPE "Vec4<float>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "element-lane")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 3)
  set(MACROHARD_TEST_I32X4_TYPE "VecType<int, 4>")
  set(MACROHARD_TEST_F32_TYPE "VecType<float, 2>")
  set(MACROHARD_TEST_F32X4_TYPE "VecType<float, 4>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "nested-lane")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 4)
  set(MACROHARD_TEST_I32X4_TYPE "VecType<int><4>")
  set(MACROHARD_TEST_F32_TYPE "VecType<float><2>")
  set(MACROHARD_TEST_F32X4_TYPE "VecType<float><4>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "fixed-element")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 5)
  set(MACROHARD_TEST_I32X4_TYPE "VecType<int>")
  set(MACROHARD_TEST_F32_TYPE "VecType<float>")
  set(MACROHARD_TEST_F32X4_TYPE "VecType<float>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "bracket-lane")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 6)
  set(MACROHARD_TEST_I32X4_TYPE "VecType<int>[4]")
  set(MACROHARD_TEST_F32_TYPE "VecType<float>[2]")
  set(MACROHARD_TEST_F32X4_TYPE "VecType<float>[4]")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "lane-first")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 7)
  set(MACROHARD_TEST_I32X4_TYPE "VecType<4, int>")
  set(MACROHARD_TEST_F32_TYPE "VecType<2, float>")
  set(MACROHARD_TEST_F32X4_TYPE "VecType<4, float>")
elseif(MACROHARD_FINALS_VECTOR_TYPE_SYNTAX STREQUAL "bare-i32x4")
  set(MACROHARD_VECTOR_TYPE_SYNTAX_ID 8)
  set(MACROHARD_TEST_I32X4_TYPE "VecType")
  set(MACROHARD_TEST_F32_TYPE "")
  set(MACROHARD_TEST_F32X4_TYPE "")
else()
  message(FATAL_ERROR
    "Unknown MACROHARD_FINALS_VECTOR_TYPE_SYNTAX: "
    "${MACROHARD_FINALS_VECTOR_TYPE_SYNTAX}")
endif()

set(MACROHARD_TEST_VECTOR_MIXED_DOT_FUNCTION "")
set(MACROHARD_TEST_VECTOR_MIXED_DOT_CHECK "")
if(MACROHARD_TEST_F32X4_TYPE AND
   NOT MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "none")
  if(MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "function")
    set(MACROHARD_TEST_VECTOR_MIXED_DOT_EXPR "dot(lhs, rhs)")
  else()
    set(MACROHARD_TEST_VECTOR_MIXED_DOT_EXPR "lhs ^ rhs")
  endif()
  set(MACROHARD_TEST_VECTOR_MIXED_DOT_FUNCTION
      "float mixed_dot(${MACROHARD_TEST_I32X4_TYPE} lhs, ${MACROHARD_TEST_F32X4_TYPE} rhs) {\n  return ${MACROHARD_TEST_VECTOR_MIXED_DOT_EXPR};\n}\n")
  set(MACROHARD_TEST_VECTOR_MIXED_DOT_CHECK
      "  if (mixed_dot(integers, __macrohard_vector(0.5, 1.5, 2.5, 3.5)) != 57.5) {\n    return 4;\n  }\n")
endif()

add_library(pugixml STATIC
  third_party/pugixml/pugixml.cpp
)

target_include_directories(pugixml
  PUBLIC
    third_party/pugixml
)

set(MACROHARD_AARCH64_SOURCES
  src/backend/aarch64/aarch64_emit_address.cpp
  src/backend/aarch64/aarch64_emit_call.cpp
  src/backend/aarch64/aarch64_emit_control.cpp
  src/backend/aarch64/aarch64_emit_fixed_vector.cpp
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
  src/machine/instruction_selection.cpp
  src/machine/instruction_selector_block.cpp
  src/machine/instruction_selector_core.cpp
  src/machine/instruction_selector_gep.cpp
  src/machine/instruction_selector_ops.cpp
  src/machine/instruction_selector_phi.cpp
  src/machine/instruction_selector_utils.cpp
  src/machine/machine_opt_analysis.cpp
  src/machine/machine_opt_common.cpp
  src/machine/machine_opt_constants.cpp
  src/machine/machine_opt_control_flow.cpp
  src/machine/machine_opt_division.cpp
  src/machine/machine_opt_postalloc.cpp
  src/machine/machine_opt_pressure.cpp
  src/machine/machine_opt_scheduler.cpp
  src/machine/machine_opt_sinking.cpp
  src/machine/machine_opt_store_pair.cpp
  src/machine/machine_optimizations.cpp
  src/machine/register_allocation.cpp
)

add_library(macrohard_aarch64 STATIC ${MACROHARD_AARCH64_SOURCES})

target_include_directories(macrohard_aarch64
  PUBLIC
    src
    src/backend/aarch64
    src/cfg
    src/common
    src/frontend
    src/machine
    src/mir
)

add_executable(compiler
  src/cfg/cfg_format.cpp
  src/cfg/cfg_ir.cpp
  src/cfg/cfg_lowering_expr.cpp
  src/cfg/cfg_lowering_affine_floor_sum.cpp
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
  src/cfg/cfg_opt_range.cpp
  src/cfg/cfg_opt_scalar.cpp
  src/cfg/cfg_opt_sccp.cpp
  src/cfg/cfg_optimizations.cpp
  src/cfg/cfg_xml.cpp
  src/common/diagnostic.cpp
  src/common/integer_range.cpp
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
  src/frontend/source_type_syntax.cpp
  src/frontend/token.cpp
  src/llvm/llvm_writer.cpp
  src/main.cpp
  src/mir/ir_builder.cpp
  src/mir/mir_clone.cpp
  src/mir/mir_affine_wavefront_schedule.cpp
  src/mir/mir_piecewise_affine.cpp
  src/mir/mir_range_analysis.cpp
  src/mir/mir_pass_algebra.cpp
  src/mir/mir_pass_affine_summary.cpp
  src/mir/mir_pass_affine_floor_sum.cpp
  src/mir/mir_pass_affine_cache_fastpath.cpp
  src/mir/mir_pass_affine_storage.cpp
  src/mir/mir_pass_affine_storage_transform.cpp
  src/mir/mir_pass_aggregate_deforest.cpp
  src/mir/mir_pass_symmetric_contraction.cpp
  src/mir/mir_pass_affine_aggregate.cpp
  src/mir/mir_pass_arithmetic_recurrence.cpp
  src/mir/mir_pass_arithmetic_recurrence_affine.cpp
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
  src/mir/mir_pass_interval_wavefront.cpp
  src/mir/mir_pass_interval_wavefront_transform.cpp
  src/mir/mir_pass_licm.cpp
  src/mir/mir_pass_lexicographic_sweep.cpp
  src/mir/mir_pass_loop_canon.cpp
  src/mir/mir_pass_loop_partition.cpp
  src/mir/mir_pass_loop_unroll.cpp
  src/mir/mir_pass_static_table_init.cpp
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
  src/mir/mir_pass_modular_domain.cpp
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
  src/mir/mir_pass_fixed_vector_update.cpp
  src/mir/mir_pass_vector_lane.cpp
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
    macrohard_aarch64
    pugixml
)

target_compile_definitions(compiler PRIVATE
  MC_FINAL_VECTOR_TYPE_SYNTAX=${MACROHARD_VECTOR_TYPE_SYNTAX_ID}
  MC_FINAL_VECTOR_DOT_SYNTAX=${MACROHARD_VECTOR_DOT_SYNTAX_ID}
  MC_FINAL_VEC_IMPLICIT_CONVERSIONS=${MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID}
)

option(MACROHARD_ENABLE_PROVISIONAL_VECTOR_INTRINSICS
       "Enable temporary __macrohard_* vector expression spellings" ON)
if(MACROHARD_ENABLE_PROVISIONAL_VECTOR_INTRINSICS)
  target_compile_definitions(compiler PRIVATE
    MC_FINAL_VEC_PROVISIONAL_INTRINSICS=1)
else()
  target_compile_definitions(compiler PRIVATE
    MC_FINAL_VEC_PROVISIONAL_INTRINSICS=0)
endif()

option(MACROHARD_ENABLE_FINALS_VECTOR_SYNTAX_TEMPLATES
       "Enable all prepared vector expression-syntax templates for testing" OFF)
if(MACROHARD_ENABLE_FINALS_VECTOR_SYNTAX_TEMPLATES)
  target_compile_definitions(compiler PRIVATE
    MC_FINAL_VEC_BRACE_INITIALIZER=1
    MC_FINAL_VEC_BRACE_EXPRESSION=1
    MC_FINAL_VEC_BRACKET_EXPRESSION=1
    MC_FINAL_VEC_SUBSCRIPT=1
    MC_FINAL_VEC_SWIZZLE=1
    MC_FINAL_VEC_DYNAMIC_LANE=1
  )
  target_compile_definitions(macrohard_aarch64 PRIVATE
    MC_FINAL_VEC_BRACE_INITIALIZER=1
  )
endif()

add_library(sysy_runtime STATIC
  runtime/sylib.c
)

target_include_directories(sysy_runtime
  PUBLIC
    runtime
)

if(MSVC)
  target_compile_options(compiler PRIVATE /W4)
  target_compile_options(macrohard_aarch64 PRIVATE /W4)
else()
  target_compile_options(compiler PRIVATE -Wall -Wextra -pedantic)
  target_compile_options(macrohard_aarch64 PRIVATE -Wall -Wextra -pedantic)
endif()

enable_testing()

set(MACROHARD_VECTOR_GENERATED_TEST_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated_vector_tests")
file(MAKE_DIRECTORY "${MACROHARD_VECTOR_GENERATED_TEST_DIR}")
foreach(vector_test
        provisional_vector_frontend
        provisional_vector_reject_lane
        vector_division_frontend
        vector_dot_frontend
        vector_dot_reject_scalar
        vector_dot_reject_inactive
        vector_optimizer_licm
        vector_optimizer_cfg
        vector_optimizer_sccp_zero
        vector_optimizer_pure_call
        vector_optimizer_pure_call_barrier
        finals_vector_surface_syntax
        finals_vector_surface_reject_lane
        finals_vector_surface_reject_init)
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${vector_test}.sy.in"
    "${MACROHARD_VECTOR_GENERATED_TEST_DIR}/${vector_test}.sy"
    @ONLY)
endforeach()
if(MACROHARD_TEST_F32X4_TYPE)
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vector_implicit_conversion.sy.in"
    "${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_implicit_conversion.sy"
    @ONLY)
endif()
if(MACROHARD_TEST_F32_TYPE)
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/provisional_vector_float_frontend.sy.in"
    "${MACROHARD_VECTOR_GENERATED_TEST_DIR}/provisional_vector_float_frontend.sy"
    @ONLY)
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vector_dot_float_frontend.sy.in"
    "${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_dot_float_frontend.sy"
    @ONLY)
  set(MACROHARD_VECTOR_DOT_FLOAT_TEST_SOURCE
      "${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_dot_float_frontend.sy")
else()
  set(MACROHARD_VECTOR_DOT_FLOAT_TEST_SOURCE "")
endif()

add_executable(source_type_syntax_test
  tests/source_type_syntax_test.cpp
  src/frontend/source_type_syntax.cpp
  src/common/type.cpp
)

target_include_directories(source_type_syntax_test PRIVATE
  src
  src/common
  src/frontend
)

target_compile_definitions(source_type_syntax_test PRIVATE
  MC_FINAL_VECTOR_TYPE_SYNTAX=${MACROHARD_VECTOR_TYPE_SYNTAX_ID}
  MC_FINAL_VEC_IMPLICIT_CONVERSIONS=${MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID}
)

if(MSVC)
  target_compile_options(source_type_syntax_test PRIVATE /W4)
else()
  target_compile_options(source_type_syntax_test PRIVATE -Wall -Wextra -pedantic)
endif()

add_test(NAME vector_source_type_syntax COMMAND source_type_syntax_test)

add_executable(fixed_vector_backend_test
  tests/fixed_vector_backend_test.cpp
  src/cfg/cfg_lowering_utils.cpp
  src/common/type.cpp
)

target_include_directories(fixed_vector_backend_test
  PRIVATE
    src
    src/backend/aarch64
    src/cfg
    src/common
    src/frontend
    src/machine
    src/mir
)

target_link_libraries(fixed_vector_backend_test PRIVATE macrohard_aarch64)

target_compile_definitions(fixed_vector_backend_test PRIVATE
  MC_FINAL_VEC_IMPLICIT_CONVERSIONS=${MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID}
)

if(MSVC)
  target_compile_options(fixed_vector_backend_test PRIVATE /W4)
else()
  target_compile_options(fixed_vector_backend_test PRIVATE -Wall -Wextra -pedantic)
endif()

add_test(NAME fixed_vector_backend COMMAND fixed_vector_backend_test)

set(MACROHARD_VECTOR_CLANG_CHECK OFF)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(MACROHARD_VECTOR_CLANG_CHECK ON)
endif()

if(MACROHARD_TEST_F32_TYPE)
  add_test(
    NAME vector_float_frontend
    COMMAND ${CMAKE_COMMAND}
      -DCOMPILER=$<TARGET_FILE:compiler>
      -DCLANG=${CMAKE_CXX_COMPILER}
      -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
      -DSOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/provisional_vector_float_frontend.sy
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_float_frontend_test
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_float_frontend_e2e.cmake
  )
endif()

if(MACROHARD_ENABLE_PROVISIONAL_VECTOR_INTRINSICS)
  add_test(
    NAME provisional_vector_frontend
    COMMAND ${CMAKE_COMMAND}
      -DCOMPILER=$<TARGET_FILE:compiler>
      -DCLANG=${CMAKE_CXX_COMPILER}
      -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
      -DHOST_APPLE=${APPLE}
      -DSOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/provisional_vector_frontend.sy
      -DREJECT_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/provisional_vector_reject_lane.sy
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_frontend_test
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_frontend_e2e.cmake
  )
  add_test(
    NAME vector_division_frontend
    COMMAND ${CMAKE_COMMAND}
      -DCOMPILER=$<TARGET_FILE:compiler>
      -DCLANG=${CMAKE_CXX_COMPILER}
      -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
      -DHOST_APPLE=${APPLE}
      -DSOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_division_frontend.sy
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_division_frontend_test
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_division_frontend_e2e.cmake
  )
  if(MACROHARD_TEST_F32X4_TYPE)
    add_test(
      NAME vector_implicit_conversion
      COMMAND ${CMAKE_COMMAND}
        -DCOMPILER=$<TARGET_FILE:compiler>
        -DCLANG=${CMAKE_CXX_COMPILER}
        -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
        -DHOST_APPLE=${APPLE}
        -DEXPECT_CONVERSIONS=${MACROHARD_VECTOR_IMPLICIT_CONVERSIONS_ID}
        -DSOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_implicit_conversion.sy
        -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_implicit_conversion_test
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_implicit_conversion_e2e.cmake
    )
  endif()
  if(NOT MACROHARD_FINALS_VECTOR_DOT_SYNTAX STREQUAL "none")
    add_test(
      NAME vector_dot_frontend
      COMMAND ${CMAKE_COMMAND}
        -DCOMPILER=$<TARGET_FILE:compiler>
        -DCLANG=${CMAKE_CXX_COMPILER}
        -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
        -DHOST_APPLE=${APPLE}
        -DINT_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_dot_frontend.sy
        -DFLOAT_SOURCE=${MACROHARD_VECTOR_DOT_FLOAT_TEST_SOURCE}
        -DREJECT_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_dot_reject_scalar.sy
        -DINACTIVE_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_dot_reject_inactive.sy
        -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_dot_frontend_test
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_dot_frontend_e2e.cmake
    )
  endif()
  add_test(
    NAME vector_generic_optimizations
    COMMAND ${CMAKE_COMMAND}
      -DCOMPILER=$<TARGET_FILE:compiler>
      -DCLANG=${CMAKE_CXX_COMPILER}
      -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
      -DHOST_APPLE=${APPLE}
      -DLICM_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_optimizer_licm.sy
      -DCFG_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_optimizer_cfg.sy
      -DSCCP_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_optimizer_sccp_zero.sy
      -DPURE_CALL_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_optimizer_pure_call.sy
      -DPURE_CALL_BARRIER_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/vector_optimizer_pure_call_barrier.sy
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/vector_generic_optimizations_test
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vector_generic_optimizations_e2e.cmake
  )
endif()

if(MACROHARD_ENABLE_FINALS_VECTOR_SYNTAX_TEMPLATES)
  add_test(
    NAME finals_vector_surface_syntax
    COMMAND ${CMAKE_COMMAND}
      -DCOMPILER=$<TARGET_FILE:compiler>
      -DCLANG=${CMAKE_CXX_COMPILER}
      -DENABLE_CLANG_CHECK=${MACROHARD_VECTOR_CLANG_CHECK}
      -DHOST_APPLE=${APPLE}
      -DSOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/finals_vector_surface_syntax.sy
      -DREJECT_LANE_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/finals_vector_surface_reject_lane.sy
      -DREJECT_INIT_SOURCE=${MACROHARD_VECTOR_GENERATED_TEST_DIR}/finals_vector_surface_reject_init.sy
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/finals_vector_surface_test
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_finals_vector_surface_e2e.cmake
  )
endif()
