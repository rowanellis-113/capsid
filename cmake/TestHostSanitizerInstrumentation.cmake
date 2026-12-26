if(NOT DEFINED WORKERLET_COMPILE_COMMANDS OR
   NOT EXISTS "${WORKERLET_COMPILE_COMMANDS}")
    message(FATAL_ERROR "Host compile_commands.json is missing")
endif()
if(NOT WORKERLET_NODE_EXECUTABLE)
    find_program(WORKERLET_NODE_EXECUTABLE NAMES node REQUIRED)
endif()
get_filename_component(
    WORKERLET_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
execute_process(
    COMMAND "${WORKERLET_NODE_EXECUTABLE}"
        "${WORKERLET_SOURCE_ROOT}/tests/audit-host-sanitizers.mjs"
        --compile-commands "${WORKERLET_COMPILE_COMMANDS}"
        --source-root "${WORKERLET_SOURCE_ROOT}"
        --asan "${WORKERLET_EXPECT_ASAN}"
        --ubsan "${WORKERLET_EXPECT_UBSAN}"
        --tsan "${WORKERLET_EXPECT_TSAN}"
        --fuzzers "${WORKERLET_EXPECT_FUZZERS}"
        --vendor-root "${WORKERLET_VENDOR_ROOT}"
        --worker-writer-fixture "${WORKERLET_WORKER_WRITER_FIXTURE}"
        --worker-timeout-writer-fixture "${WORKERLET_WORKER_TIMEOUT_WRITER_FIXTURE}"
    RESULT_VARIABLE WORKERLET_AUDIT_EXIT
    OUTPUT_VARIABLE WORKERLET_AUDIT_OUTPUT
    ERROR_VARIABLE WORKERLET_AUDIT_ERROR)
if(NOT WORKERLET_AUDIT_EXIT EQUAL 0)
    message(FATAL_ERROR
        "Sanitizer compile audit failed (${WORKERLET_AUDIT_EXIT}):\n"
        "${WORKERLET_AUDIT_OUTPUT}${WORKERLET_AUDIT_ERROR}")
endif()
message(STATUS "${WORKERLET_AUDIT_OUTPUT}")
