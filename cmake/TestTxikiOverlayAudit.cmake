# Negative controls for the txiki.js overlay integrity audit.
#
# These controls verify that the audit is connected to the stamp consumed by
# the build and that PrepareTxiki.cmake is part of the same fingerprint. They
# intentionally avoid prescribing the fingerprint serialization or hash
# algorithm.

foreach(WORKERLET_REQUIRED_INPUT
        WORKERLET_TXIKI_AUDIT_SCRIPT
        WORKERLET_TXIKI_VENDOR
        WORKERLET_TXIKI_PATCH_DIR
        WORKERLET_TXIKI_OVERLAY_STAMP
        WORKERLET_TXIKI_PREPARE_SCRIPT
        WORKERLET_TEST_WORK_DIR)
    if(NOT DEFINED ${WORKERLET_REQUIRED_INPUT})
        message(FATAL_ERROR "${WORKERLET_REQUIRED_INPUT} is required")
    endif()
endforeach()

foreach(WORKERLET_REQUIRED_FILE
        WORKERLET_TXIKI_AUDIT_SCRIPT
        WORKERLET_TXIKI_OVERLAY_STAMP
        WORKERLET_TXIKI_PREPARE_SCRIPT)
    if(NOT EXISTS "${${WORKERLET_REQUIRED_FILE}}")
        message(FATAL_ERROR
            "${WORKERLET_REQUIRED_FILE} does not exist: "
            "${${WORKERLET_REQUIRED_FILE}}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORKERLET_TEST_WORK_DIR}")
set(WORKERLET_BOGUS_STAMP "${WORKERLET_TEST_WORK_DIR}/bogus-overlay-key")
file(WRITE "${WORKERLET_BOGUS_STAMP}" "deliberately-not-the-overlay-key\n")

set(WORKERLET_DETACHED_OVERLAY
    "${WORKERLET_TEST_WORK_DIR}/detached-overlay")
file(REMOVE_RECURSE "${WORKERLET_DETACHED_OVERLAY}")
file(MAKE_DIRECTORY "${WORKERLET_DETACHED_OVERLAY}")
set(WORKERLET_DETACHED_STAMP
    "${WORKERLET_DETACHED_OVERLAY}/.workerlet-overlay-key")
configure_file(
    "${WORKERLET_TXIKI_OVERLAY_STAMP}"
    "${WORKERLET_DETACHED_STAMP}"
    COPYONLY)

get_filename_component(
    WORKERLET_REAL_OVERLAY "${WORKERLET_TXIKI_OVERLAY_STAMP}" DIRECTORY)
# Patching either dependency through a symlink would modify the vendor checkout.
foreach(dep IN ITEMS miniz sqlite3)
    if(NOT IS_DIRECTORY "${WORKERLET_REAL_OVERLAY}/deps/${dep}"
       OR IS_SYMLINK "${WORKERLET_REAL_OVERLAY}/deps/${dep}")
        message(FATAL_ERROR "patched ${dep} overlay requires private copy-on-write storage")
    endif()
endforeach()
set(WORKERLET_TAMPERED_OVERLAY
    "${WORKERLET_TEST_WORK_DIR}/tampered-overlay")
file(REMOVE_RECURSE "${WORKERLET_TAMPERED_OVERLAY}")
file(MAKE_DIRECTORY "${WORKERLET_TAMPERED_OVERLAY}")
file(GLOB WORKERLET_PATCH_FILES "${WORKERLET_TXIKI_PATCH_DIR}/*.patch")
list(SORT WORKERLET_PATCH_FILES)
set(WORKERLET_PATCHED_PATHS "")
foreach(WORKERLET_PATCH_FILE IN LISTS WORKERLET_PATCH_FILES)
    file(STRINGS "${WORKERLET_PATCH_FILE}" WORKERLET_PATCH_HEADERS
        REGEX "^\\+\\+\\+ b/")
    foreach(WORKERLET_PATCH_HEADER IN LISTS WORKERLET_PATCH_HEADERS)
        string(REGEX REPLACE "^\\+\\+\\+ b/([^ \t]+).*$" "\\1"
            WORKERLET_PATCHED_PATH "${WORKERLET_PATCH_HEADER}")
        list(APPEND WORKERLET_PATCHED_PATHS "${WORKERLET_PATCHED_PATH}")
    endforeach()
endforeach()
list(REMOVE_DUPLICATES WORKERLET_PATCHED_PATHS)
list(SORT WORKERLET_PATCHED_PATHS)
foreach(WORKERLET_PATCHED_PATH IN LISTS WORKERLET_PATCHED_PATHS)
    get_filename_component(
        WORKERLET_PATCHED_PARENT "${WORKERLET_PATCHED_PATH}" DIRECTORY)
    file(MAKE_DIRECTORY
        "${WORKERLET_TAMPERED_OVERLAY}/${WORKERLET_PATCHED_PARENT}")
    configure_file(
        "${WORKERLET_REAL_OVERLAY}/${WORKERLET_PATCHED_PATH}"
        "${WORKERLET_TAMPERED_OVERLAY}/${WORKERLET_PATCHED_PATH}"
        COPYONLY)
endforeach()
configure_file(
    "${WORKERLET_TXIKI_OVERLAY_STAMP}"
    "${WORKERLET_TAMPERED_OVERLAY}/.workerlet-overlay-key"
    COPYONLY)
list(GET WORKERLET_PATCHED_PATHS 0 WORKERLET_TAMPERED_PATH)
file(APPEND
    "${WORKERLET_TAMPERED_OVERLAY}/${WORKERLET_TAMPERED_PATH}"
    "\n# overlay manifest negative control\n")

file(READ "${WORKERLET_TXIKI_PREPARE_SCRIPT}" WORKERLET_PREPARE_CONTENT)
set(WORKERLET_CHANGED_PREPARE
    "${WORKERLET_TEST_WORK_DIR}/PrepareTxiki.changed.cmake")
file(WRITE "${WORKERLET_CHANGED_PREPARE}"
    "${WORKERLET_PREPARE_CONTENT}\n# overlay-key negative control\n")

set(WORKERLET_NEGATIVE_CONTROL_FAILURES "")

function(workerlet_expect_overlay_rejection WORKERLET_LABEL WORKERLET_STAMP WORKERLET_PREPARE)
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DWORKERLET_TXIKI_VENDOR=${WORKERLET_TXIKI_VENDOR}"
            "-DWORKERLET_TXIKI_PATCH_DIR=${WORKERLET_TXIKI_PATCH_DIR}"
            "-DWORKERLET_TXIKI_EXPECTED_TAG=v26.11.0"
            "-DWORKERLET_TXIKI_OVERLAY_STAMP=${WORKERLET_STAMP}"
            "-DWORKERLET_TXIKI_PREPARE_SCRIPT=${WORKERLET_PREPARE}"
            "-DWORKERLET_TXIKI_PROBE_DIR=${WORKERLET_TEST_WORK_DIR}/audit-probe"
            -P "${WORKERLET_TXIKI_AUDIT_SCRIPT}"
        RESULT_VARIABLE WORKERLET_AUDIT_RESULT
        OUTPUT_VARIABLE WORKERLET_AUDIT_OUTPUT
        ERROR_VARIABLE WORKERLET_AUDIT_ERROR
    )

    if(WORKERLET_AUDIT_RESULT EQUAL 0)
        list(APPEND WORKERLET_NEGATIVE_CONTROL_FAILURES
            "${WORKERLET_LABEL}: audit unexpectedly succeeded")
    else()
        set(WORKERLET_AUDIT_DIAGNOSTIC
            "${WORKERLET_AUDIT_OUTPUT}\n${WORKERLET_AUDIT_ERROR}")
        if(NOT WORKERLET_AUDIT_DIAGNOSTIC MATCHES "[Oo]verlay")
            list(APPEND WORKERLET_NEGATIVE_CONTROL_FAILURES
                "${WORKERLET_LABEL}: audit failed for an unrelated reason")
        endif()
    endif()

    set(WORKERLET_NEGATIVE_CONTROL_FAILURES
        "${WORKERLET_NEGATIVE_CONTROL_FAILURES}" PARENT_SCOPE)
endfunction()

workerlet_expect_overlay_rejection(
    "bogus stamp"
    "${WORKERLET_BOGUS_STAMP}"
    "${WORKERLET_TXIKI_PREPARE_SCRIPT}")
workerlet_expect_overlay_rejection(
    "changed PrepareTxiki.cmake"
    "${WORKERLET_TXIKI_OVERLAY_STAMP}"
    "${WORKERLET_CHANGED_PREPARE}")
workerlet_expect_overlay_rejection(
    "stamp detached from prepared overlay"
    "${WORKERLET_DETACHED_STAMP}"
    "${WORKERLET_TXIKI_PREPARE_SCRIPT}")
workerlet_expect_overlay_rejection(
    "tampered prepared overlay"
    "${WORKERLET_TAMPERED_OVERLAY}/.workerlet-overlay-key"
    "${WORKERLET_TXIKI_PREPARE_SCRIPT}")

if(WORKERLET_NEGATIVE_CONTROL_FAILURES)
    string(REPLACE ";" "\n  " WORKERLET_FAILURE_REPORT
        "${WORKERLET_NEGATIVE_CONTROL_FAILURES}")
    message(FATAL_ERROR
        "txiki.js overlay audit negative controls failed:\n"
        "  ${WORKERLET_FAILURE_REPORT}")
endif()

message(STATUS
    "txiki.js overlay audit rejected bogus, stale, and detached stamps")
