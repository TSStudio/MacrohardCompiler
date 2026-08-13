if(NOT DEFINED COMPILER OR NOT DEFINED SOURCE OR NOT DEFINED REJECT_SOURCE OR
   NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "vector frontend test is missing required paths")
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

run_expect_success("vector semantic check" "${COMPILER}" --check "${SOURCE}")
run_expect_success("vector AST" "${COMPILER}" --parse "${SOURCE}" -o
                   "${OUTPUT_DIR}/vector.ast.xml")
run_expect_success("vector MIR" "${COMPILER}" --emit-mir "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector.mir.xml")
run_expect_success("vector CFG" "${COMPILER}" --emit-cfg "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector.cfg.xml")
run_expect_success("vector LLVM" "${COMPILER}" --emit-llvm "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector.ll")
run_expect_success("vector Linux assembly" "${COMPILER}" -S "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector.linux.s")
run_expect_success("vector Apple assembly" "${COMPILER}" -S "${SOURCE}" -O0
                   --target=apple-silicon -o "${OUTPUT_DIR}/vector.apple.s")
run_expect_success("vector optimized assembly" "${COMPILER}" -S "${SOURCE}" -O1 -o
                   "${OUTPUT_DIR}/vector.o1.s")

file(READ "${OUTPUT_DIR}/vector.ast.xml" ast)
foreach(type "@fixed-vector:i32:4" "@fixed-vector:f32:2")
  if(NOT ast MATCHES "${type}")
    message(FATAL_ERROR "AST is missing canonical type encoding: ${type}")
  endif()
endforeach()

if(ENABLE_CLANG_CHECK)
  run_expect_success("LLVM parser" "${CLANG}" --target=aarch64-linux-gnu -x ir -c
                     "${OUTPUT_DIR}/vector.ll" -o "${OUTPUT_DIR}/vector.ll.o")
  run_expect_success("Linux assembly parser" "${CLANG}" --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector.linux.s" -o
                     "${OUTPUT_DIR}/vector.linux.o")
  run_expect_success("optimized Linux assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c "${OUTPUT_DIR}/vector.o1.s" -o
                     "${OUTPUT_DIR}/vector.o1.o")
  if(HOST_APPLE)
    run_expect_success("Apple assembly parser" "${CLANG}" -c
                       "${OUTPUT_DIR}/vector.apple.s" -o
                       "${OUTPUT_DIR}/vector.apple.o")
    run_expect_success("Apple vector executable link" "${CLANG}"
                       "${OUTPUT_DIR}/vector.apple.s" -o
                       "${OUTPUT_DIR}/vector.apple.exe")
    run_expect_success("Apple vector executable" "${OUTPUT_DIR}/vector.apple.exe")
  endif()
endif()

file(READ "${OUTPUT_DIR}/vector.mir.xml" mir)
foreach(marker "VectorConstruct" "VectorSplat" "VectorExtract" "VectorInsert")
  if(NOT mir MATCHES "<${marker}")
    message(FATAL_ERROR "MIR is missing ${marker}")
  endif()
endforeach()

file(READ "${OUTPUT_DIR}/vector.linux.s" assembly)
foreach(pattern "add v" "mul v" "fadd v" "fdiv v" "umov w" ".s\\[1\\]")
  if(NOT assembly MATCHES "${pattern}")
    message(FATAL_ERROR "assembly is missing expected pattern: ${pattern}")
  endif()
endforeach()

execute_process(
  COMMAND "${COMPILER}" --check "${REJECT_SOURCE}"
  RESULT_VARIABLE reject_status
  OUTPUT_VARIABLE reject_stdout
  ERROR_VARIABLE reject_stderr)
if(reject_status EQUAL 0 OR NOT reject_stderr MATCHES "lane index is out of range")
  message(FATAL_ERROR
          "out-of-range vector lane was not rejected correctly\n${reject_stdout}\n${reject_stderr}")
endif()
