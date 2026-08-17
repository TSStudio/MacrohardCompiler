if(NOT DEFINED COMPILER OR NOT DEFINED LICM_SOURCE OR
   NOT DEFINED CFG_SOURCE OR NOT DEFINED SCCP_SOURCE OR
   NOT DEFINED PURE_CALL_SOURCE OR
   NOT DEFINED PURE_CALL_BARRIER_SOURCE OR
   NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "vector optimization test is missing required arguments")
endif()

file(MAKE_DIRECTORY "${OUTPUT_DIR}")

function(run_expect_success label)
  execute_process(
    COMMAND ${ARGN}
    RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "${label} failed (${status})\n${stdout}\n${stderr}")
  endif()
endfunction()

run_expect_success(
  "vector pure-call CSE MIR" "${COMPILER}" --emit-mir
  "${PURE_CALL_SOURCE}" --mir-pipeline=pure-call-cse -o
  "${OUTPUT_DIR}/pure-call-cse.mir.xml")
file(READ "${OUTPUT_DIR}/pure-call-cse.mir.xml" pure_call_cse_mir)
if(NOT pure_call_cse_mir MATCHES
   "type=\"&lt;4 x i32>\" const=\"false\" pure_call_cse=\"closed_world_vector_inputs\"")
  message(FATAL_ERROR "repeated pure vector call was not commoned")
endif()

run_expect_success(
  "vector pure-call LICM MIR" "${COMPILER}" --emit-mir
  "${PURE_CALL_SOURCE}" --mir-pipeline=pure-call-licm -o
  "${OUTPUT_DIR}/pure-call-licm.mir.xml")
file(READ "${OUTPUT_DIR}/pure-call-licm.mir.xml" pure_call_licm_mir)
if(NOT pure_call_licm_mir MATCHES
   "type=\"&lt;4 x i32>\" const=\"false\" pure_call_licm=\"guarded\"")
  message(FATAL_ERROR "loop-invariant pure vector call was not hoisted")
endif()

run_expect_success(
  "simple vector function inline MIR" "${COMPILER}" --emit-mir
  "${PURE_CALL_SOURCE}" --mir-pipeline=inline-simple -o
  "${OUTPUT_DIR}/inline-simple.mir.xml")
file(READ "${OUTPUT_DIR}/inline-simple.mir.xml" inline_simple_mir)
if(inline_simple_mir MATCHES "callee=\"combine\"")
  message(FATAL_ERROR "a simple function with a vector local was not inlined")
endif()

run_expect_success(
  "vector pure-call global barrier MIR" "${COMPILER}" --emit-mir
  "${PURE_CALL_BARRIER_SOURCE}" --mir-pipeline=pure-call-cse -o
  "${OUTPUT_DIR}/pure-call-barrier.mir.xml")
file(READ "${OUTPUT_DIR}/pure-call-barrier.mir.xml" pure_call_barrier_mir)
string(REGEX MATCHALL "callee=\"twice\"" pure_call_barrier_calls
       "${pure_call_barrier_mir}")
list(LENGTH pure_call_barrier_calls pure_call_barrier_count)
if(NOT pure_call_barrier_count EQUAL 2 OR
   pure_call_barrier_mir MATCHES "pure_call_cse=\"")
  message(FATAL_ERROR "a mutable vector global write did not invalidate pure-call CSE")
endif()

run_expect_success(
  "vector LICM MIR" "${COMPILER}" --emit-mir "${LICM_SOURCE}"
  --mir-pipeline=licm-lite -o "${OUTPUT_DIR}/licm.mir.xml")
file(READ "${OUTPUT_DIR}/licm.mir.xml" licm_mir)
if(NOT licm_mir MATCHES
   "name=\"invariant\" type=\"&lt;4 x i32>\" const=\"false\" licm=\"hoisted\"")
  message(FATAL_ERROR "loop-invariant vector local was not hoisted")
endif()
if(licm_mir MATCHES
   "name=\"variant\" type=\"&lt;4 x i32>\" const=\"false\" licm=\"hoisted\"")
  message(FATAL_ERROR "loop-variant vector local was incorrectly hoisted")
endif()

run_expect_success(
  "unoptimized vector LICM CFG" "${COMPILER}" --emit-cfg
  "${LICM_SOURCE}" -O0 --mir-pipeline=dce -o
  "${OUTPUT_DIR}/licm.cfg.o0.xml")
run_expect_success(
  "optimized vector LICM CFG" "${COMPILER}" --emit-cfg
  "${LICM_SOURCE}" -O1 --mir-pipeline=dce -o
  "${OUTPUT_DIR}/licm.cfg.o1.xml")
file(READ "${OUTPUT_DIR}/licm.cfg.o0.xml" licm_cfg_o0)
file(READ "${OUTPUT_DIR}/licm.cfg.o1.xml" licm_cfg_o1)
string(FIND "${licm_cfg_o0}" "= add &lt;4 x i32&gt;" licm_o0_add)
string(FIND "${licm_cfg_o0}" "name=\"while.cond.0\"" licm_o0_header)
string(FIND "${licm_cfg_o1}" "= add &lt;4 x i32&gt;" licm_o1_add)
string(FIND "${licm_cfg_o1}" "name=\"while.cond.0\"" licm_o1_header)
if(licm_o0_add LESS 0 OR licm_o0_header LESS 0 OR
   licm_o1_add LESS 0 OR licm_o1_header LESS 0 OR
   licm_o0_add LESS licm_o0_header OR
   licm_o1_add GREATER licm_o1_header)
  message(FATAL_ERROR "CFG LICM did not move the invariant vector add to the preheader")
endif()

run_expect_success(
  "vector algebraic identity MIR" "${COMPILER}" --emit-mir
  "${CFG_SOURCE}" --mir-pipeline=vector-lane-simplify -o
  "${OUTPUT_DIR}/identity.mir.xml")
file(READ "${OUTPUT_DIR}/identity.mir.xml" identity_mir)
if(NOT identity_mir MATCHES "vector_lane_simplify=\"divide-uniform-one-v1\"" OR
   identity_mir MATCHES "op=\"/\" type=\"&lt;4 x i32>\"")
  message(FATAL_ERROR "uniform vector identity expressions were not simplified")
endif()

run_expect_success(
  "vector constant propagation and folding MIR" "${COMPILER}" --emit-mir
  "${CFG_SOURCE}"
  --mir-pipeline=const-prop,const-fold,const-prop,const-fold,const-prop,const-fold
  -o
  "${OUTPUT_DIR}/constant-vector.mir.xml")
file(READ "${OUTPUT_DIR}/constant-vector.mir.xml" constant_vector_mir)
if(NOT constant_vector_mir MATCHES
       "const_fold=\"vector-binary-lanewise-v1\"" OR
   constant_vector_mir MATCHES "op=\"[+*/-]\" type=\"&lt;4 x i32>\"")
  message(FATAL_ERROR "exact vector constants were not propagated and folded lane-wise")
endif()

run_expect_success(
  "dead vector global MIR" "${COMPILER}" --emit-mir "${CFG_SOURCE}"
  --mir-pipeline=dead-global-store -o
  "${OUTPUT_DIR}/dead-vector-global.mir.xml")
file(READ "${OUTPUT_DIR}/dead-vector-global.mir.xml" dead_vector_global_mir)
if(dead_vector_global_mir MATCHES "discardedVector")
  message(FATAL_ERROR "an unobserved vector global and its pure store were not removed")
endif()

run_expect_success(
  "unoptimized vector CFG" "${COMPILER}" --emit-cfg "${CFG_SOURCE}"
  -O0 --mir-pipeline=dce -o "${OUTPUT_DIR}/cfg.o0.xml")
run_expect_success(
  "optimized vector CFG" "${COMPILER}" --emit-cfg "${CFG_SOURCE}"
  -O1 --mir-pipeline=dce -o "${OUTPUT_DIR}/cfg.o1.xml")
file(READ "${OUTPUT_DIR}/cfg.o0.xml" cfg_o0)
file(READ "${OUTPUT_DIR}/cfg.o1.xml" cfg_o1)
string(REGEX MATCHALL "opcode=\"mul\"" cfg_o0_muls "${cfg_o0}")
string(REGEX MATCHALL "opcode=\"mul\"" cfg_o1_muls "${cfg_o1}")
list(LENGTH cfg_o0_muls cfg_o0_mul_count)
list(LENGTH cfg_o1_muls cfg_o1_mul_count)
if(NOT cfg_o0_mul_count EQUAL 3 OR NOT cfg_o1_mul_count EQUAL 1)
  message(FATAL_ERROR
          "vector CSE/DCE did not reduce three multiplies to one "
          "(O0=${cfg_o0_mul_count}, O1=${cfg_o1_mul_count})")
endif()
if(NOT cfg_o1 MATCHES "opcode=\"insertelement\"" OR
   NOT cfg_o1 MATCHES "opcode=\"extractelement\"")
  message(FATAL_ERROR
          "SCCP must not invent a constant representation for nonzero vectors")
endif()

run_expect_success(
  "unoptimized zero-vector CFG" "${COMPILER}" --emit-cfg "${SCCP_SOURCE}"
  -O0 --mir-pipeline=dce -o "${OUTPUT_DIR}/sccp.o0.xml")
run_expect_success(
  "optimized zero-vector CFG" "${COMPILER}" --emit-cfg "${SCCP_SOURCE}"
  -O1 --mir-pipeline=dce -o "${OUTPUT_DIR}/sccp.o1.xml")
file(READ "${OUTPUT_DIR}/sccp.o0.xml" sccp_o0)
file(READ "${OUTPUT_DIR}/sccp.o1.xml" sccp_o1)
if(NOT sccp_o0 MATCHES "opcode=\"insertelement\"" OR
   NOT sccp_o0 MATCHES "opcode=\"extractelement\"")
  message(FATAL_ERROR
          "zero-vector SCCP input no longer exercises vector construction")
endif()
if(sccp_o1 MATCHES "opcode=\"insertelement\"" OR
   sccp_o1 MATCHES "opcode=\"extractelement\"" OR
   NOT sccp_o1 MATCHES "Terminator kind=\"return\" value=\"0\"")
  message(FATAL_ERROR "SCCP did not collapse the exact zero-vector expression")
endif()

foreach(program IN ITEMS licm cfg sccp pure_call pure_call_barrier)
  if(program STREQUAL "licm")
    set(source "${LICM_SOURCE}")
  elseif(program STREQUAL "cfg")
    set(source "${CFG_SOURCE}")
  elseif(program STREQUAL "sccp")
    set(source "${SCCP_SOURCE}")
  elseif(program STREQUAL "pure_call")
    set(source "${PURE_CALL_SOURCE}")
  else()
    set(source "${PURE_CALL_BARRIER_SOURCE}")
  endif()
  run_expect_success(
    "${program} Linux assembly" "${COMPILER}" -S "${source}" -O1
    -o "${OUTPUT_DIR}/${program}.linux.s")
  run_expect_success(
    "${program} Apple assembly" "${COMPILER}" -S "${source}" -O1
    --target=apple-silicon -o "${OUTPUT_DIR}/${program}.apple.s")
  if(ENABLE_CLANG_CHECK)
    run_expect_success(
      "${program} Linux assembly parser" "${CLANG}"
      --target=aarch64-linux-gnu -c "${OUTPUT_DIR}/${program}.linux.s"
      -o "${OUTPUT_DIR}/${program}.linux.o")
    if(HOST_APPLE)
      run_expect_success(
        "${program} Apple executable link" "${CLANG}"
        "${OUTPUT_DIR}/${program}.apple.s" -o
        "${OUTPUT_DIR}/${program}.apple.exe")
      run_expect_success(
        "${program} Apple executable" "${OUTPUT_DIR}/${program}.apple.exe")
    endif()
  endif()
endforeach()
