# Restricted-worker binary audit.
#
# This is a fail-closed security gate: it must be impossible for this script to
# report success without having actually inspected the artifacts. Every probe
# validates that it produced usable evidence before drawing a conclusion from it.
# A silent no-op (stripped binary, empty symbol table, unreadable strings) is an
# audit FAILURE, not a pass.
#
# Two independent layers are checked:
#
#   1. Reachability   -- the dangerous module initialisers must not be reachable
#                        from the restricted bootstrap. Under LTO the compiler
#                        renames/inlines statics, so symbol names alone are not a
#                        reliable signal; per-translation-unit LTO markers
#                        (`mod_fs.c.<hash>`) are used instead when present.
#   2. Module loader  -- even a linked-but-unregistered module still needs its
#                        `tjs:*` specifier as a string literal for the loader to
#                        reach it. Absence of the string is corroborating
#                        evidence that the capability is unreachable from JS.
#
# NOTE on scope: the restricted build compiles the full txiki.js source set and
# gates registration with TJS_RESTRICTED_CORE. Dangerous objects therefore DO
# exist in libtjs_core.a; what must hold is that they are not linked into (or not
# reachable within) the final worker. The archive is audited for integrity only.

if(NOT DEFINED WORKERLET_WORKER OR NOT EXISTS "${WORKERLET_WORKER}")
    message(FATAL_ERROR "WORKERLET_WORKER must name an existing worker executable")
endif()
if(NOT DEFINED WORKERLET_TJS_ARCHIVE OR NOT EXISTS "${WORKERLET_TJS_ARCHIVE}")
    message(FATAL_ERROR "WORKERLET_TJS_ARCHIVE must name the restricted tjs archive")
endif()
if(NOT DEFINED WORKERLET_NM OR NOT DEFINED WORKERLET_AR)
    message(FATAL_ERROR "WORKERLET_NM and WORKERLET_AR are required")
endif()
if(NOT DEFINED WORKERLET_EXPECT_LTO)
    message(FATAL_ERROR
        "WORKERLET_EXPECT_LTO must explicitly describe the audited build")
endif()

# ---------------------------------------------------------------------------
# Collect the symbol table.
#
# `nm` exits 0 with empty stdout on a stripped binary, which would make every
# forbidden-symbol check trivially pass. Read both the regular and the dynamic
# table, then prove the result is usable before relying on it.
# ---------------------------------------------------------------------------

set(WORKERLET_SYMBOLS "")
foreach(WORKERLET_NM_MODE "" "-D")
    execute_process(
        COMMAND "${WORKERLET_NM}" ${WORKERLET_NM_MODE} "${WORKERLET_WORKER}"
        RESULT_VARIABLE WORKERLET_NM_RESULT
        OUTPUT_VARIABLE WORKERLET_NM_OUTPUT
        ERROR_VARIABLE WORKERLET_NM_ERROR
    )
    if(WORKERLET_NM_RESULT EQUAL 0)
        string(APPEND WORKERLET_SYMBOLS "${WORKERLET_NM_OUTPUT}")
    endif()
endforeach()

string(LENGTH "${WORKERLET_SYMBOLS}" WORKERLET_SYMBOLS_LENGTH)

# Gate 1 -- the haystack must be substantial. An empty or near-empty symbol table
# makes every string(FIND) below return "clean" for the wrong reason.
if(WORKERLET_SYMBOLS_LENGTH LESS 4096)
    message(FATAL_ERROR
        "restricted worker symbol audit cannot run: ${WORKERLET_NM} produced only "
        "${WORKERLET_SYMBOLS_LENGTH} bytes of symbol data for ${WORKERLET_WORKER}.\n"
        "A stripped binary makes the forbidden-symbol checks vacuous, so this is "
        "treated as an audit failure. Audit the pre-strip artifact, or build the "
        "audited worker with BUILD_WITH_STRIP=OFF.")
endif()

# Gate 2 -- positive control. These symbols are part of the embedding layer, are
# never static, and survive both LTO and non-LTO builds. If they are missing, the
# symbol table is not the one we think it is (wrong file, unexpected nm format)
# and every negative result below would be meaningless.
set(WORKERLET_REQUIRED_SYMBOLS
    workerlet_run_worker
    tjs_module_loader
)
foreach(WORKERLET_REQUIRED_SYMBOL IN LISTS WORKERLET_REQUIRED_SYMBOLS)
    string(FIND "${WORKERLET_SYMBOLS}" "${WORKERLET_REQUIRED_SYMBOL}" WORKERLET_POSITION)
    if(WORKERLET_POSITION EQUAL -1)
        message(FATAL_ERROR
            "restricted worker symbol audit is not trustworthy: required symbol "
            "'${WORKERLET_REQUIRED_SYMBOL}' was not found in the symbol table of "
            "${WORKERLET_WORKER}.\n"
            "The forbidden-symbol checks would report a false pass, so this is "
            "treated as an audit failure.")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# Layer 1a -- forbidden module initialisers by symbol name.
#
# Effective on non-LTO builds, where these non-static symbols survive verbatim.
# On LTO builds the names are gone entirely; layer 1b covers that case.
# ---------------------------------------------------------------------------

set(WORKERLET_FORBIDDEN_SYMBOLS
    tjs__mod_ffi_init
    tjs__mod_httpserver_init
    tjs__mod_posix_socket_init
    tjs__mod_process_init
    tjs__mod_signals_init
    tjs__mod_worker_init
    tjs__worker_post_error
    tjs__mod_channel_init
    tjs__channel_port_new
    tjs__file_url_to_path
    QJS_CdpStartServer
    QJS_CdpStartFromEnv
    QJS_CdpStopServer
    cdp_server_update_signal
    cdp_server_set_sampling
)
foreach(WORKERLET_FORBIDDEN_SYMBOL IN LISTS WORKERLET_FORBIDDEN_SYMBOLS)
    string(FIND "${WORKERLET_SYMBOLS}" "${WORKERLET_FORBIDDEN_SYMBOL}" WORKERLET_SYMBOL_POSITION)
    if(NOT WORKERLET_SYMBOL_POSITION EQUAL -1)
        message(FATAL_ERROR
            "forbidden symbol is present in worker: ${WORKERLET_FORBIDDEN_SYMBOL}")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# Layer 1b -- forbidden translation units by LTO marker.
#
# GCC/Clang LTO emit a per-translation-unit marker symbol of the form
# `<basename>.c.<hash>` for every compilation unit that contributes code to the
# final image. This survives the renaming that erases tjs__mod_* names, so it is
# the reliable reachability signal on LTO builds.
#
# The configured build mode is explicit. In an expected LTO artifact, absence
# of all supported markers is a hard failure rather than a silent downgrade to
# the weaker non-LTO symbol-name check.
# ---------------------------------------------------------------------------

string(REGEX MATCHALL "[A-Za-z0-9_-]+\\.c\\.[0-9a-f]+" WORKERLET_TU_MARKERS "${WORKERLET_SYMBOLS}")
list(REMOVE_DUPLICATES WORKERLET_TU_MARKERS)
list(LENGTH WORKERLET_TU_MARKERS WORKERLET_TU_MARKER_COUNT)

# The Clang restricted-runtime target emits retained records because Clang
# does not expose GCC's per-translation-unit symbol spelling. Require the
# configured channel and prove that both the runtime and bootstrap contributed.
if(NOT DEFINED WORKERLET_EXPECT_RETAINED_TU_MARKERS)
    set(WORKERLET_EXPECT_RETAINED_TU_MARKERS OFF)
endif()
file(STRINGS "${WORKERLET_WORKER}" WORKERLET_RETAINED_TU_MARKERS
    REGEX "^workerlet-restricted-tu:.*\\.c$")
list(REMOVE_DUPLICATES WORKERLET_RETAINED_TU_MARKERS)
list(LENGTH WORKERLET_RETAINED_TU_MARKERS WORKERLET_RETAINED_TU_MARKER_COUNT)
if(WORKERLET_EXPECT_RETAINED_TU_MARKERS AND
        WORKERLET_RETAINED_TU_MARKER_COUNT EQUAL 0)
    message(FATAL_ERROR
        "restricted worker audit expected retained translation-unit markers, "
        "but none were found")
endif()
if(WORKERLET_RETAINED_TU_MARKER_COUNT GREATER 0)
    foreach(WORKERLET_REQUIRED_UNIT vm txiki_restricted_core)
        set(WORKERLET_REQUIRED_UNIT_FOUND OFF)
        foreach(WORKERLET_RETAINED_TU_MARKER IN LISTS WORKERLET_RETAINED_TU_MARKERS)
            if(WORKERLET_RETAINED_TU_MARKER MATCHES
                    "/${WORKERLET_REQUIRED_UNIT}\\.c$")
                set(WORKERLET_REQUIRED_UNIT_FOUND ON)
            endif()
        endforeach()
        if(NOT WORKERLET_REQUIRED_UNIT_FOUND)
            message(FATAL_ERROR
                "restricted worker retained TU audit is not trustworthy: "
                "required unit ${WORKERLET_REQUIRED_UNIT}.c is missing")
        endif()
    endforeach()
endif()

set(WORKERLET_FORBIDDEN_UNITS
    mod_ffi
    mod_posix-socket
    mod_process
    httpserver
    signals
    worker
    mod_channel
    cdp-server
)

if(WORKERLET_EXPECT_LTO AND WORKERLET_TU_MARKER_COUNT EQUAL 0 AND
        WORKERLET_RETAINED_TU_MARKER_COUNT EQUAL 0)
    message(FATAL_ERROR
        "restricted worker audit expected an LTO artifact, but no supported "
        "translation-unit markers were found. Treating this as non-LTO would "
        "make the forbidden-unit checks vacuous on an unfamiliar toolchain.")
endif()

foreach(WORKERLET_RETAINED_TU_MARKER IN LISTS WORKERLET_RETAINED_TU_MARKERS)
    string(REGEX REPLACE "^workerlet-restricted-tu:" ""
        WORKERLET_RETAINED_SOURCE "${WORKERLET_RETAINED_TU_MARKER}")
    get_filename_component(WORKERLET_RETAINED_UNIT "${WORKERLET_RETAINED_SOURCE}" NAME_WE)
    list(FIND WORKERLET_FORBIDDEN_UNITS "${WORKERLET_RETAINED_UNIT}" WORKERLET_FORBIDDEN_UNIT_INDEX)
    if(NOT WORKERLET_FORBIDDEN_UNIT_INDEX EQUAL -1)
        message(FATAL_ERROR
            "forbidden translation unit is linked into worker: "
            "${WORKERLET_RETAINED_UNIT}.c (retained compiler record)")
    endif()
endforeach()
if(WORKERLET_RETAINED_TU_MARKER_COUNT GREATER 0)
    message(STATUS
        "${WORKERLET_RETAINED_TU_MARKER_COUNT} retained translation-unit markers checked")
endif()

if(WORKERLET_TU_MARKER_COUNT GREATER 0)
    foreach(WORKERLET_FORBIDDEN_UNIT IN LISTS WORKERLET_FORBIDDEN_UNITS)
        foreach(WORKERLET_TU_MARKER IN LISTS WORKERLET_TU_MARKERS)
            if(WORKERLET_TU_MARKER MATCHES "^${WORKERLET_FORBIDDEN_UNIT}\\.c\\.")
                message(FATAL_ERROR
                    "forbidden translation unit is linked into the worker: "
                    "${WORKERLET_FORBIDDEN_UNIT}.c (LTO marker ${WORKERLET_TU_MARKER})")
            endif()
        endforeach()
    endforeach()
    set(WORKERLET_LAYER1B_STATUS
        "${WORKERLET_TU_MARKER_COUNT} LTO translation-unit markers checked")
else()
    # Non-LTO build. Layer 1a already covered these units by symbol name, and the
    # positive control above proved symbol names are present and meaningful.
    set(WORKERLET_LAYER1B_STATUS
        "no LTO markers present (non-LTO build); covered by symbol-name layer")
endif()

# ---------------------------------------------------------------------------
# Archive integrity.
#
# The restricted build compiles the full source set, so dangerous objects are
# expected here. Only verify the archive is real and complete, so that the
# link-time evidence above is meaningful.
# ---------------------------------------------------------------------------

execute_process(
    COMMAND "${WORKERLET_AR}" -t "${WORKERLET_TJS_ARCHIVE}"
    RESULT_VARIABLE WORKERLET_AR_RESULT
    OUTPUT_VARIABLE WORKERLET_ARCHIVE_MEMBERS
    ERROR_VARIABLE WORKERLET_AR_ERROR
)
if(NOT WORKERLET_AR_RESULT EQUAL 0)
    message(FATAL_ERROR "ar failed: ${WORKERLET_AR_ERROR}")
endif()
if(NOT WORKERLET_ARCHIVE_MEMBERS)
    message(FATAL_ERROR "restricted tjs archive is empty")
endif()
foreach(WORKERLET_REQUIRED_OBJECT
        builtins.c.o
        vm.c.o
        modules.c.o
        timers.c.o)
    string(FIND "${WORKERLET_ARCHIVE_MEMBERS}" "${WORKERLET_REQUIRED_OBJECT}" WORKERLET_POSITION)
    if(WORKERLET_POSITION EQUAL -1)
        message(FATAL_ERROR
            "restricted tjs archive audit is not trustworthy: required member "
            "'${WORKERLET_REQUIRED_OBJECT}' is absent from ${WORKERLET_TJS_ARCHIVE}")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# Layer 2 -- module-loader specifiers.
# ---------------------------------------------------------------------------

# Gate 3 -- positive controls for file(STRINGS). Every built utility module and
# its two fixed internal dependencies must be present. This proves the audit is
# inspecting the intended binary and prevents accidental dead-stripping of the
# reviewed utility surface.
set(WORKERLET_REQUIRED_MODULE_NAMES
    "workerlet:assert"
    "workerlet:env"
    "workerlet:fs"
    "workerlet:getopts"
    "workerlet:hashing"
    "workerlet:ipaddr"
    "workerlet:permissions"
    "workerlet:stdio"
    "workerlet:storage"
    "workerlet:system"
    "workerlet:utils"
    "workerlet:uuid"
    "tjs:assert"
    "tjs:getopts"
    "tjs:hashing"
    "tjs:internal/core"
    "tjs:internal/path"
    "tjs:ipaddr"
    "tjs:path"
    "tjs:readline"
    "tjs:sqlite"
    "tjs:utils"
    "tjs:uuid"
    "tjs:wasi"
)
foreach(WORKERLET_REQUIRED_MODULE_NAME IN LISTS WORKERLET_REQUIRED_MODULE_NAMES)
    file(STRINGS "${WORKERLET_WORKER}" WORKERLET_EXPECTED_MODULE_NAME
        REGEX "^${WORKERLET_REQUIRED_MODULE_NAME}$"
        LIMIT_COUNT 1
    )
    if(NOT WORKERLET_EXPECTED_MODULE_NAME)
        message(FATAL_ERROR
            "restricted worker string audit is not trustworthy: expected "
            "module '${WORKERLET_REQUIRED_MODULE_NAME}' was not found in "
            "${WORKERLET_WORKER}")
    endif()
endforeach()

file(STRINGS "${WORKERLET_WORKER}" WORKERLET_FORBIDDEN_MODULE_NAMES
    REGEX "(^|[^a-zA-Z0-9_])(tjs:(process|worker|ffi|posix-socket|channel)|tjs:internal/(process|worker|httpserver|posix|home))([^a-zA-Z0-9_-]|$)"
    LIMIT_COUNT 1
)
if(WORKERLET_FORBIDDEN_MODULE_NAMES)
    message(FATAL_ERROR
        "forbidden txiki.js module name remains in worker: "
        "${WORKERLET_FORBIDDEN_MODULE_NAMES}")
endif()

file(SIZE "${WORKERLET_WORKER}" WORKERLET_WORKER_SIZE)
list(LENGTH WORKERLET_FORBIDDEN_SYMBOLS WORKERLET_FORBIDDEN_SYMBOL_COUNT)
list(LENGTH WORKERLET_FORBIDDEN_UNITS WORKERLET_FORBIDDEN_UNIT_COUNT)
list(LENGTH WORKERLET_REQUIRED_MODULE_NAMES WORKERLET_REQUIRED_MODULE_COUNT)
message(STATUS
    "restricted worker audit PASSED\n"
    "  binary:            ${WORKERLET_WORKER_SIZE} bytes\n"
    "  symbol data:       ${WORKERLET_SYMBOLS_LENGTH} bytes inspected\n"
    "  positive controls: 2 required symbols + 4 archive members + "
        "${WORKERLET_REQUIRED_MODULE_COUNT} module specifiers\n"
    "  layer 1a:          ${WORKERLET_FORBIDDEN_SYMBOL_COUNT} forbidden symbols absent\n"
    "  layer 1b:          ${WORKERLET_LAYER1B_STATUS}\n"
    "  layer 2:           ${WORKERLET_FORBIDDEN_UNIT_COUNT} forbidden units, no loader specifiers present")
