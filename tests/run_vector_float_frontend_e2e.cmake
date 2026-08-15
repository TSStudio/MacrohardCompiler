if(NOT DEFINED COMPILER OR NOT DEFINED SOURCE OR NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "float vector frontend test is missing required paths")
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

run_expect_success("float vector semantic check" "${COMPILER}" --check "${SOURCE}")
run_expect_success("float vector AST" "${COMPILER}" --parse "${SOURCE}" -o
                   "${OUTPUT_DIR}/vector.ast.xml")
run_expect_success("float vector MIR" "${COMPILER}" --emit-mir "${SOURCE}" -O0
                   -o "${OUTPUT_DIR}/vector.mir.xml")
run_expect_success("float vector CFG" "${COMPILER}" --emit-cfg "${SOURCE}" -O0
                   -o "${OUTPUT_DIR}/vector.cfg.xml")
run_expect_success("float vector Linux assembly" "${COMPILER}" -S "${SOURCE}"
                   -O0 -o "${OUTPUT_DIR}/vector.linux.s")

file(READ "${OUTPUT_DIR}/vector.ast.xml" ast)
if(NOT ast MATCHES "@fixed-vector:f32:")
  message(FATAL_ERROR "AST is missing canonical float vector type encoding")
endif()

file(READ "${OUTPUT_DIR}/vector.linux.s" assembly)
foreach(pattern "fmul v" "fadd v" "fdiv v")
  if(NOT assembly MATCHES "${pattern}")
    message(FATAL_ERROR "assembly is missing expected pattern: ${pattern}")
  endif()
endforeach()

if(ENABLE_CLANG_CHECK)
  run_expect_success("float vector Linux assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector.linux.s" -o
                     "${OUTPUT_DIR}/vector.linux.o")
endif()
