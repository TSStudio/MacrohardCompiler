if(NOT DEFINED COMPILER OR NOT DEFINED SOURCE OR NOT DEFINED REJECT_LANE_SOURCE OR
   NOT DEFINED REJECT_INIT_SOURCE OR NOT DEFINED OUTPUT_DIR)
  message(FATAL_ERROR "finals vector surface test is missing required paths")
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

run_expect_success("surface semantic check" "${COMPILER}" --check "${SOURCE}")
run_expect_success("surface AST" "${COMPILER}" --parse "${SOURCE}" -o
                   "${OUTPUT_DIR}/surface.ast.xml")
run_expect_success("surface MIR" "${COMPILER}" --emit-mir "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/surface.mir.xml")
run_expect_success("surface CFG" "${COMPILER}" --emit-cfg "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/surface.cfg.xml")
run_expect_success("surface LLVM" "${COMPILER}" --emit-llvm "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/surface.ll")
run_expect_success("surface Linux assembly" "${COMPILER}" -S "${SOURCE}" -O0 -o
                   "${OUTPUT_DIR}/surface.linux.s")
run_expect_success("surface Apple assembly" "${COMPILER}" -S "${SOURCE}" -O0
                   --target=apple-silicon -o "${OUTPUT_DIR}/surface.apple.s")
run_expect_success("surface optimized assembly" "${COMPILER}" -S "${SOURCE}" -O1 -o
                   "${OUTPUT_DIR}/surface.o1.s")

file(READ "${OUTPUT_DIR}/surface.ast.xml" ast)
if(NOT ast MATCHES "vectorMember")
  message(FATAL_ERROR "AST is missing the swizzle-to-lane marker")
endif()

file(READ "${OUTPUT_DIR}/surface.mir.xml" mir)
foreach(marker "VectorConstruct" "VectorExtract" "VectorInsert")
  if(NOT mir MATCHES "<${marker}")
    message(FATAL_ERROR "MIR is missing ${marker}")
  endif()
endforeach()

file(READ "${OUTPUT_DIR}/surface.cfg.xml" cfg)
foreach(marker "alloca" "getelementptr" "insertelement" "extractelement")
  if(NOT cfg MATCHES "${marker}")
    message(FATAL_ERROR "CFG is missing ${marker}")
  endif()
endforeach()
if(NOT cfg MATCHES "getelementptr inbounds i32, ptr %[a-zA-Z0-9]+, i32 %")
  message(FATAL_ERROR "CFG is missing the runtime-indexed dynamic lane fallback")
endif()

function(run_expect_reject label source pattern)
  execute_process(
    COMMAND "${COMPILER}" --check "${source}"
    RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr)
  if(status EQUAL 0 OR NOT stderr MATCHES "${pattern}")
    message(FATAL_ERROR "${label} was not rejected correctly\n${stdout}\n${stderr}")
  endif()
endfunction()

run_expect_reject("out-of-range lane" "${REJECT_LANE_SOURCE}"
                  "vector lane index is out of range")
run_expect_reject("wrong initializer width" "${REJECT_INIT_SOURCE}"
                  "vector initializer lane count does not match target type")

if(ENABLE_CLANG_CHECK)
  run_expect_success("surface LLVM parser" "${CLANG}" --target=aarch64-linux-gnu
                     -x ir -c "${OUTPUT_DIR}/surface.ll" -o
                     "${OUTPUT_DIR}/surface.ll.o")
  run_expect_success("surface Linux assembly parser" "${CLANG}"
                     --target=aarch64-linux-gnu -c
                     "${OUTPUT_DIR}/surface.linux.s" -o
                     "${OUTPUT_DIR}/surface.linux.o")
  if(HOST_APPLE)
    run_expect_success("surface Apple assembly parser" "${CLANG}" -c
                       "${OUTPUT_DIR}/surface.apple.s" -o
                       "${OUTPUT_DIR}/surface.apple.o")
    run_expect_success("surface Apple executable link" "${CLANG}"
                       "${OUTPUT_DIR}/surface.apple.s" -o
                       "${OUTPUT_DIR}/surface.apple.exe")
    run_expect_success("surface Apple executable"
                       "${OUTPUT_DIR}/surface.apple.exe")
  endif()
endif()
