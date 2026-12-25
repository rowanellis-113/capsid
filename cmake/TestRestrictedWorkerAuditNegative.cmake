foreach(WORKERLET_REQUIRED
        WORKERLET_AUDIT_SCRIPT
        WORKERLET_WORKER
        WORKERLET_TJS_ARCHIVE
        WORKERLET_NM
        WORKERLET_AR
        WORKERLET_STRIP)
    if(NOT DEFINED ${WORKERLET_REQUIRED})
        message(FATAL_ERROR "${WORKERLET_REQUIRED} is required")
    endif()
endforeach()
if(NOT EXISTS "${WORKERLET_AUDIT_SCRIPT}" OR
   NOT EXISTS "${WORKERLET_WORKER}" OR
   NOT EXISTS "${WORKERLET_TJS_ARCHIVE}")
    message(FATAL_ERROR "restricted audit inputs must exist")
endif()
if(NOT DEFINED WORKERLET_EXPECT_LTO)
    message(FATAL_ERROR "WORKERLET_EXPECT_LTO is required")
endif()
if(NOT DEFINED WORKERLET_ENABLE_BINARY_INJECTION)
    message(FATAL_ERROR "WORKERLET_ENABLE_BINARY_INJECTION is required")
endif()
if(WORKERLET_ENABLE_BINARY_INJECTION AND
   (NOT DEFINED WORKERLET_OBJCOPY OR WORKERLET_OBJCOPY STREQUAL ""))
    message(FATAL_ERROR
        "WORKERLET_OBJCOPY is required when binary injection is enabled")
endif()
if(NOT DEFINED WORKERLET_TEST_WORK_DIR)
    message(FATAL_ERROR "WORKERLET_TEST_WORK_DIR is required")
endif()

file(REMOVE_RECURSE "${WORKERLET_TEST_WORK_DIR}")
file(MAKE_DIRECTORY "${WORKERLET_TEST_WORK_DIR}")

if(NOT DEFINED WORKERLET_EXPECT_RETAINED_TU_MARKERS)
    set(WORKERLET_EXPECT_RETAINED_TU_MARKERS OFF)
endif()

function(workerlet_expect_audit_failure worker pattern label)
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DWORKERLET_WORKER=${worker}"
            "-DWORKERLET_TJS_ARCHIVE=${WORKERLET_TJS_ARCHIVE}"
            "-DWORKERLET_NM=${WORKERLET_NM}"
            "-DWORKERLET_AR=${WORKERLET_AR}"
            "-DWORKERLET_EXPECT_LTO=${WORKERLET_EXPECT_LTO}"
            "-DWORKERLET_EXPECT_RETAINED_TU_MARKERS=${WORKERLET_EXPECT_RETAINED_TU_MARKERS}"
            -P "${WORKERLET_AUDIT_SCRIPT}"
        RESULT_VARIABLE WORKERLET_RESULT
        OUTPUT_VARIABLE WORKERLET_STDOUT
        ERROR_VARIABLE WORKERLET_STDERR
    )
    if(WORKERLET_RESULT EQUAL 0)
        message(FATAL_ERROR
            "${label}: restricted worker audit unexpectedly passed")
    endif()
    set(WORKERLET_OUTPUT "${WORKERLET_STDOUT}\n${WORKERLET_STDERR}")
    if(NOT WORKERLET_OUTPUT MATCHES "${pattern}")
        message(FATAL_ERROR
            "${label}: audit failed for the wrong reason:\n${WORKERLET_OUTPUT}")
    endif()
endfunction()

set(WORKERLET_STRIPPED "${WORKERLET_TEST_WORK_DIR}/workerlet-core-stripped")
configure_file("${WORKERLET_WORKER}" "${WORKERLET_STRIPPED}" COPYONLY)
# Capability probe (§13.5): GNU strip accepts --strip-all, Apple's strip
# rejects the long option. Probe the GNU spelling first and fall back to
# the POSIX -s both accept; the negative control then works on either
# tool. A failed probe leaves the copy untouched (unknown option), so the
# fallback retries the same file.
execute_process(
    COMMAND "${WORKERLET_STRIP}" --strip-all "${WORKERLET_STRIPPED}"
    RESULT_VARIABLE WORKERLET_STRIP_RESULT
    ERROR_VARIABLE WORKERLET_STRIP_ERROR)
if(NOT WORKERLET_STRIP_RESULT EQUAL 0)
    execute_process(
        COMMAND "${WORKERLET_STRIP}" -s "${WORKERLET_STRIPPED}"
        RESULT_VARIABLE WORKERLET_STRIP_RESULT
        ERROR_VARIABLE WORKERLET_STRIP_ERROR)
    if(NOT WORKERLET_STRIP_RESULT EQUAL 0)
        message(FATAL_ERROR
            "strip negative-control artifact (--strip-all then -s): "
            "${WORKERLET_STRIP_ERROR}")
    endif()
endif()
workerlet_expect_audit_failure(
    "${WORKERLET_STRIPPED}"
    "symbol audit cannot run|not trustworthy"
    "stripped artifact")

set(WORKERLET_SPECIFIER "${WORKERLET_TEST_WORK_DIR}/workerlet-core-specifier")
configure_file("${WORKERLET_WORKER}" "${WORKERLET_SPECIFIER}" COPYONLY)
# tjs:fs is now a legitimate Binding-only alias (Binding v1), so use a
# permanently forbidden specifier for the negative control.
file(APPEND "${WORKERLET_SPECIFIER}" "\ntjs:process\n")
workerlet_expect_audit_failure(
    "${WORKERLET_SPECIFIER}"
    "forbidden txiki.js module name"
    "forbidden module specifier")

if(WORKERLET_ENABLE_BINARY_INJECTION)
    set(WORKERLET_SYMBOL "${WORKERLET_TEST_WORK_DIR}/workerlet-core-symbol")
    configure_file("${WORKERLET_WORKER}" "${WORKERLET_SYMBOL}" COPYONLY)
    execute_process(
        COMMAND "${WORKERLET_OBJCOPY}"
            --add-symbol "tjs__mod_process_init=.text:0,global"
            "${WORKERLET_SYMBOL}"
        RESULT_VARIABLE WORKERLET_OBJCOPY_RESULT
        ERROR_VARIABLE WORKERLET_OBJCOPY_ERROR)
    if(NOT WORKERLET_OBJCOPY_RESULT EQUAL 0)
        message(FATAL_ERROR
            "inject forbidden symbol: ${WORKERLET_OBJCOPY_ERROR}")
    endif()
    workerlet_expect_audit_failure(
        "${WORKERLET_SYMBOL}"
        "forbidden symbol is present"
        "forbidden native symbol")

    set(WORKERLET_UNIT "${WORKERLET_TEST_WORK_DIR}/workerlet-core-unit")
    configure_file("${WORKERLET_WORKER}" "${WORKERLET_UNIT}" COPYONLY)
    execute_process(
        COMMAND "${WORKERLET_OBJCOPY}"
            --add-symbol "mod_process.c.deadbeef=.text:0,global"
            "${WORKERLET_UNIT}"
        RESULT_VARIABLE WORKERLET_OBJCOPY_RESULT
        ERROR_VARIABLE WORKERLET_OBJCOPY_ERROR)
    if(NOT WORKERLET_OBJCOPY_RESULT EQUAL 0)
        message(FATAL_ERROR
            "inject forbidden translation unit: ${WORKERLET_OBJCOPY_ERROR}")
    endif()
    workerlet_expect_audit_failure(
        "${WORKERLET_UNIT}"
        "forbidden translation unit is linked"
        "forbidden LTO translation unit")

    if(WORKERLET_EXPECT_RETAINED_TU_MARKERS)
        set(WORKERLET_RETAINED_UNIT "${WORKERLET_TEST_WORK_DIR}/workerlet-core-retained-unit")
        configure_file("${WORKERLET_WORKER}" "${WORKERLET_RETAINED_UNIT}" COPYONLY)
        file(APPEND "${WORKERLET_RETAINED_UNIT}"
            "\nworkerlet-restricted-tu:/audit-negative/mod_process.c\n")
        workerlet_expect_audit_failure(
            "${WORKERLET_RETAINED_UNIT}"
            "forbidden translation unit is linked"
            "forbidden retained translation unit")

        set(WORKERLET_NO_RETAINED "${WORKERLET_TEST_WORK_DIR}/workerlet-core-without-retained-units")
        configure_file("${WORKERLET_WORKER}" "${WORKERLET_NO_RETAINED}" COPYONLY)
        execute_process(
            COMMAND "${WORKERLET_OBJCOPY}" --remove-section=.workerlet.restricted_tu
                "${WORKERLET_NO_RETAINED}"
            RESULT_VARIABLE WORKERLET_OBJCOPY_RESULT
            ERROR_VARIABLE WORKERLET_OBJCOPY_ERROR)
        if(NOT WORKERLET_OBJCOPY_RESULT EQUAL 0)
            message(FATAL_ERROR
                "remove retained translation-unit records: ${WORKERLET_OBJCOPY_ERROR}")
        endif()
        workerlet_expect_audit_failure(
            "${WORKERLET_NO_RETAINED}"
            "expected retained translation-unit markers"
            "missing required retained translation-unit channel")
    endif()

    message(STATUS
        "restricted worker audit rejects stripped, specifier, symbol, and TU injections")
else()
    message(STATUS
        "restricted worker audit rejects stripped and specifier inputs; "
        "ELF symbol/TU injection is unavailable on this platform")
endif()
