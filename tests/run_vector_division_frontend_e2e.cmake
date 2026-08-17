if(NOT DEFINED COMPILER OR NOT DEFINED SOURCE OR NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "vector division frontend test is missing required paths")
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

run_expect_success("semantic check" "${COMPILER}" --check "${SOURCE}")
run_expect_success("MIR" "${COMPILER}" --emit-mir "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-division.mir.xml")
run_expect_success("CFG" "${COMPILER}" --emit-cfg "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-division.cfg.xml")
run_expect_success("LLVM" "${COMPILER}" --emit-llvm "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-division.ll")
run_expect_success("Linux assembly" "${COMPILER}" -S "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-division.linux.s")
run_expect_success("Apple assembly" "${COMPILER}" -S "${SOURCE}" -O0
                   --target=apple-silicon -o
                   "${OUTPUT_DIR}/vector-division.apple.s")
run_expect_success("optimized assembly" "${COMPILER}" -S "${SOURCE}" -O1 -o
                   "${OUTPUT_DIR}/vector-division.o1.s")

file(READ "${OUTPUT_DIR}/vector-division.cfg.xml" cfg)
file(READ "${OUTPUT_DIR}/vector-division.ll" llvm)
file(READ "${OUTPUT_DIR}/vector-division.linux.s" assembly)
if(NOT cfg MATCHES "fixed_vector_sdiv_const_i32" OR
   NOT llvm MATCHES "sdiv <4 x i32>" OR
   NOT llvm MATCHES "sdiv i32" OR
   NOT assembly MATCHES "smull" OR
   NOT assembly MATCHES "sshr" OR
   NOT assembly MATCHES "sdiv")
  message(FATAL_ERROR
          "integer vector division did not exercise constant and scalar fallback paths")
endif()
string(REGEX MATCHALL "fixed_vector_sdiv_const_i32" constant_divisions "${cfg}")
list(LENGTH constant_divisions constant_division_count)
string(REGEX MATCHALL "  sdiv " scalar_divisions "${assembly}")
list(LENGTH scalar_divisions scalar_division_count)
if(NOT constant_division_count EQUAL 7 OR NOT scalar_division_count EQUAL 12)
  message(FATAL_ERROR
          "constant vector divisions fell back to scalar sdiv unexpectedly")
endif()

if(ENABLE_CLANG_CHECK)
  run_expect_success("LLVM parser" "${CLANG}" --target=aarch64-linux-gnu -x ir
                     -c "${OUTPUT_DIR}/vector-division.ll" -o
                     "${OUTPUT_DIR}/vector-division.ll.o")
  run_expect_success("Linux assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector-division.linux.s" -o
                     "${OUTPUT_DIR}/vector-division.linux.o")
  run_expect_success("optimized assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector-division.o1.s" -o
                     "${OUTPUT_DIR}/vector-division.o1.o")
  if(HOST_APPLE)
    run_expect_success("Apple executable link" "${CLANG}"
                       "${OUTPUT_DIR}/vector-division.apple.s" -o
                       "${OUTPUT_DIR}/vector-division.apple.exe")
    run_expect_success("Apple executable"
                       "${OUTPUT_DIR}/vector-division.apple.exe")
  endif()
endif()
