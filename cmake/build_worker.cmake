if(WORKERLET_BUILD_WORKER)
    set(WORKERLET_TXIKI_OVERLAY "${CMAKE_CURRENT_BINARY_DIR}/vendor-overlay/txiki.js")
    set(WORKERLET_OVERLAY_STAMP "${WORKERLET_TXIKI_OVERLAY}/.workerlet-overlay-key")

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ComputeTxikiOverlayKey.cmake")
    workerlet_compute_txiki_overlay_key(
        OUT_KEY WORKERLET_OVERLAY_KEY
        OUT_PATCHES WORKERLET_TXIKI_PATCHES
        OUT_GIT_DEPENDENCIES WORKERLET_TXIKI_GIT_DEPENDENCIES
        VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js"
        QUICKJS_TURBO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo"
        PATCH_DIR "${CMAKE_CURRENT_SOURCE_DIR}/patches/txiki"
        PREPARE_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
    )

    set(WORKERLET_EXISTING_OVERLAY_KEY "")
    set(WORKERLET_EXISTING_OVERLAY_MANIFEST "")
    set(WORKERLET_OVERLAY_STAMP_VALID FALSE)
    if(EXISTS "${WORKERLET_OVERLAY_STAMP}")
        file(STRINGS "${WORKERLET_OVERLAY_STAMP}" WORKERLET_STAMP_LINES)
        list(LENGTH WORKERLET_STAMP_LINES WORKERLET_STAMP_LINE_COUNT)
        if(WORKERLET_STAMP_LINE_COUNT EQUAL 3)
            list(GET WORKERLET_STAMP_LINES 0 WORKERLET_STAMP_SCHEMA)
            list(GET WORKERLET_STAMP_LINES 1 WORKERLET_STAMP_KEY_LINE)
            list(GET WORKERLET_STAMP_LINES 2 WORKERLET_STAMP_MANIFEST_LINE)
            if(WORKERLET_STAMP_SCHEMA STREQUAL
                    "schema=workerlet-txiki-overlay-stamp-v1" AND
               WORKERLET_STAMP_KEY_LINE MATCHES "^key=[0-9a-f]+$" AND
               WORKERLET_STAMP_MANIFEST_LINE MATCHES
                    "^manifest=[0-9a-f]+$")
                string(REGEX REPLACE "^key=" ""
                    WORKERLET_EXISTING_OVERLAY_KEY
                    "${WORKERLET_STAMP_KEY_LINE}")
                string(REGEX REPLACE "^manifest=" ""
                    WORKERLET_EXISTING_OVERLAY_MANIFEST
                    "${WORKERLET_STAMP_MANIFEST_LINE}")
                string(LENGTH "${WORKERLET_EXISTING_OVERLAY_KEY}"
                    WORKERLET_STAMP_KEY_LENGTH)
                string(LENGTH "${WORKERLET_EXISTING_OVERLAY_MANIFEST}"
                    WORKERLET_STAMP_MANIFEST_LENGTH)
                if(WORKERLET_STAMP_KEY_LENGTH EQUAL 64 AND
                   WORKERLET_STAMP_MANIFEST_LENGTH EQUAL 64)
                    set(WORKERLET_OVERLAY_STAMP_VALID TRUE)
                endif()
            endif()
        endif()
    endif()

    set(WORKERLET_OVERLAY_IS_CURRENT FALSE)
    if(WORKERLET_OVERLAY_STAMP_VALID AND
       WORKERLET_EXISTING_OVERLAY_KEY STREQUAL WORKERLET_OVERLAY_KEY)
        workerlet_compute_txiki_overlay_manifest(
            OUT_MANIFEST WORKERLET_CURRENT_OVERLAY_MANIFEST
            OVERLAY_DIR "${WORKERLET_TXIKI_OVERLAY}"
            PATCHES ${WORKERLET_TXIKI_PATCHES}
            ALLOW_MISSING
        )
        if(WORKERLET_CURRENT_OVERLAY_MANIFEST STREQUAL
           WORKERLET_EXISTING_OVERLAY_MANIFEST)
            set(WORKERLET_OVERLAY_IS_CURRENT TRUE)
        endif()
    endif()

    if(NOT WORKERLET_OVERLAY_IS_CURRENT)
        # Remove stale overlay before rebuilding.
        file(REMOVE_RECURSE "${WORKERLET_TXIKI_OVERLAY}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}"
                "-DWORKERLET_VENDOR_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js"
                "-DWORKERLET_QUICKJS_TURBO_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo"
                "-DWORKERLET_VENDOR_OVERLAY=${WORKERLET_TXIKI_OVERLAY}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
            RESULT_VARIABLE WORKERLET_PREPARE_RESULT
        )
        if(NOT WORKERLET_PREPARE_RESULT EQUAL 0)
            message(FATAL_ERROR "Could not prepare the txiki.js build overlay")
        endif()
        workerlet_compute_txiki_overlay_manifest(
            OUT_MANIFEST WORKERLET_OVERLAY_MANIFEST
            OVERLAY_DIR "${WORKERLET_TXIKI_OVERLAY}"
            PATCHES ${WORKERLET_TXIKI_PATCHES}
        )
        # Write stamp via temp file then rename — avoids a truncated stamp
        # if configure is interrupted mid-write.
        set(WORKERLET_STAMP_TMP "${WORKERLET_OVERLAY_STAMP}.tmp")
        file(WRITE "${WORKERLET_STAMP_TMP}"
            "schema=workerlet-txiki-overlay-stamp-v1\n"
            "key=${WORKERLET_OVERLAY_KEY}\n"
            "manifest=${WORKERLET_OVERLAY_MANIFEST}\n")
        file(RENAME "${WORKERLET_STAMP_TMP}" "${WORKERLET_OVERLAY_STAMP}")
    endif()

    # Re-read the freshly globbed patch list from the key function. Use
    # CONFIGURE_DEPENDS on the patch glob for addition/removal detection.
    file(GLOB WORKERLET_TXIKI_PATCHES_GLOB CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/patches/txiki/*.patch")
    file(GLOB_RECURSE WORKERLET_TXIKI_COPIED_VENDOR_INPUTS
        CONFIGURE_DEPENDS
        LIST_DIRECTORIES FALSE
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/src/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/tests/fixtures/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/deps/wamr/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/deps/miniz/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/deps/libwebsockets/include/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/deps/libwebsockets/lib/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/patches/*.patch"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo/vm/*"
    )

    file(GLOB WORKERLET_QUICKJS_CORE_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES FALSE
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo/*.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo/*.h")
    list(APPEND WORKERLET_TXIKI_COPIED_VENDOR_INPUTS ${WORKERLET_QUICKJS_CORE_FILES})

    # Use APPEND so this does not overwrite the CMAKE_CONFIGURE_DEPENDS entries
    # already set by the parent CMakeLists.txt (e.g. docs/data/capability-manifest.json).
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ComputeTxikiOverlayKey.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/CMakeLists.txt"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/LICENSE"
        ${WORKERLET_TXIKI_PATCHES}
        ${WORKERLET_TXIKI_GIT_DEPENDENCIES}
        ${WORKERLET_TXIKI_COPIED_VENDOR_INPUTS}
    )

    set(BUILD_WITH_FFI OFF CACHE BOOL "" FORCE)
    # Binding v1 §3.3: tjs:sqlite is a grantable module in the restricted
    # build; its paths stay behind the per-origin FS gate (patch 0018).
    set(BUILD_WITH_SQLITE ON CACHE BOOL "" FORCE)
    set(BUILD_WITH_MIMALLOC ${WORKERLET_USE_MIMALLOC} CACHE BOOL "" FORCE)
    # txiki's QuickJS allocator (vendor/txiki.js/src/mem.c) calls mi_*
    # directly, so the heap benefit does not need mimalloc's global malloc
    # override. Keeping the override off avoids its ~4GiB virtual reserve
    # colliding with the worker's address-space limit (std::bad_alloc in
    # static builds) and leaves libuv/libstdc++ on the system malloc.
    set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
    # Instrument the runtime dependencies too. MSVC's STL annotations must
    # agree between Ada and Worker; txiki also enables WAMR fake-stack support.
    set(BUILD_WITH_ASAN ${WORKERLET_ENABLE_ASAN} CACHE BOOL "" FORCE)
    set(BUILD_WITH_UBSAN ${WORKERLET_ENABLE_UBSAN} CACHE BOOL "" FORCE)
    set(BUILD_WITH_WASM ON CACHE BOOL "" FORCE)
    set(BUILD_WITH_LTO ${WORKERLET_ENABLE_LTO} CACHE BOOL "" FORCE)
    set(BUILD_WITH_GC_SECTIONS ON CACHE BOOL "" FORCE)
    set(BUILD_TJS_CLI OFF CACHE BOOL "" FORCE)
    set(BUILD_TJS_TEST_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TJS_RESTRICTED_CORE ON CACHE BOOL "" FORCE)
    set(BUILD_TJS_BENCHMARK_SQLITE OFF CACHE BOOL "" FORCE)
    # Linking sanitizer requirements to tjs does not instrument the libraries
    # it consumes. Initialize every nested dependency and code-generator target
    # with the same compile/link requirements. txiki has no TSan switch, and
    # its UBSan switch alone omits the fatal-recovery policy.
    if(WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN)
        get_directory_property(WORKERLET_SAVED_COMPILE_OPTIONS COMPILE_OPTIONS)
        get_directory_property(WORKERLET_SAVED_LINK_OPTIONS LINK_OPTIONS)
        get_target_property(WORKERLET_DEPENDENCY_COMPILE_OPTIONS
            workerlet_sanitizers INTERFACE_COMPILE_OPTIONS)
        get_target_property(WORKERLET_DEPENDENCY_LINK_OPTIONS
            workerlet_sanitizers INTERFACE_LINK_OPTIONS)
        add_compile_options(${WORKERLET_DEPENDENCY_COMPILE_OPTIONS})
        add_link_options(${WORKERLET_DEPENDENCY_LINK_OPTIONS})
    endif()
    add_subdirectory("${WORKERLET_TXIKI_OVERLAY}" "${CMAKE_CURRENT_BINARY_DIR}/txiki-build" EXCLUDE_FROM_ALL)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # WAMR's native-call assembly needs only a data stack. Mark its ELF
        # objects so consumers inherit a non-executable stack.
        target_compile_options(vmlib PRIVATE "$<$<COMPILE_LANGUAGE:ASM>:-Wa,--noexecstack>")
    endif()
    # Keep lws_ssl_capable_write out of LTO IR on Linux GNU/Clang when tests
    # are enabled so test-tjs-http-short-write's --wrap=lws_ssl_capable_write
    # intercepts calls deterministically regardless of LTO partitioning.
    if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        set_property(
            SOURCE "${WORKERLET_TXIKI_OVERLAY}/deps/libwebsockets/lib/tls/mbedtls/mbedtls-ssl.c"
            TARGET_DIRECTORY websockets
            APPEND PROPERTY COMPILE_OPTIONS "$<$<COMPILE_LANGUAGE:C>:-fno-lto>")
    endif()
    # Nested runtimes replace the parent Debug optimization with -O0.
    # Restore -O1 after configuring them for instrumented Debug builds,
    # retaining debug symbols and every sanitizer and recovery option.
    if((WORKERLET_ENABLE_ASAN OR WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN)
            AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        foreach(WORKERLET_INSTRUMENTED_RUNTIME_TARGET tjs qjs mbedcrypto mbedx509 mbedtls)
            if(TARGET ${WORKERLET_INSTRUMENTED_RUNTIME_TARGET})
                target_compile_options(${WORKERLET_INSTRUMENTED_RUNTIME_TARGET} PRIVATE
                    "$<$<CONFIG:Debug>:-O1>")
            endif()
        endforeach()
        unset(WORKERLET_INSTRUMENTED_RUNTIME_TARGET)
    endif()
    if(WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN)
        # Later targets include an intentionally uninstrumented fake peer.
        # Restore the parent properties instead of leaking dependency flags.
        set_property(DIRECTORY PROPERTY COMPILE_OPTIONS
            "${WORKERLET_SAVED_COMPILE_OPTIONS}")
        set_property(DIRECTORY PROPERTY LINK_OPTIONS
            "${WORKERLET_SAVED_LINK_OPTIONS}")
        unset(WORKERLET_SAVED_COMPILE_OPTIONS)
        unset(WORKERLET_SAVED_LINK_OPTIONS)
        unset(WORKERLET_DEPENDENCY_COMPILE_OPTIONS)
        unset(WORKERLET_DEPENDENCY_LINK_OPTIONS)
    endif()
    if(MSVC)
        # Match txiki's own CLI reserve for every executable embedding TJS.
        # The 1 MiB JS limit needs native headroom to construct/catch its
        # RangeError; MSVC's default 1 MiB reserve can overflow first with ASan.
        target_link_options(tjs INTERFACE "/STACK:8388608")
    endif()
    if(WIN32)
        # Windows has no system iconv; the vendored win-iconv (public
        # domain, MultiByteToWideChar-backed) provides the same API the
        # restricted core's TextDecoder path uses (see vendor/win-iconv).
        if(NOT TARGET Iconv::Iconv)
            add_library(workerlet_winiconv STATIC
                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/win-iconv/win_iconv.c")
            target_link_libraries(workerlet_winiconv PRIVATE workerlet_sanitizers)
            target_include_directories(workerlet_winiconv PUBLIC
                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/win-iconv")
            add_library(Iconv::Iconv ALIAS workerlet_winiconv)
        endif()
    else()
        find_package(Iconv REQUIRED)
    endif()
    # Keep SQLite policy on the embedded target in the private overlay.
    get_target_property(WORKERLET_SQLITE_DEFINES sqlite3 COMPILE_DEFINITIONS)
    list(REMOVE_ITEM WORKERLET_SQLITE_DEFINES SQLITE_OMIT_PROGRESS_CALLBACK
        SQLITE_DEFAULT_CACHE_SIZE=-16000)
    set_property(TARGET sqlite3 PROPERTY COMPILE_DEFINITIONS
        ${WORKERLET_SQLITE_DEFINES} SQLITE_DEFAULT_CACHE_SIZE=-2000
        SQLITE_MEMDB_DEFAULT_MAXSIZE=16777216)
    set(WORKERLET_VEC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite-vec")
    target_sources(sqlite3 PRIVATE "${WORKERLET_VEC_DIR}/sqlite-vec.c")
    set_property(SOURCE "${WORKERLET_VEC_DIR}/sqlite-vec.c" TARGET_DIRECTORY sqlite3
        APPEND PROPERTY COMPILE_DEFINITIONS SQLITE_CORE SQLITE_VEC_STATIC SQLITE_VEC_OMIT_FS)
    # Static SQLite exposes mutex functions as symbols, not optional API pointers.
    set_property(SOURCE "${WORKERLET_VEC_DIR}/sqlite-vec.c" TARGET_DIRECTORY sqlite3
        APPEND PROPERTY COMPILE_OPTIONS "$<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-pointer-bool-conversion>")
    # txiki otherwise embeds the upstream precompiled SQLite module and
    # never reads our patched JS source.
    set(WORKERLET_SQLITE_JS "${WORKERLET_TXIKI_OVERLAY}/src/js/stdlib/sqlite.js")
    set(WORKERLET_SQLITE_INC "${WORKERLET_GENERATED_DIR}/workerlet_sqlite.inc")
    add_custom_command(
        OUTPUT "${WORKERLET_SQLITE_INC}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WORKERLET_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:tjsc> -m -s -s -n "tjs:sqlite"
            -o "${WORKERLET_SQLITE_INC}" -p tjs__ "${WORKERLET_SQLITE_JS}"
        DEPENDS tjsc "${WORKERLET_SQLITE_JS}"
        VERBATIM
    )
    set(WORKERLET_BUILTINS_INC "${WORKERLET_GENERATED_DIR}/workerlet_builtins.inc")
    add_custom_command(
        OUTPUT "${WORKERLET_BUILTINS_INC}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WORKERLET_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:tjsc> -B -s -o "${WORKERLET_BUILTINS_INC}"
        DEPENDS tjsc
        VERBATIM
    )
    add_custom_target(workerlet_builtin_modules DEPENDS "${WORKERLET_SQLITE_INC}" "${WORKERLET_BUILTINS_INC}")
    add_dependencies(tjs workerlet_builtin_modules)
    target_include_directories(tjs PRIVATE "${WORKERLET_GENERATED_DIR}")
    target_include_directories(tjs PRIVATE "${WORKERLET_VEC_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src/worker")
    target_sources(tjs PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/sqlite_policy.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/sqlite_bigram.c"
    )
    target_sources(tjs PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/txiki_restricted_core.c"
    )
    set(WORKERLET_RESTRICTED_RETAINED_TU_MARKERS OFF)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
            CMAKE_C_COMPILER_ID MATCHES "Clang" AND
            WORKERLET_ENABLE_LTO AND WORKERLET_IPO_SUPPORTED)
        set(WORKERLET_RESTRICTED_RETAINED_TU_MARKERS ON)
        get_target_property(WORKERLET_RESTRICTED_TU_SOURCES tjs SOURCES)
        get_target_property(WORKERLET_RESTRICTED_TU_SOURCE_DIR tjs SOURCE_DIR)
        foreach(WORKERLET_RESTRICTED_TU_SOURCE IN LISTS WORKERLET_RESTRICTED_TU_SOURCES)
            if(WORKERLET_RESTRICTED_TU_SOURCE MATCHES "\\.c$")
                get_filename_component(WORKERLET_RESTRICTED_TU_PATH
                    "${WORKERLET_RESTRICTED_TU_SOURCE}" ABSOLUTE
                    BASE_DIR "${WORKERLET_RESTRICTED_TU_SOURCE_DIR}")
                set_property(SOURCE "${WORKERLET_RESTRICTED_TU_PATH}"
                    TARGET_DIRECTORY tjs APPEND PROPERTY COMPILE_DEFINITIONS
                    "WORKERLET_RESTRICTED_TU_NAME=\"${WORKERLET_RESTRICTED_TU_PATH}\"")
            endif()
        endforeach()
        target_compile_options(tjs PRIVATE
            "$<$<COMPILE_LANGUAGE:C>:-include${CMAKE_CURRENT_SOURCE_DIR}/src/worker/restricted_worker_tu_marker.h>")
    endif()
    # Consumers compile C++ against this runtime too (including the shared-loop
    # and Binding tests), so carry the same sanitizer usage requirements.
    target_link_libraries(tjs PUBLIC Iconv::Iconv workerlet_sanitizers)
    # The vendored txiki build compiles with its own -Werror. glibc marks
    # write() as warn_unused_result, and the vendor's fatal-path writes are
    # intentionally fire-and-forget (abort() follows immediately). Suppress
    # only this warning class for the vendored library; project code keeps
    # strict warnings. Vendor fixes should still go through patches/txiki
    # when the code itself is wrong. (MSVC warning categories do not map
    # onto the glibc warn_unused_result class; Windows toolchains warn
    # differently, matching txiki's own Unix-only -Werror stance.)
    if(NOT MSVC)
        target_compile_options(tjs PRIVATE -Wno-unused-result)
    endif()
    if(MSVC)
        # qjsc.c uses POSIX getopt (optarg/optind) with no portability
        # layer; the vendored shim (vendor/win32-shims) provides it for
        # the tjsc tool only, force-included into the translation unit.
        target_sources(tjsc PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/vendor/win32-shims/getopt.c")
        target_compile_options(tjsc PRIVATE
            "/FI${CMAKE_CURRENT_SOURCE_DIR}/vendor/win32-shims/getopt.h")
    endif()

    if(WORKERLET_ESBUILD_EXECUTABLE)
        set(WORKERLET_ESBUILD "${WORKERLET_ESBUILD_EXECUTABLE}")
    elseif(WIN32)
        # npm's .bin/esbuild entry is a shell wrapper on Windows; call the
        # platform binary directly.
        set(WORKERLET_ESBUILD
            "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/@esbuild/win32-x64/esbuild.exe")
    else()
        set(WORKERLET_ESBUILD
            "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/.bin/esbuild")
    endif()
    if(NOT EXISTS "${WORKERLET_ESBUILD}")
        message(FATAL_ERROR
            "esbuild is missing; run npm ci --ignore-scripts")
    endif()

    file(GLOB_RECURSE WORKERLET_BOOTSTRAP_DEPS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/*.js"
        "${WORKERLET_TXIKI_OVERLAY}/src/js/polyfills/*.js"
    )
    # Keep the generated upstream bundle intact. Scope its global writes to a
    # private object so loading one constructor cannot restore a deleted sibling.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/streams.js")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/js/streams.js" WORKERLET_STREAMS_SOURCE)
    file(CONFIGURE OUTPUT "${WORKERLET_GENERATED_DIR}/stream-module.js" CONTENT
        "import { streamGlobals as globalThis, streamObject as Object, streamPromise as Promise } from 'workerlet-stream-globals';\n@WORKERLET_STREAMS_SOURCE@" @ONLY)
    unset(WORKERLET_STREAMS_SOURCE)
    set(WORKERLET_BOOTSTRAP_JS "${WORKERLET_GENERATED_DIR}/bootstrap.js")
    set(WORKERLET_BOOTSTRAP_C "${WORKERLET_GENERATED_DIR}/bootstrap.c")

    add_custom_command(
        OUTPUT "${WORKERLET_BOOTSTRAP_JS}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WORKERLET_GENERATED_DIR}"
        COMMAND "${WORKERLET_ESBUILD}"
            "${CMAKE_CURRENT_SOURCE_DIR}/js/bootstrap.js"
            --bundle
            --minify
            --keep-names
            --target=esnext
            --platform=neutral
            --format=esm
            --external:tjs:*
            "--alias:txiki-polyfills=${WORKERLET_TXIKI_OVERLAY}/src/js/polyfills"
            "--alias:workerlet-runtime-intrinsics=${CMAKE_CURRENT_SOURCE_DIR}/js/runtime-intrinsics.js"
            "--alias:workerlet-stream-globals=${CMAKE_CURRENT_SOURCE_DIR}/js/stream-globals.js"
            "--alias:workerlet-streams=${WORKERLET_GENERATED_DIR}/stream-module.js"
            "--alias:urlpattern-polyfill=${CMAKE_CURRENT_SOURCE_DIR}/node_modules/urlpattern-polyfill/dist/urlpattern.js"
            "--outfile=${WORKERLET_BOOTSTRAP_JS}"
        DEPENDS ${WORKERLET_BOOTSTRAP_DEPS} "${WORKERLET_GENERATED_DIR}/stream-module.js"
        VERBATIM
    )
    # Non-debugger builds strip line-1 pc2line debug tables (-s -s,
    # JS_WRITE_OBJ_STRIP_DEBUG) while preserving b->func_name so Error.stack
    # function names remain intact and QJS_GetErrorSourceLocation skips stripped
    # internal bootstrap frames straight to the calling user JS source location.
    if(WORKERLET_ENABLE_DEBUGGER)
        set(WORKERLET_TJSC_STRIP_FLAGS -s)
    else()
        set(WORKERLET_TJSC_STRIP_FLAGS -s -s)
    endif()
    add_custom_command(
        OUTPUT "${WORKERLET_BOOTSTRAP_C}"
        COMMAND $<TARGET_FILE:tjsc>
            -m ${WORKERLET_TJSC_STRIP_FLAGS}
            -o "${WORKERLET_BOOTSTRAP_C}"
            -n "tjs:internal/workerlet-bootstrap"
            -p workerlet__
            "${WORKERLET_BOOTSTRAP_JS}"
        DEPENDS tjsc "${WORKERLET_BOOTSTRAP_JS}"
        VERBATIM
    )
    # Keep RPC constructors and proxies out of the zero-Binding bytecode.
    set(WORKERLET_BINDING_BRIDGE_C "${WORKERLET_GENERATED_DIR}/binding_bridge.c")
    set(WORKERLET_BINDING_BRIDGE_JS "${WORKERLET_GENERATED_DIR}/binding_bridge.js")
    add_custom_command(
        OUTPUT "${WORKERLET_BINDING_BRIDGE_C}"
        BYPRODUCTS "${WORKERLET_BINDING_BRIDGE_JS}"
        COMMAND "${WORKERLET_ESBUILD}" "${CMAKE_CURRENT_SOURCE_DIR}/js/binding-rpc-bridge.js"
            --bundle --minify --keep-names --target=esnext --platform=neutral
            --format=esm --external:tjs:* "--outfile=${WORKERLET_BINDING_BRIDGE_JS}"
        COMMAND $<TARGET_FILE:tjsc> -m ${WORKERLET_TJSC_STRIP_FLAGS}
            -o "${WORKERLET_BINDING_BRIDGE_C}" -n "tjs:internal/workerlet-binding-bridge"
            -p workerlet__ "${WORKERLET_BINDING_BRIDGE_JS}"
        DEPENDS tjsc "${CMAKE_CURRENT_SOURCE_DIR}/js/binding-rpc-bridge.js"
        VERBATIM
    )

    # Separate lazy .rodata bytecode slices for v0.7.0 nodejs_compat (zero
    # startup/heap cost when WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT is inactive).
    file(GLOB WORKERLET_NODE_JS_DEPS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/node/*.js")
    set(WORKERLET_NODE_COMPAT_BYTECODE_SRCS "")
    foreach(WORKERLET_NODE_SLICE IN ITEMS
        "globals:node_compat_globals:tjs:internal/workerlet-node-globals"
        "core_modules:node_compat_core:tjs:internal/workerlet-node-core"
        "crypto:node_compat_crypto:tjs:internal/workerlet-node-crypto"
        "zlib:node_compat_zlib:tjs:internal/workerlet-node-zlib"
        "stream:node_compat_stream:tjs:internal/workerlet-node-stream")
        string(REPLACE ":" ";" WORKERLET_SLICE_PARTS "${WORKERLET_NODE_SLICE}")
        list(GET WORKERLET_SLICE_PARTS 0 WORKERLET_SLICE_ENTRY)
        list(GET WORKERLET_SLICE_PARTS 1 WORKERLET_SLICE_OUT)
        list(GET WORKERLET_SLICE_PARTS 2 WORKERLET_SLICE_MOD_PREFIX)
        list(GET WORKERLET_SLICE_PARTS 3 WORKERLET_SLICE_MOD_SUFFIX)
        set(WORKERLET_SLICE_MOD "${WORKERLET_SLICE_MOD_PREFIX}:${WORKERLET_SLICE_MOD_SUFFIX}")
        set(WORKERLET_SLICE_JS "${WORKERLET_GENERATED_DIR}/${WORKERLET_SLICE_OUT}.js")
        set(WORKERLET_SLICE_C "${WORKERLET_GENERATED_DIR}/${WORKERLET_SLICE_OUT}.c")
        add_custom_command(
            OUTPUT "${WORKERLET_SLICE_C}"
            BYPRODUCTS "${WORKERLET_SLICE_JS}"
            COMMAND "${WORKERLET_ESBUILD}" "${CMAKE_CURRENT_SOURCE_DIR}/js/node/${WORKERLET_SLICE_ENTRY}.js"
                --bundle --minify --keep-names --target=esnext --platform=neutral
                --format=esm "--outfile=${WORKERLET_SLICE_JS}"
            COMMAND $<TARGET_FILE:tjsc> -m ${WORKERLET_TJSC_STRIP_FLAGS}
                -o "${WORKERLET_SLICE_C}" -n "${WORKERLET_SLICE_MOD}"
                -p workerlet__ "${WORKERLET_SLICE_JS}"
            DEPENDS tjsc ${WORKERLET_NODE_JS_DEPS}
            VERBATIM
        )
        list(APPEND WORKERLET_NODE_COMPAT_BYTECODE_SRCS "${WORKERLET_SLICE_C}")
    endforeach()

    # Worker engine core (in-tree CMake STATIC target for single-binary
    # source embedders via add_subdirectory/FetchContent; intentionally not
    # added to install(EXPORT workerletTargets)).
    # node:crypto reuses vendored mbedcrypto + ed25519 already linked into tjs
    # (zero OpenSSL::Crypto dependency and zero .data.rel.ro overhead on plain Web Workers).
    add_library(workerlet_worker_core STATIC
        $<TARGET_OBJECTS:workerlet_common>
        src/worker/binding_handle_table.cc
        src/worker/binding_rpc.cc
        src/worker/binding_rpc_ledger.cc
        src/worker/binding_scheduler.cc
        src/worker/binding_stream_table.cc
        src/worker/encoding_tables.cc
        src/worker/fetch_helpers.cc
        src/worker/fetch_http_objects.cc
        src/worker/fetch_url.cc
        src/worker/node_compat.cc
        src/worker/node_crypto.cc
        src/worker/node_zlib.cc
        src/worker/sandbox.cc
        src/worker/sandbox_darwin.cc
        src/worker/sandbox_win32.cc
        src/worker/worker_main.cc
        src/worker/worker_binding_rpc.cc
        src/worker/worker_channels.cc
        src/worker/worker_lifecycle_reclaim.cc
        src/worker/worker_runtime.cc
        src/worker/worker_runtime_internal.h
        src/worker/worker_stream_pump.cc
        "${WORKERLET_BOOTSTRAP_C}"
        "${WORKERLET_BINDING_BRIDGE_C}"
        ${WORKERLET_NODE_COMPAT_BYTECODE_SRCS}
    )
    add_library(workerlet::worker_core ALIAS workerlet_worker_core)
    if(WORKERLET_ENABLE_LTO AND WORKERLET_IPO_SUPPORTED)
        set_property(TARGET workerlet_worker_core PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    target_include_directories(workerlet_worker_core
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${WORKERLET_GENERATED_DIR}"
            "${WORKERLET_TXIKI_OVERLAY}/src"
            "${WORKERLET_TXIKI_OVERLAY}/deps/ada"
            "${WORKERLET_TXIKI_OVERLAY}/deps/miniz"
            "${WORKERLET_TXIKI_OVERLAY}/deps/mbedtls/include"
    )
    target_link_libraries(workerlet_worker_core PUBLIC tjs workerlet_sanitizers)
    if(WIN32)
        target_link_libraries(workerlet_worker_core PUBLIC advapi32 bcrypt)
    endif()
    target_compile_definitions(
        workerlet_worker_core PRIVATE
        "WORKERLET_RUNTIME_VERSION=\"${PROJECT_VERSION}\""
        "WORKERLET_DEBUGGER_ENABLED=$<BOOL:${WORKERLET_ENABLE_DEBUGGER}>"
    )
    if(WORKERLET_ENABLE_ASAN)
        target_compile_definitions(workerlet_worker_core PRIVATE WORKERLET_ASAN_BUILD=1)
    endif()
    if(WORKERLET_ENABLE_TSAN)
        target_compile_definitions(workerlet_worker_core PRIVATE WORKERLET_TSAN_BUILD=1)
    endif()
    set_target_properties(workerlet_worker_core PROPERTIES
        CXX_STANDARD 11
        CXX_STANDARD_REQUIRED ON
    )
    if(MSVC)
        # worker_runtime.cc uses std::optional (MSVC's C++14 mode has no
        # <optional>; GNU/Clang already compile this TU as >= C++17 because
        # their default standard exceeds the requested 11). Windows only —
        # the POSIX build surface stays unchanged.
        set_property(TARGET workerlet_worker_core PROPERTY CXX_STANDARD 17)
        target_compile_definitions(workerlet_worker_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    target_link_libraries(workerlet_worker_core PRIVATE
        workerlet_warnings
        workerlet_warnings_cxx_c99)

    add_executable(workerlet-core
        src/worker/worker_entry.cc
    )
    if(WORKERLET_ENABLE_LTO AND WORKERLET_IPO_SUPPORTED)
        set_property(TARGET workerlet-core PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    target_include_directories(workerlet-core PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(workerlet-core PRIVATE
        workerlet_worker_core
        workerlet_warnings)
    if(WORKERLET_GENERATE_LINK_MAP)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
           CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_link_options(
                workerlet-core PRIVATE
                "LINKER:-Map,${WORKERLET_WORKER_LINK_MAP}")
        else()
            message(FATAL_ERROR
                "WORKERLET_GENERATE_LINK_MAP currently supports GNU/Clang on Linux")
        endif()
    endif()
    set_target_properties(workerlet-core PROPERTIES
        CXX_STANDARD 11
        CXX_STANDARD_REQUIRED ON
        OUTPUT_NAME workerlet-core
    )
    if(MSVC)
        set_property(TARGET workerlet-core PROPERTY CXX_STANDARD 17)
    endif()

    if(WORKERLET_BUILD_BYTECODE_COMPILER)
        # First-party bytecode compiler (M1D-1): compiles module bytecode with
        # the same QuickJS the worker links (the txiki overlay's tjs), emits the
        # canonical attestation and the frozen binary signing message. It never
        # sees a private key; signing is the offline pipeline's job.
        if(EXISTS "/usr/local/opt/openssl@3.5")
            list(APPEND CMAKE_PREFIX_PATH "/usr/local/opt/openssl@3.5")
        elseif(EXISTS "/opt/homebrew/opt/openssl@3.5")
            list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew/opt/openssl@3.5")
        endif()
        find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
        if(NOT TARGET workerlet_jansson)
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/vendor/jansson")
        endif()
        add_executable(workerlet-compile
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/workerlet-compile.cc")
        target_include_directories(workerlet-compile PRIVATE
            "${WORKERLET_GENERATED_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${WORKERLET_TXIKI_OVERLAY}/deps/quickjs"
            "${CMAKE_CURRENT_SOURCE_DIR}/vendor/jansson/src")
        target_link_libraries(workerlet-compile PRIVATE
            tjs
            Iconv::Iconv
            workerlet_jansson
            OpenSSL::Crypto
            workerlet_sanitizers)
        set_target_properties(workerlet-compile PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF)
        target_link_libraries(workerlet-compile PRIVATE workerlet_warnings)
    endif()

    add_dependencies(workerlet_runtime workerlet-core)
endif()
