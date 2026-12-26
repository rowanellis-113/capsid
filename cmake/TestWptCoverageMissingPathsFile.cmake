# Negative control for AuditWptCoverage.cmake.
#
# Once the caller explicitly supplies WORKERLET_WPT_REGISTERED_PATHS_FILE, silently
# falling back to the count-only audit when that file is absent defeats the
# path-level coverage guarantee.

foreach(WORKERLET_REQUIRED_INPUT
        WORKERLET_WPT_AUDIT_SCRIPT
        WORKERLET_WPT_MANIFEST
        WORKERLET_TEST_WORK_DIR)
    if(NOT DEFINED ${WORKERLET_REQUIRED_INPUT})
        message(FATAL_ERROR "${WORKERLET_REQUIRED_INPUT} is required")
    endif()
endforeach()

file(READ "${WORKERLET_WPT_MANIFEST}" WORKERLET_MANIFEST_JSON)
string(JSON WORKERLET_EXECUTED_COUNT ERROR_VARIABLE WORKERLET_JSON_ERROR
    LENGTH "${WORKERLET_MANIFEST_JSON}" executedProfile)
if(WORKERLET_JSON_ERROR OR WORKERLET_EXECUTED_COUNT LESS 1)
    message(FATAL_ERROR
        "cannot build the WPT missing-path-file negative control: "
        "${WORKERLET_JSON_ERROR}")
endif()

file(MAKE_DIRECTORY "${WORKERLET_TEST_WORK_DIR}")
set(WORKERLET_MISSING_PATHS_FILE
    "${WORKERLET_TEST_WORK_DIR}/deliberately-missing-registered-paths.txt")
file(REMOVE "${WORKERLET_MISSING_PATHS_FILE}")

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DWORKERLET_WPT_MANIFEST=${WORKERLET_WPT_MANIFEST}"
        "-DWORKERLET_WPT_REGISTERED_COUNT=${WORKERLET_EXECUTED_COUNT}"
        "-DWORKERLET_WPT_REGISTERED_PATHS_FILE=${WORKERLET_MISSING_PATHS_FILE}"
        -P "${WORKERLET_WPT_AUDIT_SCRIPT}"
    RESULT_VARIABLE WORKERLET_AUDIT_RESULT
    OUTPUT_VARIABLE WORKERLET_AUDIT_OUTPUT
    ERROR_VARIABLE WORKERLET_AUDIT_ERROR
)

if(WORKERLET_AUDIT_RESULT EQUAL 0)
    message(FATAL_ERROR
        "WPT coverage audit accepted an explicitly supplied registered-path "
        "file that does not exist; it must not fall back to count-only "
        "validation")
endif()

message(STATUS
    "WPT coverage audit rejected a missing registered-path file")
