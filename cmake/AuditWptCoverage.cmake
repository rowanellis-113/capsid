# WPT coverage manifest audit.
#
# Uses IN_LIST (CMP0057). CMake 3.28 defaults the policy to unset, which
# treats "IN_LIST" as an ordinary argument and breaks the membership test
# (the coverage audit would then pass vacuously or fail spuriously
# depending on the argument order); set it NEW explicitly.
cmake_policy(SET CMP0057 NEW)
if(POLICY CMP0121)
    # Range variables used below (RANGE 0 N) need the inclusive upper bound
    # semantics; keep the modern behavior.
    cmake_policy(SET CMP0121 NEW)
endif()

# tests/wpt/manifest.json declares two lists that must agree:
#
#   tests[].paths    -- the upstream files each conformance group claims as its
#                       evidence. docs/reference/web-conformance.md cites these when closing a
#                       WORKERLET-D gap.
#   executedProfile  -- the flat list of files actually turned into worker realms.
#
# If a path appears in a group but not in executedProfile, the documentation cites
# evidence that is never produced. Nothing else in the build cross-checks this, so
# the drift is otherwise invisible.
#
# Also verifies the number of registered CTest cases matches executedProfile, so a
# fixture that silently fails to generate cannot reduce coverage unnoticed.

if(NOT DEFINED WORKERLET_WPT_MANIFEST OR NOT EXISTS "${WORKERLET_WPT_MANIFEST}")
    message(FATAL_ERROR
        "WORKERLET_WPT_MANIFEST must name the existing tests/wpt/manifest.json")
endif()

file(READ "${WORKERLET_WPT_MANIFEST}" WORKERLET_MANIFEST_JSON)

# --- executedProfile -------------------------------------------------------

string(JSON WORKERLET_EXECUTED_COUNT ERROR_VARIABLE WORKERLET_JSON_ERROR
    LENGTH "${WORKERLET_MANIFEST_JSON}" executedProfile)
if(WORKERLET_JSON_ERROR)
    message(FATAL_ERROR
        "manifest.json has no readable executedProfile array: ${WORKERLET_JSON_ERROR}")
endif()
if(WORKERLET_EXECUTED_COUNT LESS 1)
    message(FATAL_ERROR "manifest.json executedProfile is empty")
endif()

set(WORKERLET_EXECUTED_PATHS "")
math(EXPR WORKERLET_EXECUTED_LAST "${WORKERLET_EXECUTED_COUNT} - 1")
foreach(WORKERLET_INDEX RANGE 0 ${WORKERLET_EXECUTED_LAST})
    string(JSON WORKERLET_PATH GET "${WORKERLET_MANIFEST_JSON}" executedProfile ${WORKERLET_INDEX})
    list(APPEND WORKERLET_EXECUTED_PATHS "${WORKERLET_PATH}")
endforeach()

# --- tests[].paths ---------------------------------------------------------

string(JSON WORKERLET_GROUP_COUNT ERROR_VARIABLE WORKERLET_JSON_ERROR
    LENGTH "${WORKERLET_MANIFEST_JSON}" tests)
if(WORKERLET_JSON_ERROR)
    message(FATAL_ERROR
        "manifest.json has no readable tests array: ${WORKERLET_JSON_ERROR}")
endif()

set(WORKERLET_DECLARED_PATHS "")
set(WORKERLET_MISSING_REPORT "")
math(EXPR WORKERLET_GROUP_LAST "${WORKERLET_GROUP_COUNT} - 1")
foreach(WORKERLET_GROUP_INDEX RANGE 0 ${WORKERLET_GROUP_LAST})
    string(JSON WORKERLET_GROUP GET "${WORKERLET_MANIFEST_JSON}" tests ${WORKERLET_GROUP_INDEX})

    string(JSON WORKERLET_GROUP_NAME ERROR_VARIABLE WORKERLET_NAME_ERROR
        GET "${WORKERLET_GROUP}" area)
    if(WORKERLET_NAME_ERROR)
        set(WORKERLET_GROUP_NAME "tests[${WORKERLET_GROUP_INDEX}]")
    endif()

    string(JSON WORKERLET_GROUP_GAP ERROR_VARIABLE WORKERLET_GAP_ERROR
        GET "${WORKERLET_GROUP}" gap)
    if(WORKERLET_GAP_ERROR)
        set(WORKERLET_GROUP_GAP "-")
    endif()

    string(JSON WORKERLET_PATH_COUNT ERROR_VARIABLE WORKERLET_PATHS_ERROR
        LENGTH "${WORKERLET_GROUP}" paths)
    if(WORKERLET_PATHS_ERROR)
        continue()
    endif()

    math(EXPR WORKERLET_PATH_LAST "${WORKERLET_PATH_COUNT} - 1")
    foreach(WORKERLET_PATH_INDEX RANGE 0 ${WORKERLET_PATH_LAST})
        string(JSON WORKERLET_PATH GET "${WORKERLET_GROUP}" paths ${WORKERLET_PATH_INDEX})
        list(APPEND WORKERLET_DECLARED_PATHS "${WORKERLET_PATH}")

        if(NOT "${WORKERLET_PATH}" IN_LIST WORKERLET_EXECUTED_PATHS)
            string(APPEND WORKERLET_MISSING_REPORT
                "\n    ${WORKERLET_PATH}"
                "\n      declared by group '${WORKERLET_GROUP_NAME}' (gap ${WORKERLET_GROUP_GAP})")
        endif()
    endforeach()
endforeach()

if(WORKERLET_MISSING_REPORT)
    message(FATAL_ERROR
        "WPT coverage drift: manifest.json declares upstream files as conformance "
        "evidence that are never executed.${WORKERLET_MISSING_REPORT}\n\n"
        "Either add the path to executedProfile (and to the WORKERLET_WPT_BATCH list in "
        "cmake/build_tests.cmake), or remove it from tests[].paths and reopen the "
        "corresponding gap in docs/reference/web-conformance.md. Documentation must "
        "not cite evidence the suite does not produce.")
endif()

# --- registered CTest paths vs executedProfile ------------------------------

if(DEFINED WORKERLET_WPT_REGISTERED_PATHS_FILE)
    if(NOT EXISTS "${WORKERLET_WPT_REGISTERED_PATHS_FILE}")
        message(FATAL_ERROR
            "WPT coverage drift: WORKERLET_WPT_REGISTERED_PATHS_FILE was explicitly "
            "supplied but the file does not exist\n  ${WORKERLET_WPT_REGISTERED_PATHS_FILE}\n"
            "Falling back to count-only validation would silently accept a "
            "missing fixture list as sufficient coverage evidence.")
    endif()
    file(STRINGS "${WORKERLET_WPT_REGISTERED_PATHS_FILE}" WORKERLET_REGISTERED_PATHS
        REGEX "^[^#]")
    # Normalize: strip trailing carriage returns and whitespace.
    set(WORKERLET_NORMALIZED_REGISTERED "")
    foreach(WORKERLET_PATH IN LISTS WORKERLET_REGISTERED_PATHS)
        string(STRIP "${WORKERLET_PATH}" WORKERLET_STRIPPED)
        if(WORKERLET_STRIPPED)
            list(APPEND WORKERLET_NORMALIZED_REGISTERED "${WORKERLET_STRIPPED}")
        endif()
    endforeach()

    # Detect duplicates in the registered list.
    set(WORKERLET_REGISTERED_DUPES "")
    set(WORKERLET_SEEN_REGISTERED "")
    foreach(WORKERLET_PATH IN LISTS WORKERLET_NORMALIZED_REGISTERED)
        if("${WORKERLET_PATH}" IN_LIST WORKERLET_SEEN_REGISTERED)
            list(APPEND WORKERLET_REGISTERED_DUPES "${WORKERLET_PATH}")
        else()
            list(APPEND WORKERLET_SEEN_REGISTERED "${WORKERLET_PATH}")
        endif()
    endforeach()

    set(WORKERLET_EXECUTED_DUPES "")
    set(WORKERLET_SEEN_EXECUTED "")
    foreach(WORKERLET_PATH IN LISTS WORKERLET_EXECUTED_PATHS)
        if("${WORKERLET_PATH}" IN_LIST WORKERLET_SEEN_EXECUTED)
            list(APPEND WORKERLET_EXECUTED_DUPES "${WORKERLET_PATH}")
        else()
            list(APPEND WORKERLET_SEEN_EXECUTED "${WORKERLET_PATH}")
        endif()
    endforeach()

    # Bidirectional comparison: paths in registered but not in executed (missing
    # from the test run), and paths in executed but not in registered (unexpected
    # — the host registered a test the manifest doesn't document).
    set(WORKERLET_MISSING "")
    foreach(WORKERLET_PATH IN LISTS WORKERLET_NORMALIZED_REGISTERED)
        if(NOT "${WORKERLET_PATH}" IN_LIST WORKERLET_EXECUTED_PATHS)
            list(APPEND WORKERLET_MISSING "${WORKERLET_PATH}")
        endif()
    endforeach()

    set(WORKERLET_UNEXPECTED "")
    foreach(WORKERLET_PATH IN LISTS WORKERLET_EXECUTED_PATHS)
        if(NOT "${WORKERLET_PATH}" IN_LIST WORKERLET_NORMALIZED_REGISTERED)
            list(APPEND WORKERLET_UNEXPECTED "${WORKERLET_PATH}")
        endif()
    endforeach()

    set(WORKERLET_PATH_FAILURES "")

    if(WORKERLET_REGISTERED_DUPES)
        string(REPLACE ";" "\n    " WORKERLET_INDENTED "${WORKERLET_REGISTERED_DUPES}")
        string(APPEND WORKERLET_PATH_FAILURES
            "\n  duplicate paths in the registered list:\n    ${WORKERLET_INDENTED}")
    endif()

    if(WORKERLET_EXECUTED_DUPES)
        string(REPLACE ";" "\n    " WORKERLET_INDENTED "${WORKERLET_EXECUTED_DUPES}")
        string(APPEND WORKERLET_PATH_FAILURES
            "\n  duplicate paths in executedProfile:\n    ${WORKERLET_INDENTED}")
    endif()

    if(WORKERLET_MISSING)
        string(REPLACE ";" "\n    " WORKERLET_INDENTED "${WORKERLET_MISSING}")
        string(APPEND WORKERLET_PATH_FAILURES
            "\n  paths registered as CTest cases but not in executedProfile:"
            "\n    ${WORKERLET_INDENTED}")
    endif()

    if(WORKERLET_UNEXPECTED)
        string(REPLACE ";" "\n    " WORKERLET_INDENTED "${WORKERLET_UNEXPECTED}")
        string(APPEND WORKERLET_PATH_FAILURES
            "\n  paths in executedProfile but not registered as CTest cases:"
            "\n    ${WORKERLET_INDENTED}")
    endif()

    if(WORKERLET_PATH_FAILURES)
        list(LENGTH WORKERLET_NORMALIZED_REGISTERED WORKERLET_REGISTERED_COUNT)
        message(FATAL_ERROR
            "WPT coverage drift: the registered CTest path set and "
            "executedProfile differ.${WORKERLET_PATH_FAILURES}\n\n"
            "A fixture that silently fails to generate or a path that is "
            "accidentally duplicated reduces conformance coverage; this "
            "mismatch is treated as a failure.")
    endif()

    # Count is a secondary consistency check, not the primary audit.
    list(LENGTH WORKERLET_NORMALIZED_REGISTERED WORKERLET_REGISTERED_COUNT)
    if(NOT WORKERLET_REGISTERED_COUNT EQUAL WORKERLET_EXECUTED_COUNT)
        list(LENGTH WORKERLET_EXECUTED_PATHS WORKERLET_EXECUTED_COUNT)
        message(FATAL_ERROR
            "WPT coverage drift: ${WORKERLET_EXECUTED_COUNT} paths in "
            "manifest.json executedProfile but ${WORKERLET_REGISTERED_COUNT} CTest "
            "cases registered. This count mismatch accompanies a path-level "
            "discrepancy; fix the path differences first.\n"
            "A fixture that fails to generate silently reduces conformance "
            "coverage; this mismatch is treated as a failure.")
    endif()
elseif(DEFINED WORKERLET_WPT_REGISTERED_COUNT)
    if(NOT WORKERLET_WPT_REGISTERED_COUNT EQUAL WORKERLET_EXECUTED_COUNT)
        message(FATAL_ERROR
            "WPT coverage drift: ${WORKERLET_EXECUTED_COUNT} paths in "
            "manifest.json executedProfile but ${WORKERLET_WPT_REGISTERED_COUNT} CTest "
            "cases registered.\n"
            "A fixture that fails to generate silently reduces conformance "
            "coverage; this mismatch is treated as a failure.")
    endif()
endif()

list(LENGTH WORKERLET_DECLARED_PATHS WORKERLET_DECLARED_COUNT)
message(STATUS
    "WPT coverage manifest consistent: ${WORKERLET_DECLARED_COUNT} declared paths, "
    "all present in executedProfile (${WORKERLET_EXECUTED_COUNT} executed)")
