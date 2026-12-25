# Source-provenance test for the pinned txiki.js vendor and overlay patches.
#
# This audit verifies:
#   1. Vendor checkout is clean (no untracked or modified files).
#   2. Vendor HEAD matches the expected tag (if configured).
#   3. All 81 patches apply in sequence to a fresh vendor copy, using the
#      same tool and flags as the build (git apply -p1 --ignore-whitespace
#      — PrepareTxiki.cmake).
#   4. The overlay stamp matches the key computed from the shared function.
#
# WORKERLET_TXIKI_PREPARE_SCRIPT and WORKERLET_TXIKI_OVERLAY_STAMP are mandatory —
# the audit must not silently downgrade when either is missing.

foreach(WORKERLET_REQUIRED_VAR
        WORKERLET_TXIKI_VENDOR
        WORKERLET_TXIKI_PATCH_DIR
        WORKERLET_TXIKI_PREPARE_SCRIPT
        WORKERLET_TXIKI_OVERLAY_STAMP
        WORKERLET_TXIKI_PROBE_DIR)
    if(NOT DEFINED ${WORKERLET_REQUIRED_VAR})
        message(FATAL_ERROR "${WORKERLET_REQUIRED_VAR} is required")
    endif()
endforeach()
if(NOT DEFINED WORKERLET_QUICKJS_TURBO_VENDOR OR WORKERLET_QUICKJS_TURBO_VENDOR STREQUAL "")
    get_filename_component(
        WORKERLET_QUICKJS_TURBO_VENDOR
        "${WORKERLET_TXIKI_VENDOR}/../quickjs-turbo"
        ABSOLUTE)
endif()

foreach(WORKERLET_REQUIRED_FILE
        WORKERLET_TXIKI_VENDOR
        WORKERLET_QUICKJS_TURBO_VENDOR
        WORKERLET_TXIKI_PATCH_DIR
        WORKERLET_TXIKI_PREPARE_SCRIPT)
    if(NOT EXISTS "${${WORKERLET_REQUIRED_FILE}}")
        message(FATAL_ERROR
            "${WORKERLET_REQUIRED_FILE} does not exist: ${${WORKERLET_REQUIRED_FILE}}")
    endif()
endforeach()

find_program(WORKERLET_GIT_EXECUTABLE git REQUIRED)
set(WORKERLET_AUDIT_FAILURES "")

# --- vendor revision ---------------------------------------------------------

if(DEFINED WORKERLET_TXIKI_EXPECTED_TAG)
    execute_process(
        COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_TXIKI_VENDOR}"
            describe --tags --exact-match HEAD
        RESULT_VARIABLE WORKERLET_TAG_RESULT
        OUTPUT_VARIABLE WORKERLET_ACTUAL_TAG
        ERROR_VARIABLE WORKERLET_TAG_ERROR
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT WORKERLET_TAG_RESULT EQUAL 0 OR
       NOT WORKERLET_ACTUAL_TAG STREQUAL WORKERLET_TXIKI_EXPECTED_TAG)
        string(APPEND WORKERLET_AUDIT_FAILURES
            "\n  expected tag '${WORKERLET_TXIKI_EXPECTED_TAG}', "
            "got '${WORKERLET_ACTUAL_TAG}': ${WORKERLET_TAG_ERROR}")
    endif()
endif()

# --- submodule status (every line, not just first match) ---------------------

execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_TXIKI_VENDOR}"
        submodule status --recursive
    RESULT_VARIABLE WORKERLET_SUBMOD_RESULT
    OUTPUT_VARIABLE WORKERLET_SUBMOD_RAW
    ERROR_VARIABLE WORKERLET_SUBMOD_ERROR
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT WORKERLET_SUBMOD_RESULT EQUAL 0)
    string(APPEND WORKERLET_AUDIT_FAILURES
        "\n  cannot read submodule status: ${WORKERLET_SUBMOD_ERROR}")
endif()

# These submodules are not build inputs; allow being uninitialized exactly
# `-` (not `+` checked-out-at-different-revision, nor `U` merge conflict).
set(WORKERLET_SUBMOD_UNINIT_ALLOWLIST
    "deps/quickjs/test262"
    "deps/libwebsockets/minimal-examples-lowlevel/api-tests/api-test-qpack/qifs"
)

set(WORKERLET_BAD_SUBMOD_LINES "")
if(WORKERLET_SUBMOD_RAW)
    string(REPLACE "\n" ";" WORKERLET_SUBMOD_ENTRIES "${WORKERLET_SUBMOD_RAW}")
    foreach(WORKERLET_ENTRY IN LISTS WORKERLET_SUBMOD_ENTRIES)
        # Leading space = clean (at committed revision).  '+' means the
        # checked-out revision differs; 'U' means merge conflict.
        if(WORKERLET_ENTRY MATCHES "^\\+")
            list(APPEND WORKERLET_BAD_SUBMOD_LINES "${WORKERLET_ENTRY}")
        elseif(WORKERLET_ENTRY MATCHES "^U")
            list(APPEND WORKERLET_BAD_SUBMOD_LINES "${WORKERLET_ENTRY}")
        elseif(WORKERLET_ENTRY MATCHES "^-")
            # `-` means uninitialized. Only allowed for specific paths.
            if(WORKERLET_ENTRY MATCHES "^-([0-9a-f]+) (.+)$")
                set(WORKERLET_SUB_PATH "${CMAKE_MATCH_2}")
                string(REGEX REPLACE " [(].*[)]$" "" WORKERLET_SUB_PATH "${WORKERLET_SUB_PATH}")
                set(WORKERLET_IS_ALLOWED 0)
                foreach(WORKERLET_ALLOWED IN LISTS WORKERLET_SUBMOD_UNINIT_ALLOWLIST)
                    if(WORKERLET_SUB_PATH STREQUAL WORKERLET_ALLOWED)
                        set(WORKERLET_IS_ALLOWED 1)
                        break()
                    endif()
                endforeach()
                if(NOT WORKERLET_IS_ALLOWED)
                    list(APPEND WORKERLET_BAD_SUBMOD_LINES "${WORKERLET_ENTRY}")
                endif()
            else()
                list(APPEND WORKERLET_BAD_SUBMOD_LINES "${WORKERLET_ENTRY}")
            endif()
        endif()
    endforeach()
endif()
if(WORKERLET_BAD_SUBMOD_LINES)
    string(REPLACE ";" "\n    " WORKERLET_INDENTED_SUBMOD
        "${WORKERLET_BAD_SUBMOD_LINES}")
    string(APPEND WORKERLET_AUDIT_FAILURES
        "\n  submodules are out of sync:\n    ${WORKERLET_INDENTED_SUBMOD}")
endif()

# --- vendor cleanliness ------------------------------------------------------

execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" -C "${WORKERLET_TXIKI_VENDOR}"
        status --porcelain=v1 --untracked-files=all --ignore-submodules=none
    RESULT_VARIABLE WORKERLET_STATUS_RESULT
    OUTPUT_VARIABLE WORKERLET_VENDOR_STATUS
    ERROR_VARIABLE WORKERLET_STATUS_ERROR
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT WORKERLET_STATUS_RESULT EQUAL 0)
    string(APPEND WORKERLET_AUDIT_FAILURES
        "\n  git status failed: ${WORKERLET_STATUS_ERROR}")
endif()

if(WORKERLET_VENDOR_STATUS)
    string(REPLACE "\n" "\n    " WORKERLET_INDENTED_STATUS
        "${WORKERLET_VENDOR_STATUS}")
    message(FATAL_ERROR
        "txiki.js vendor checkout is dirty — refusing to proceed.\n"
        "    ${WORKERLET_INDENTED_STATUS}\n\n"
        "Remove untracked files, restore modified tracked files, and ensure "
        "all vendor customizations live in ${WORKERLET_TXIKI_PATCH_DIR}. "
        "Do not use .gitignore to mask pollution.")
endif()

# --- patch inventory ---------------------------------------------------------

file(GLOB WORKERLET_TXIKI_PATCHES "${WORKERLET_TXIKI_PATCH_DIR}/*.patch")
list(SORT WORKERLET_TXIKI_PATCHES)
list(LENGTH WORKERLET_TXIKI_PATCHES WORKERLET_PATCH_COUNT)

if(WORKERLET_PATCH_COUNT EQUAL 0)
    string(APPEND WORKERLET_AUDIT_FAILURES
        "\n  expected non-empty v26.11.0 patch stack, found 0")
endif()

# --- overlay key via shared function -----------------------------------------

include("${CMAKE_CURRENT_LIST_DIR}/ComputeTxikiOverlayKey.cmake")
workerlet_compute_txiki_overlay_key(
    OUT_KEY WORKERLET_OVERLAY_KEY
    OUT_PATCHES WORKERLET_KEY_PATCHES
    VENDOR_DIR "${WORKERLET_TXIKI_VENDOR}"
    QUICKJS_TURBO_DIR "${WORKERLET_QUICKJS_TURBO_VENDOR}"
    PATCH_DIR "${WORKERLET_TXIKI_PATCH_DIR}"
    PREPARE_SCRIPT "${WORKERLET_TXIKI_PREPARE_SCRIPT}"
)

# --- stamp verification ------------------------------------------------------

if(NOT EXISTS "${WORKERLET_TXIKI_OVERLAY_STAMP}")
    message(FATAL_ERROR
        "txiki.js overlay stamp is missing: ${WORKERLET_TXIKI_OVERLAY_STAMP}\n"
        "The overlay was not stamped during configure. Ensure the build "
        "writes this file after applying patches.")
endif()

get_filename_component(
    WORKERLET_STAMP_NAME "${WORKERLET_TXIKI_OVERLAY_STAMP}" NAME)
get_filename_component(
    WORKERLET_TXIKI_OVERLAY "${WORKERLET_TXIKI_OVERLAY_STAMP}" DIRECTORY)
if(NOT WORKERLET_STAMP_NAME STREQUAL ".workerlet-overlay-key")
    message(FATAL_ERROR
        "txiki.js overlay stamp must be named .workerlet-overlay-key inside "
        "the prepared overlay: ${WORKERLET_TXIKI_OVERLAY_STAMP}")
endif()

file(STRINGS "${WORKERLET_TXIKI_OVERLAY_STAMP}" WORKERLET_STAMP_LINES)
list(LENGTH WORKERLET_STAMP_LINES WORKERLET_STAMP_LINE_COUNT)
if(NOT WORKERLET_STAMP_LINE_COUNT EQUAL 3)
    message(FATAL_ERROR
        "txiki.js overlay stamp has an invalid record count; expected "
        "schema, key, and manifest lines")
endif()
list(GET WORKERLET_STAMP_LINES 0 WORKERLET_STAMP_SCHEMA)
list(GET WORKERLET_STAMP_LINES 1 WORKERLET_STAMP_KEY_LINE)
list(GET WORKERLET_STAMP_LINES 2 WORKERLET_STAMP_MANIFEST_LINE)
if(NOT WORKERLET_STAMP_SCHEMA STREQUAL
       "schema=workerlet-txiki-overlay-stamp-v1" OR
   NOT WORKERLET_STAMP_KEY_LINE MATCHES "^key=[0-9a-f]+$" OR
   NOT WORKERLET_STAMP_MANIFEST_LINE MATCHES "^manifest=[0-9a-f]+$")
    message(FATAL_ERROR
        "txiki.js overlay stamp has an invalid schema or field encoding")
endif()
string(REGEX REPLACE "^key=" "" WORKERLET_STAMPED_KEY
    "${WORKERLET_STAMP_KEY_LINE}")
string(REGEX REPLACE "^manifest=" "" WORKERLET_STAMPED_MANIFEST
    "${WORKERLET_STAMP_MANIFEST_LINE}")
string(LENGTH "${WORKERLET_STAMPED_KEY}" WORKERLET_STAMPED_KEY_LENGTH)
string(LENGTH "${WORKERLET_STAMPED_MANIFEST}"
    WORKERLET_STAMPED_MANIFEST_LENGTH)
if(NOT WORKERLET_STAMPED_KEY_LENGTH EQUAL 64 OR
   NOT WORKERLET_STAMPED_MANIFEST_LENGTH EQUAL 64)
    message(FATAL_ERROR
        "txiki.js overlay stamp key and manifest must be SHA-256 values")
endif()

if(NOT WORKERLET_STAMPED_KEY STREQUAL WORKERLET_OVERLAY_KEY)
    message(FATAL_ERROR
        "txiki.js overlay key mismatch.\n"
        "  computed: ${WORKERLET_OVERLAY_KEY}\n"
        "  stamped:  ${WORKERLET_STAMPED_KEY}\n"
        "The overlay was built from a different combination of vendor "
        "revision, submodule revisions, patches, or PrepareTxiki.cmake "
        "than the audit expects. Re-run cmake configure to regenerate "
        "the overlay.")
endif()

workerlet_compute_txiki_overlay_manifest(
    OUT_MANIFEST WORKERLET_ACTUAL_OVERLAY_MANIFEST
    OVERLAY_DIR "${WORKERLET_TXIKI_OVERLAY}"
    PATCHES ${WORKERLET_KEY_PATCHES}
)
if(NOT WORKERLET_STAMPED_MANIFEST STREQUAL
       WORKERLET_ACTUAL_OVERLAY_MANIFEST)
    message(FATAL_ERROR
        "txiki.js overlay manifest mismatch.\n"
        "  computed: ${WORKERLET_ACTUAL_OVERLAY_MANIFEST}\n"
        "  stamped:  ${WORKERLET_STAMPED_MANIFEST}\n"
        "The prepared overlay was modified or the stamp was detached from "
        "the overlay it describes. Re-run cmake configure.")
endif()

# --- patch apply verification ------------------------------------------------
#
# The build applies patches sequentially with git apply into a prepared
# overlay copy (PrepareTxiki.cmake). Verify that same sequence applies
# cleanly to a pristine vendor tree. patch(1) is NOT used: its binaries
# vary per machine (GNU patch from git-bash vs Strawberry Perl's patch,
# which asserts on mixed line endings), while git is already a hard
# requirement of the vendor revision/status checks above. --ignore-whitespace
# lets context match across CRLF/LF checkout conventions, exactly like the
# build. git apply --check is not used either: it checks each patch against
# the pristine tree and does not accumulate, while the real build applies
# in order and later patches legitimately build on earlier ones.
#
# Sparse probe: git apply only ever reads the files named in its own
# +++ b/ headers, so the probe copies exactly those pristine files
# (derived from the patches themselves) and applies all 78 in order —
# the same result as probing the full 402MB vendor tree in under a
# second. Every touched path is a real file (never a symlink), so
# patch writes stay inside the probe. Runs after stamp verification so
# tampered-stamp negative controls never build a probe.

if(WORKERLET_PATCH_COUNT GREATER 0)
    file(REMOVE_RECURSE "${WORKERLET_TXIKI_PROBE_DIR}")
    get_filename_component(
        WORKERLET_TXIKI_BASENAME "${WORKERLET_TXIKI_VENDOR}" NAME)
    set(WORKERLET_APPLY_PROBE
        "${WORKERLET_TXIKI_PROBE_DIR}/${WORKERLET_TXIKI_BASENAME}")
    set(WORKERLET_PATCHED_PATHS "")
    file(GLOB WORKERLET_UPSTREAM_MBEDTLS_PATCHES
        "${WORKERLET_TXIKI_VENDOR}/patches/mbedtls-*.patch")
    list(SORT WORKERLET_UPSTREAM_MBEDTLS_PATCHES)
    foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_MBEDTLS_PATCHES)
        file(STRINGS "${WORKERLET_PATCH}" WORKERLET_PATCH_HEADERS
            REGEX "^\\+\\+\\+ b/")
        foreach(WORKERLET_PATCH_HEADER IN LISTS WORKERLET_PATCH_HEADERS)
            string(REGEX REPLACE "^\\+\\+\\+ b/([^ \t]+).*$" "\\1"
                WORKERLET_PATCHED_PATH "${WORKERLET_PATCH_HEADER}")
            list(APPEND WORKERLET_PATCHED_PATHS "deps/mbedtls/${WORKERLET_PATCHED_PATH}")
        endforeach()
    endforeach()
    file(GLOB WORKERLET_UPSTREAM_LWS_PATCHES
        "${WORKERLET_TXIKI_VENDOR}/patches/lws-*.patch")
    list(SORT WORKERLET_UPSTREAM_LWS_PATCHES)
    foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_LWS_PATCHES)
        file(STRINGS "${WORKERLET_PATCH}" WORKERLET_PATCH_HEADERS
            REGEX "^\\+\\+\\+ b/")
        foreach(WORKERLET_PATCH_HEADER IN LISTS WORKERLET_PATCH_HEADERS)
            string(REGEX REPLACE "^\\+\\+\\+ b/([^ \t]+).*$" "\\1"
                WORKERLET_PATCHED_PATH "${WORKERLET_PATCH_HEADER}")
            list(APPEND WORKERLET_PATCHED_PATHS "deps/libwebsockets/${WORKERLET_PATCHED_PATH}")
        endforeach()
    endforeach()
    foreach(WORKERLET_PATCH IN LISTS WORKERLET_TXIKI_PATCHES)
        file(STRINGS "${WORKERLET_PATCH}" WORKERLET_PATCH_HEADERS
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
            "${WORKERLET_APPLY_PROBE}/${WORKERLET_PATCHED_PARENT}")
        if(WORKERLET_PATCHED_PATH MATCHES "^deps/quickjs/vm/(.+)$")
            set(WORKERLET_TURBO_SOURCE_FILE
                "${WORKERLET_QUICKJS_TURBO_VENDOR}/vm/${CMAKE_MATCH_1}")
            if(EXISTS "${WORKERLET_TURBO_SOURCE_FILE}")
                file(COPY
                    "${WORKERLET_TURBO_SOURCE_FILE}"
                    DESTINATION
                    "${WORKERLET_APPLY_PROBE}/${WORKERLET_PATCHED_PARENT}")
            endif()
        elseif(EXISTS "${WORKERLET_TXIKI_VENDOR}/${WORKERLET_PATCHED_PATH}")
            file(COPY
                "${WORKERLET_TXIKI_VENDOR}/${WORKERLET_PATCHED_PATH}"
                DESTINATION
                "${WORKERLET_APPLY_PROBE}/${WORKERLET_PATCHED_PARENT}")
        endif()
    endforeach()
    # An empty repository inside the probe stops `git apply` from
    # discovering the parent workerlet repository (the build tree lives inside
    # it), whose root re-roots the patch paths and silently skips hunks —
    # the same hazard PrepareTxiki.cmake solves for the real overlay.
    execute_process(
        COMMAND "${WORKERLET_GIT_EXECUTABLE}" init -q
        WORKING_DIRECTORY "${WORKERLET_APPLY_PROBE}"
        RESULT_VARIABLE WORKERLET_GIT_INIT_RESULT)
    if(NOT WORKERLET_GIT_INIT_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Could not initialize the patch probe repository")
    endif()
    set(WORKERLET_PROBE_OK 1)
    foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_MBEDTLS_PATCHES)
        execute_process(
            COMMAND "${WORKERLET_GIT_EXECUTABLE}"
                apply -p1 --directory=deps/mbedtls --ignore-whitespace "${WORKERLET_PATCH}"
            WORKING_DIRECTORY "${WORKERLET_APPLY_PROBE}"
            RESULT_VARIABLE WORKERLET_APPLY_RESULT
            OUTPUT_VARIABLE WORKERLET_APPLY_OUTPUT
            ERROR_VARIABLE WORKERLET_APPLY_ERROR
        )
        if(NOT WORKERLET_APPLY_RESULT EQUAL 0)
            get_filename_component(
                WORKERLET_PATCH_BASENAME "${WORKERLET_PATCH}" NAME)
            string(APPEND WORKERLET_AUDIT_FAILURES
                "\n  upstream ${WORKERLET_PATCH_BASENAME} failed in probe:\n"
                "${WORKERLET_APPLY_OUTPUT}${WORKERLET_APPLY_ERROR}")
            set(WORKERLET_PROBE_OK 0)
            break()
        endif()
    endforeach()
    if(WORKERLET_PROBE_OK)
        foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_LWS_PATCHES)
            execute_process(
                COMMAND "${WORKERLET_GIT_EXECUTABLE}"
                    apply -p1 --directory=deps/libwebsockets --ignore-whitespace "${WORKERLET_PATCH}"
                WORKING_DIRECTORY "${WORKERLET_APPLY_PROBE}"
                RESULT_VARIABLE WORKERLET_APPLY_RESULT
                OUTPUT_VARIABLE WORKERLET_APPLY_OUTPUT
                ERROR_VARIABLE WORKERLET_APPLY_ERROR
            )
            if(NOT WORKERLET_APPLY_RESULT EQUAL 0)
                get_filename_component(
                    WORKERLET_PATCH_BASENAME "${WORKERLET_PATCH}" NAME)
                string(APPEND WORKERLET_AUDIT_FAILURES
                    "\n  upstream ${WORKERLET_PATCH_BASENAME} failed in probe:\n"
                    "${WORKERLET_APPLY_OUTPUT}${WORKERLET_APPLY_ERROR}")
                set(WORKERLET_PROBE_OK 0)
                break()
            endif()
        endforeach()
    endif()
    if(WORKERLET_PROBE_OK)
        foreach(WORKERLET_PATCH IN LISTS WORKERLET_TXIKI_PATCHES)
            execute_process(
                COMMAND "${WORKERLET_GIT_EXECUTABLE}"
                    apply -p1 --ignore-whitespace "${WORKERLET_PATCH}"
                WORKING_DIRECTORY "${WORKERLET_APPLY_PROBE}"
                RESULT_VARIABLE WORKERLET_APPLY_RESULT
                OUTPUT_VARIABLE WORKERLET_APPLY_OUTPUT
                ERROR_VARIABLE WORKERLET_APPLY_ERROR
            )
            if(NOT WORKERLET_APPLY_RESULT EQUAL 0)
                get_filename_component(
                    WORKERLET_PATCH_BASENAME "${WORKERLET_PATCH}" NAME)
                string(APPEND WORKERLET_AUDIT_FAILURES
                    "\n  ${WORKERLET_PATCH_BASENAME} does not apply to pristine "
                    "vendor files with git apply -p1 --ignore-whitespace (the "
                    "build's own sequence):\n"
                    "${WORKERLET_APPLY_OUTPUT}${WORKERLET_APPLY_ERROR}")
                set(WORKERLET_PROBE_OK 0)
                break()
            endif()
        endforeach()
    endif()
    if(WORKERLET_PROBE_OK)
        file(REMOVE_RECURSE "${WORKERLET_TXIKI_PROBE_DIR}")
    else()
        string(APPEND WORKERLET_AUDIT_FAILURES
            "\n  failed probe kept for inspection: ${WORKERLET_TXIKI_PROBE_DIR}")
    endif()
endif()

# --- final report ------------------------------------------------------------

if(WORKERLET_AUDIT_FAILURES)
    message(FATAL_ERROR
        "txiki.js vendor/patch integrity audit failed:"
        "${WORKERLET_AUDIT_FAILURES}")
endif()

message(STATUS
    "txiki.js vendor clean, ${WORKERLET_PATCH_COUNT} patches apply in "
    "sequence, overlay key and manifest verified")
