# Negative control for AuditWptCoverage.cmake.
#
# The registered path set differs from executedProfile by exactly one entry but
# retains the same count. A count-only audit incorrectly accepts this fixture.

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
        "cannot build the WPT coverage negative control: ${WORKERLET_JSON_ERROR}")
endif()

set(WORKERLET_REGISTERED_PATHS "")
math(EXPR WORKERLET_EXECUTED_LAST "${WORKERLET_EXECUTED_COUNT} - 1")
foreach(WORKERLET_INDEX RANGE 0 ${WORKERLET_EXECUTED_LAST})
    string(JSON WORKERLET_PATH GET
        "${WORKERLET_MANIFEST_JSON}" executedProfile ${WORKERLET_INDEX})
    list(APPEND WORKERLET_REGISTERED_PATHS "${WORKERLET_PATH}")
endforeach()
list(REMOVE_AT WORKERLET_REGISTERED_PATHS 0)
list(INSERT WORKERLET_REGISTERED_PATHS 0
    "synthetic/equal-count-substitution.any.js")

file(MAKE_DIRECTORY "${WORKERLET_TEST_WORK_DIR}")
set(WORKERLET_REGISTERED_PATHS_FILE
    "${WORKERLET_TEST_WORK_DIR}/wpt-equal-count-substitution.txt")
string(REPLACE ";" "\n" WORKERLET_REGISTERED_PATHS_TEXT
    "${WORKERLET_REGISTERED_PATHS}")
file(WRITE "${WORKERLET_REGISTERED_PATHS_FILE}"
    "${WORKERLET_REGISTERED_PATHS_TEXT}\n")

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DWORKERLET_WPT_MANIFEST=${WORKERLET_WPT_MANIFEST}"
        "-DWORKERLET_WPT_REGISTERED_COUNT=${WORKERLET_EXECUTED_COUNT}"
        "-DWORKERLET_WPT_REGISTERED_PATHS_FILE=${WORKERLET_REGISTERED_PATHS_FILE}"
        -P "${WORKERLET_WPT_AUDIT_SCRIPT}"
    RESULT_VARIABLE WORKERLET_AUDIT_RESULT
    OUTPUT_VARIABLE WORKERLET_AUDIT_OUTPUT
    ERROR_VARIABLE WORKERLET_AUDIT_ERROR
)

if(WORKERLET_AUDIT_RESULT EQUAL 0)
    message(FATAL_ERROR
        "WPT coverage audit accepted an equal-count path substitution; "
        "it must compare the exact registered path set, not only its length")
endif()

set(WORKERLET_AUDIT_DIAGNOSTIC "${WORKERLET_AUDIT_OUTPUT}\n${WORKERLET_AUDIT_ERROR}")
if(NOT WORKERLET_AUDIT_DIAGNOSTIC MATCHES "WPT coverage drift")
    message(FATAL_ERROR
        "WPT coverage audit failed for an unrelated reason:\n"
        "${WORKERLET_AUDIT_DIAGNOSTIC}")
endif()

message(STATUS
    "WPT coverage audit rejected an equal-count path substitution")
