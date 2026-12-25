# Independent contract check for the canonical txiki.js overlay key.
#
# This intentionally reconstructs the documented serialization instead of
# calling implementation helpers for the expected value.  In particular,
# submodules are ordered by path; sorting the rendered "<commit> <path>"
# records accidentally orders them by commit and must be detected.

foreach(WORKERLET_REQUIRED_INPUT
        WORKERLET_TXIKI_KEY_SCRIPT
        WORKERLET_TXIKI_VENDOR
        WORKERLET_TXIKI_PATCH_DIR
        WORKERLET_TXIKI_PREPARE_SCRIPT)
    if(NOT DEFINED ${WORKERLET_REQUIRED_INPUT})
        message(FATAL_ERROR "${WORKERLET_REQUIRED_INPUT} is required")
    endif()
endforeach()

find_program(WORKERLET_GIT_EXECUTABLE git REQUIRED)
if(NOT DEFINED WORKERLET_QUICKJS_TURBO_VENDOR OR WORKERLET_QUICKJS_TURBO_VENDOR STREQUAL "")
    get_filename_component(
        WORKERLET_QUICKJS_TURBO_VENDOR
        "${WORKERLET_TXIKI_VENDOR}/../quickjs-turbo"
        ABSOLUTE)
endif()

include("${WORKERLET_TXIKI_KEY_SCRIPT}")
workerlet_compute_txiki_overlay_key(
    OUT_KEY WORKERLET_ACTUAL_KEY
    OUT_PATCHES WORKERLET_ACTUAL_PATCHES
    VENDOR_DIR "${WORKERLET_TXIKI_VENDOR}"
    QUICKJS_TURBO_DIR "${WORKERLET_QUICKJS_TURBO_VENDOR}"
    PATCH_DIR "${WORKERLET_TXIKI_PATCH_DIR}"
    PREPARE_SCRIPT "${WORKERLET_TXIKI_PREPARE_SCRIPT}"
)

execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_TXIKI_VENDOR}"
        rev-parse HEAD
    OUTPUT_VARIABLE WORKERLET_VENDOR_REVISION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE WORKERLET_VENDOR_RESULT
)
if(NOT WORKERLET_VENDOR_RESULT EQUAL 0)
    message(FATAL_ERROR "cannot resolve vendor revision")
endif()

execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_QUICKJS_TURBO_VENDOR}"
        rev-parse HEAD
    OUTPUT_VARIABLE WORKERLET_TURBO_REVISION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE WORKERLET_TURBO_RESULT
)
if(NOT WORKERLET_TURBO_RESULT EQUAL 0)
    message(FATAL_ERROR "cannot resolve quickjs-turbo revision")
endif()

execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_TXIKI_VENDOR}"
        submodule status --recursive
    OUTPUT_VARIABLE WORKERLET_SUBMODULE_STATUS
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE WORKERLET_SUBMODULE_RESULT
)
if(NOT WORKERLET_SUBMODULE_RESULT EQUAL 0)
    message(FATAL_ERROR "cannot read recursive submodule status")
endif()

set(WORKERLET_SORTABLE_SUBMODULES "")
if(WORKERLET_SUBMODULE_STATUS)
    string(REPLACE "\n" ";" WORKERLET_SUBMODULE_ENTRIES
        "${WORKERLET_SUBMODULE_STATUS}")
    foreach(WORKERLET_ENTRY IN LISTS WORKERLET_SUBMODULE_ENTRIES)
        string(SUBSTRING "${WORKERLET_ENTRY}" 0 1 WORKERLET_PREFIX)
        if(NOT WORKERLET_PREFIX STREQUAL " " AND
           NOT WORKERLET_PREFIX STREQUAL "+" AND
           NOT WORKERLET_PREFIX STREQUAL "-" AND
           NOT WORKERLET_PREFIX STREQUAL "U")
            message(FATAL_ERROR
                "cannot parse submodule status line: ${WORKERLET_ENTRY}")
        endif()
        if(NOT WORKERLET_ENTRY MATCHES "^.([0-9a-f]+) (.+)$")
            message(FATAL_ERROR
                "cannot parse submodule status line: ${WORKERLET_ENTRY}")
        endif()
        set(WORKERLET_COMMIT "${CMAKE_MATCH_1}")
        set(WORKERLET_PATH "${CMAKE_MATCH_2}")
        string(REGEX REPLACE " [(].*[)]$" "" WORKERLET_PATH "${WORKERLET_PATH}")
        list(APPEND WORKERLET_SORTABLE_SUBMODULES
            "${WORKERLET_PATH}|${WORKERLET_COMMIT}")
    endforeach()
endif()
list(SORT WORKERLET_SORTABLE_SUBMODULES)

# Content hashes are CRLF-normalized, mirroring the shared computation in
# ComputeTxikiOverlayKey.cmake: a checkout's line endings must not change
# the key (Windows CRLF vs Linux LF).
function(workerlet_test_normalized_sha256 path out_var)
    file(READ "${path}" workerlet_test_content)
    string(REPLACE "\r\n" "\n"
        workerlet_test_content "${workerlet_test_content}")
    string(SHA256 workerlet_test_hash "${workerlet_test_content}")
    set("${out_var}" "${workerlet_test_hash}" PARENT_SCOPE)
endfunction()

workerlet_test_normalized_sha256(
    "${WORKERLET_TXIKI_PREPARE_SCRIPT}" WORKERLET_PREPARE_HASH)
file(GLOB WORKERLET_UPSTREAM_PATCHES "${WORKERLET_TXIKI_VENDOR}/patches/*.patch")
list(SORT WORKERLET_UPSTREAM_PATCHES)
file(GLOB WORKERLET_PATCHES "${WORKERLET_TXIKI_PATCH_DIR}/*.patch")
list(SORT WORKERLET_PATCHES)

set(WORKERLET_CANONICAL_INPUT "schema=workerlet-txiki-overlay-v1\n")
string(APPEND WORKERLET_CANONICAL_INPUT
    "vendor=${WORKERLET_VENDOR_REVISION}\n")
string(APPEND WORKERLET_CANONICAL_INPUT
    "quickjs-turbo=${WORKERLET_TURBO_REVISION}\n")
foreach(WORKERLET_SORTABLE IN LISTS WORKERLET_SORTABLE_SUBMODULES)
    string(REGEX REPLACE "^([^|]+)[|](.+)$" "\\1" WORKERLET_PATH
        "${WORKERLET_SORTABLE}")
    string(REGEX REPLACE "^([^|]+)[|](.+)$" "\\2" WORKERLET_COMMIT
        "${WORKERLET_SORTABLE}")
    string(APPEND WORKERLET_CANONICAL_INPUT
        "submodule=${WORKERLET_COMMIT} ${WORKERLET_PATH}\n")
endforeach()
string(APPEND WORKERLET_CANONICAL_INPUT "prepare=${WORKERLET_PREPARE_HASH}\n")
foreach(WORKERLET_UPSTREAM_PATCH IN LISTS WORKERLET_UPSTREAM_PATCHES)
    get_filename_component(WORKERLET_UPSTREAM_PATCH_NAME
        "${WORKERLET_UPSTREAM_PATCH}" NAME)
    workerlet_test_normalized_sha256("${WORKERLET_UPSTREAM_PATCH}"
        WORKERLET_UPSTREAM_PATCH_HASH)
    string(APPEND WORKERLET_CANONICAL_INPUT
        "upstream-patch=${WORKERLET_UPSTREAM_PATCH_NAME} ${WORKERLET_UPSTREAM_PATCH_HASH}\n")
endforeach()
foreach(WORKERLET_PATCH IN LISTS WORKERLET_PATCHES)
    get_filename_component(WORKERLET_PATCH_NAME "${WORKERLET_PATCH}" NAME)
    workerlet_test_normalized_sha256("${WORKERLET_PATCH}" WORKERLET_PATCH_HASH)
    string(APPEND WORKERLET_CANONICAL_INPUT
        "patch=${WORKERLET_PATCH_NAME} ${WORKERLET_PATCH_HASH}\n")
endforeach()
string(SHA256 WORKERLET_EXPECTED_KEY "${WORKERLET_CANONICAL_INPUT}")

if(NOT WORKERLET_ACTUAL_KEY STREQUAL WORKERLET_EXPECTED_KEY)
    message(FATAL_ERROR
        "txiki.js overlay key is not canonical.\n"
        "  expected (submodules sorted by path): ${WORKERLET_EXPECTED_KEY}\n"
        "  actual:                               ${WORKERLET_ACTUAL_KEY}")
endif()

message(STATUS "txiki.js overlay key uses canonical path ordering")
