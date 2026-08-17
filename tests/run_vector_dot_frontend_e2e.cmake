if(NOT DEFINED COMPILER OR NOT DEFINED INT_SOURCE OR
   NOT DEFINED REJECT_SOURCE OR NOT DEFINED INACTIVE_SOURCE OR
   NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "vector dot frontend test is missing required paths")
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

function(check_dot_case label source prefix mir_opcode multiply reduce)
  run_expect_success("${label} semantic check" "${COMPILER}" --check "${source}")
  run_expect_success("${label} AST" "${COMPILER}" --parse "${source}" -o
                     "${OUTPUT_DIR}/${prefix}.ast.xml")
  run_expect_success("${label} MIR" "${COMPILER}" --emit-mir "${source}" -O0 -o
                     "${OUTPUT_DIR}/${prefix}.mir.xml")
  run_expect_success("${label} CFG" "${COMPILER}" --emit-cfg "${source}" -O0 -o
                     "${OUTPUT_DIR}/${prefix}.cfg.xml")
  run_expect_success("${label} LLVM" "${COMPILER}" --emit-llvm "${source}" -O0 -o
                     "${OUTPUT_DIR}/${prefix}.ll")
  run_expect_success("${label} Linux assembly" "${COMPILER}" -S "${source}" -O0 -o
                     "${OUTPUT_DIR}/${prefix}.linux.s")
  run_expect_success("${label} Apple assembly" "${COMPILER}" -S "${source}" -O0
                     --target=apple-silicon -o
                     "${OUTPUT_DIR}/${prefix}.apple.s")
  run_expect_success("${label} optimized assembly" "${COMPILER}" -S "${source}"
                     -O1 -o "${OUTPUT_DIR}/${prefix}.o1.s")

  file(READ "${OUTPUT_DIR}/${prefix}.ast.xml" ast)
  file(READ "${OUTPUT_DIR}/${prefix}.mir.xml" mir)
  file(READ "${OUTPUT_DIR}/${prefix}.cfg.xml" cfg)
  file(READ "${OUTPUT_DIR}/${prefix}.linux.s" assembly)
  if(NOT ast MATCHES "VectorDotExpr" OR NOT mir MATCHES "<VectorDot" OR
     NOT cfg MATCHES "${mir_opcode}" OR NOT assembly MATCHES "${multiply}" OR
     NOT assembly MATCHES "${reduce}")
    message(FATAL_ERROR "${label} did not survive every lowering stage")
  endif()

  if(ENABLE_CLANG_CHECK)
    run_expect_success("${label} LLVM parser" "${CLANG}" --target=aarch64-linux-gnu
                       -x ir -c "${OUTPUT_DIR}/${prefix}.ll" -o
                       "${OUTPUT_DIR}/${prefix}.ll.o")
    run_expect_success("${label} Linux assembly parser" "${CLANG}"
                       --target=aarch64-linux-gnu -c
                       "${OUTPUT_DIR}/${prefix}.linux.s" -o
                       "${OUTPUT_DIR}/${prefix}.linux.o")
    run_expect_success("${label} optimized assembly parser" "${CLANG}"
                       --target=aarch64-linux-gnu -c
                       "${OUTPUT_DIR}/${prefix}.o1.s" -o
                       "${OUTPUT_DIR}/${prefix}.o1.o")
    if(HOST_APPLE)
      run_expect_success("${label} Apple executable link" "${CLANG}"
                         "${OUTPUT_DIR}/${prefix}.apple.s" -o
                         "${OUTPUT_DIR}/${prefix}.apple.exe")
      run_expect_success("${label} Apple executable"
                         "${OUTPUT_DIR}/${prefix}.apple.exe")
    endif()
  endif()
endfunction()

check_dot_case("integer vector dot" "${INT_SOURCE}" "dot-i32"
               "fixed_vector_dot_i32" "mul v" "addv")
if(DEFINED FLOAT_SOURCE AND EXISTS "${FLOAT_SOURCE}")
  check_dot_case("floating vector dot" "${FLOAT_SOURCE}" "dot-f32"
                 "fixed_vector_dot_f32" "fmul v" "faddp")
endif()

execute_process(
  COMMAND "${COMPILER}" --check "${INACTIVE_SOURCE}"
  RESULT_VARIABLE inactive_status
  OUTPUT_VARIABLE inactive_stdout
  ERROR_VARIABLE inactive_stderr)
if(inactive_status EQUAL 0)
  message(FATAL_ERROR
          "inactive dot-product spelling was accepted\n${inactive_stdout}\n${inactive_stderr}")
endif()

execute_process(
  COMMAND "${COMPILER}" --check "${REJECT_SOURCE}"
  RESULT_VARIABLE reject_status
  OUTPUT_VARIABLE reject_stdout
  ERROR_VARIABLE reject_stderr)
if(reject_status EQUAL 0 OR
   NOT reject_stderr MATCHES "vector dot product requires vector operands")
  message(FATAL_ERROR
          "scalar dot product was not rejected correctly\n${reject_stdout}\n${reject_stderr}")
endif()
