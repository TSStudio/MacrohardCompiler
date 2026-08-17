if(NOT DEFINED COMPILER OR NOT DEFINED SOURCE OR NOT DEFINED OUTPUT_DIR OR
   NOT DEFINED EXPECT_CONVERSIONS)
  message(FATAL_ERROR
          "vector implicit-conversion test is missing required arguments")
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

if(NOT EXPECT_CONVERSIONS)
  execute_process(
    COMMAND "${COMPILER}" --check "${SOURCE}"
    RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr)
  if(status EQUAL 0)
    message(FATAL_ERROR
            "disabled vector implicit conversions were accepted\n${stdout}\n${stderr}")
  endif()
  return()
endif()

run_expect_success("semantic check" "${COMPILER}" --check "${SOURCE}")
run_expect_success("MIR" "${COMPILER}" --emit-mir "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-conversion.mir.xml")
run_expect_success("CFG" "${COMPILER}" --emit-cfg "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-conversion.cfg.xml")
run_expect_success("LLVM" "${COMPILER}" --emit-llvm "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-conversion.ll")
run_expect_success("Linux assembly" "${COMPILER}" -S "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/vector-conversion.linux.s")
run_expect_success("Apple assembly" "${COMPILER}" -S "${SOURCE}" -O0
                   --target=apple-silicon -o
                   "${OUTPUT_DIR}/vector-conversion.apple.s")
run_expect_success("optimized assembly" "${COMPILER}" -S "${SOURCE}" -O1 -o
                   "${OUTPUT_DIR}/vector-conversion.o1.s")
run_expect_success("optimized LLVM" "${COMPILER}" --emit-llvm "${SOURCE}" -O1
                   -o "${OUTPUT_DIR}/vector-conversion.o1.ll")

file(READ "${OUTPUT_DIR}/vector-conversion.cfg.xml" cfg)
file(READ "${OUTPUT_DIR}/vector-conversion.ll" llvm)
file(READ "${OUTPUT_DIR}/vector-conversion.linux.s" assembly)
if(NOT cfg MATCHES "sitofp" OR NOT cfg MATCHES "fptosi" OR
   NOT llvm MATCHES "sitofp <4 x i32>" OR
   NOT llvm MATCHES "fptosi <4 x float>" OR
   NOT assembly MATCHES "scvtf v[0-9]+\\.4s" OR
   NOT assembly MATCHES "fcvtzs v[0-9]+\\.4s")
  message(FATAL_ERROR
          "vector implicit conversions did not survive every lowering stage")
endif()

if(ENABLE_CLANG_CHECK)
  run_expect_success("LLVM parser" "${CLANG}" --target=aarch64-linux-gnu -x ir
                     -c "${OUTPUT_DIR}/vector-conversion.ll" -o
                     "${OUTPUT_DIR}/vector-conversion.ll.o")
  run_expect_success("optimized LLVM parser" "${CLANG}"
                     --target=aarch64-linux-gnu -x ir -c
                     "${OUTPUT_DIR}/vector-conversion.o1.ll" -o
                     "${OUTPUT_DIR}/vector-conversion.o1.ll.o")
  run_expect_success("Linux assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector-conversion.linux.s" -o
                     "${OUTPUT_DIR}/vector-conversion.linux.o")
  run_expect_success("optimized assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/vector-conversion.o1.s" -o
                     "${OUTPUT_DIR}/vector-conversion.o1.o")
  if(HOST_APPLE)
    run_expect_success("Apple executable link" "${CLANG}"
                       "${OUTPUT_DIR}/vector-conversion.apple.s" -o
                       "${OUTPUT_DIR}/vector-conversion.apple.exe")
    run_expect_success("Apple executable"
                       "${OUTPUT_DIR}/vector-conversion.apple.exe")
  endif()
endif()
