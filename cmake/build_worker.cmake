if(CAPSID_BUILD_WORKER)
    set(CAPSID_TXIKI_OVERLAY "${CMAKE_CURRENT_BINARY_DIR}/vendor-overlay/txiki.js")
    set(CAPSID_OVERLAY_STAMP "${CAPSID_TXIKI_OVERLAY}/.capsid-overlay-key")

    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ComputeTxikiOverlayKey.cmake")
    capsid_compute_txiki_overlay_key(
        OUT_KEY CAPSID_OVERLAY_KEY
        OUT_PATCHES CAPSID_TXIKI_PATCHES
        OUT_GIT_DEPENDENCIES CAPSID_TXIKI_GIT_DEPENDENCIES
        VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js"
        QUICKJS_TURBO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo"
        PATCH_DIR "${CMAKE_CURRENT_SOURCE_DIR}/patches/txiki"
        PREPARE_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
    )

    set(CAPSID_EXISTING_OVERLAY_KEY "")
    set(CAPSID_EXISTING_OVERLAY_MANIFEST "")
    set(CAPSID_OVERLAY_STAMP_VALID FALSE)
    if(EXISTS "${CAPSID_OVERLAY_STAMP}")
        file(STRINGS "${CAPSID_OVERLAY_STAMP}" CAPSID_STAMP_LINES)
        list(LENGTH CAPSID_STAMP_LINES CAPSID_STAMP_LINE_COUNT)
        if(CAPSID_STAMP_LINE_COUNT EQUAL 3)
            list(GET CAPSID_STAMP_LINES 0 CAPSID_STAMP_SCHEMA)
            list(GET CAPSID_STAMP_LINES 1 CAPSID_STAMP_KEY_LINE)
            list(GET CAPSID_STAMP_LINES 2 CAPSID_STAMP_MANIFEST_LINE)
            if(CAPSID_STAMP_SCHEMA STREQUAL
                    "schema=capsid-txiki-overlay-stamp-v1" AND
               CAPSID_STAMP_KEY_LINE MATCHES "^key=[0-9a-f]+$" AND
               CAPSID_STAMP_MANIFEST_LINE MATCHES
                    "^manifest=[0-9a-f]+$")
                string(REGEX REPLACE "^key=" ""
                    CAPSID_EXISTING_OVERLAY_KEY
                    "${CAPSID_STAMP_KEY_LINE}")
                string(REGEX REPLACE "^manifest=" ""
                    CAPSID_EXISTING_OVERLAY_MANIFEST
                    "${CAPSID_STAMP_MANIFEST_LINE}")
                string(LENGTH "${CAPSID_EXISTING_OVERLAY_KEY}"
                    CAPSID_STAMP_KEY_LENGTH)
                string(LENGTH "${CAPSID_EXISTING_OVERLAY_MANIFEST}"
                    CAPSID_STAMP_MANIFEST_LENGTH)
                if(CAPSID_STAMP_KEY_LENGTH EQUAL 64 AND
                   CAPSID_STAMP_MANIFEST_LENGTH EQUAL 64)
                    set(CAPSID_OVERLAY_STAMP_VALID TRUE)
                endif()
            endif()
        endif()
    endif()

    set(CAPSID_OVERLAY_IS_CURRENT FALSE)
    if(CAPSID_OVERLAY_STAMP_VALID AND
       CAPSID_EXISTING_OVERLAY_KEY STREQUAL CAPSID_OVERLAY_KEY)
        capsid_compute_txiki_overlay_manifest(
            OUT_MANIFEST CAPSID_CURRENT_OVERLAY_MANIFEST
            OVERLAY_DIR "${CAPSID_TXIKI_OVERLAY}"
            PATCHES ${CAPSID_TXIKI_PATCHES}
            ALLOW_MISSING
        )
        if(CAPSID_CURRENT_OVERLAY_MANIFEST STREQUAL
           CAPSID_EXISTING_OVERLAY_MANIFEST)
            set(CAPSID_OVERLAY_IS_CURRENT TRUE)
        endif()
    endif()

    if(NOT CAPSID_OVERLAY_IS_CURRENT)
        # Remove stale overlay before rebuilding.
        file(REMOVE_RECURSE "${CAPSID_TXIKI_OVERLAY}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}"
                "-DCAPSID_VENDOR_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js"
                "-DCAPSID_QUICKJS_TURBO_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo"
                "-DCAPSID_VENDOR_OVERLAY=${CAPSID_TXIKI_OVERLAY}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
            RESULT_VARIABLE CAPSID_PREPARE_RESULT
        )
        if(NOT CAPSID_PREPARE_RESULT EQUAL 0)
            message(FATAL_ERROR "Could not prepare the txiki.js build overlay")
        endif()
        capsid_compute_txiki_overlay_manifest(
            OUT_MANIFEST CAPSID_OVERLAY_MANIFEST
            OVERLAY_DIR "${CAPSID_TXIKI_OVERLAY}"
            PATCHES ${CAPSID_TXIKI_PATCHES}
        )
        # Write stamp via temp file then rename — avoids a truncated stamp
        # if configure is interrupted mid-write.
        set(CAPSID_STAMP_TMP "${CAPSID_OVERLAY_STAMP}.tmp")
        file(WRITE "${CAPSID_STAMP_TMP}"
            "schema=capsid-txiki-overlay-stamp-v1\n"
            "key=${CAPSID_OVERLAY_KEY}\n"
            "manifest=${CAPSID_OVERLAY_MANIFEST}\n")
        file(RENAME "${CAPSID_STAMP_TMP}" "${CAPSID_OVERLAY_STAMP}")
    endif()

    # Re-read the freshly globbed patch list from the key function. Use
    # CONFIGURE_DEPENDS on the patch glob for addition/removal detection.
    file(GLOB CAPSID_TXIKI_PATCHES_GLOB CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/patches/txiki/*.patch")
    file(GLOB_RECURSE CAPSID_TXIKI_COPIED_VENDOR_INPUTS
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

    file(GLOB CAPSID_QUICKJS_CORE_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES FALSE
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo/*.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/quickjs-turbo/*.h")
    list(APPEND CAPSID_TXIKI_COPIED_VENDOR_INPUTS ${CAPSID_QUICKJS_CORE_FILES})

    # Use APPEND so this does not overwrite the CMAKE_CONFIGURE_DEPENDS entries
    # already set by the parent CMakeLists.txt (e.g. docs/data/capability-manifest.json).
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PrepareTxiki.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ComputeTxikiOverlayKey.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/CMakeLists.txt"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/txiki.js/LICENSE"
        ${CAPSID_TXIKI_PATCHES}
        ${CAPSID_TXIKI_GIT_DEPENDENCIES}
        ${CAPSID_TXIKI_COPIED_VENDOR_INPUTS}
    )

    set(BUILD_WITH_FFI OFF CACHE BOOL "" FORCE)
    # Binding v1 §3.3: tjs:sqlite is a grantable module in the restricted
    # build; its paths stay behind the per-origin FS gate (patch 0018).
    set(BUILD_WITH_SQLITE ON CACHE BOOL "" FORCE)
    set(BUILD_WITH_MIMALLOC ${CAPSID_USE_MIMALLOC} CACHE BOOL "" FORCE)
    # txiki's QuickJS allocator (vendor/txiki.js/src/mem.c) calls mi_*
    # directly, so the heap benefit does not need mimalloc's global malloc
    # override. Keeping the override off avoids its ~4GiB virtual reserve
    # colliding with the worker's address-space limit (std::bad_alloc in
    # static builds) and leaves libuv/libstdc++ on the system malloc.
    set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
    # Instrument the runtime dependencies too. MSVC's STL annotations must
    # agree between Ada and Worker; txiki also enables WAMR fake-stack support.
    set(BUILD_WITH_ASAN ${CAPSID_ENABLE_ASAN} CACHE BOOL "" FORCE)
    set(BUILD_WITH_UBSAN ${CAPSID_ENABLE_UBSAN} CACHE BOOL "" FORCE)
    set(BUILD_WITH_WASM ON CACHE BOOL "" FORCE)
    set(BUILD_WITH_LTO ${CAPSID_ENABLE_LTO} CACHE BOOL "" FORCE)
    set(BUILD_WITH_GC_SECTIONS ON CACHE BOOL "" FORCE)
    set(BUILD_TJS_CLI OFF CACHE BOOL "" FORCE)
    set(BUILD_TJS_TEST_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TJS_RESTRICTED_CORE ON CACHE BOOL "" FORCE)
    set(BUILD_TJS_BENCHMARK_SQLITE OFF CACHE BOOL "" FORCE)
    # Linking sanitizer requirements to tjs does not instrument the libraries
    # it consumes. Initialize every nested dependency and code-generator target
    # with the same compile/link requirements. txiki has no TSan switch, and
    # its UBSan switch alone omits the fatal-recovery policy.
    if(CAPSID_ENABLE_UBSAN OR CAPSID_ENABLE_TSAN)
        get_directory_property(CAPSID_SAVED_COMPILE_OPTIONS COMPILE_OPTIONS)
        get_directory_property(CAPSID_SAVED_LINK_OPTIONS LINK_OPTIONS)
        get_target_property(CAPSID_DEPENDENCY_COMPILE_OPTIONS
            capsid_sanitizers INTERFACE_COMPILE_OPTIONS)
        get_target_property(CAPSID_DEPENDENCY_LINK_OPTIONS
            capsid_sanitizers INTERFACE_LINK_OPTIONS)
        add_compile_options(${CAPSID_DEPENDENCY_COMPILE_OPTIONS})
        add_link_options(${CAPSID_DEPENDENCY_LINK_OPTIONS})
    endif()
    add_subdirectory("${CAPSID_TXIKI_OVERLAY}" "${CMAKE_CURRENT_BINARY_DIR}/txiki-build" EXCLUDE_FROM_ALL)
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
            SOURCE "${CAPSID_TXIKI_OVERLAY}/deps/libwebsockets/lib/tls/mbedtls/mbedtls-ssl.c"
            TARGET_DIRECTORY websockets
            APPEND PROPERTY COMPILE_OPTIONS "$<$<COMPILE_LANGUAGE:C>:-fno-lto>")
    endif()
    # Nested runtimes replace the parent Debug optimization with -O0.
    # Restore -O1 after configuring them for instrumented Debug builds,
    # retaining debug symbols and every sanitizer and recovery option.
    if((CAPSID_ENABLE_ASAN OR CAPSID_ENABLE_UBSAN OR CAPSID_ENABLE_TSAN)
            AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        foreach(CAPSID_INSTRUMENTED_RUNTIME_TARGET tjs qjs mbedcrypto mbedx509 mbedtls)
            if(TARGET ${CAPSID_INSTRUMENTED_RUNTIME_TARGET})
                target_compile_options(${CAPSID_INSTRUMENTED_RUNTIME_TARGET} PRIVATE
                    "$<$<CONFIG:Debug>:-O1>")
            endif()
        endforeach()
        unset(CAPSID_INSTRUMENTED_RUNTIME_TARGET)
    endif()
    if(CAPSID_ENABLE_UBSAN OR CAPSID_ENABLE_TSAN)
        # Later targets include an intentionally uninstrumented fake peer.
        # Restore the parent properties instead of leaking dependency flags.
        set_property(DIRECTORY PROPERTY COMPILE_OPTIONS
            "${CAPSID_SAVED_COMPILE_OPTIONS}")
        set_property(DIRECTORY PROPERTY LINK_OPTIONS
            "${CAPSID_SAVED_LINK_OPTIONS}")
        unset(CAPSID_SAVED_COMPILE_OPTIONS)
        unset(CAPSID_SAVED_LINK_OPTIONS)
        unset(CAPSID_DEPENDENCY_COMPILE_OPTIONS)
        unset(CAPSID_DEPENDENCY_LINK_OPTIONS)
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
            add_library(capsid_winiconv STATIC
                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/win-iconv/win_iconv.c")
            target_link_libraries(capsid_winiconv PRIVATE capsid_sanitizers)
            target_include_directories(capsid_winiconv PUBLIC
                "${CMAKE_CURRENT_SOURCE_DIR}/vendor/win-iconv")
            add_library(Iconv::Iconv ALIAS capsid_winiconv)
        endif()
    else()
        find_package(Iconv REQUIRED)
    endif()
    # Keep SQLite policy on the embedded target in the private overlay.
    get_target_property(CAPSID_SQLITE_DEFINES sqlite3 COMPILE_DEFINITIONS)
    list(REMOVE_ITEM CAPSID_SQLITE_DEFINES SQLITE_OMIT_PROGRESS_CALLBACK
        SQLITE_DEFAULT_CACHE_SIZE=-16000)
    set_property(TARGET sqlite3 PROPERTY COMPILE_DEFINITIONS
        ${CAPSID_SQLITE_DEFINES} SQLITE_DEFAULT_CACHE_SIZE=-2000
        SQLITE_MEMDB_DEFAULT_MAXSIZE=16777216)
    set(CAPSID_VEC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite-vec")
    target_sources(sqlite3 PRIVATE "${CAPSID_VEC_DIR}/sqlite-vec.c")
    set_property(SOURCE "${CAPSID_VEC_DIR}/sqlite-vec.c" TARGET_DIRECTORY sqlite3
        APPEND PROPERTY COMPILE_DEFINITIONS SQLITE_CORE SQLITE_VEC_STATIC SQLITE_VEC_OMIT_FS)
    # Static SQLite exposes mutex functions as symbols, not optional API pointers.
    set_property(SOURCE "${CAPSID_VEC_DIR}/sqlite-vec.c" TARGET_DIRECTORY sqlite3
        APPEND PROPERTY COMPILE_OPTIONS "$<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-pointer-bool-conversion>")
    # txiki otherwise embeds the upstream precompiled SQLite module and
    # never reads our patched JS source.
    set(CAPSID_SQLITE_JS "${CAPSID_TXIKI_OVERLAY}/src/js/stdlib/sqlite.js")
    set(CAPSID_SQLITE_INC "${CAPSID_GENERATED_DIR}/capsid_sqlite.inc")
    add_custom_command(
        OUTPUT "${CAPSID_SQLITE_INC}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CAPSID_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:tjsc> -m -s -s -n "tjs:sqlite"
            -o "${CAPSID_SQLITE_INC}" -p tjs__ "${CAPSID_SQLITE_JS}"
        DEPENDS tjsc "${CAPSID_SQLITE_JS}"
        VERBATIM
    )
    set(CAPSID_BUILTINS_INC "${CAPSID_GENERATED_DIR}/capsid_builtins.inc")
    add_custom_command(
        OUTPUT "${CAPSID_BUILTINS_INC}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CAPSID_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:tjsc> -B -s -o "${CAPSID_BUILTINS_INC}"
        DEPENDS tjsc
        VERBATIM
    )
    add_custom_target(capsid_builtin_modules DEPENDS "${CAPSID_SQLITE_INC}" "${CAPSID_BUILTINS_INC}")
    add_dependencies(tjs capsid_builtin_modules)
    target_include_directories(tjs PRIVATE "${CAPSID_GENERATED_DIR}")
    target_include_directories(tjs PRIVATE "${CAPSID_VEC_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src/worker")
    target_sources(tjs PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/sqlite_policy.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/sqlite_bigram.c"
    )
    target_sources(tjs PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/txiki_restricted_core.c"
    )
    set(CAPSID_RESTRICTED_RETAINED_TU_MARKERS OFF)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
            CMAKE_C_COMPILER_ID MATCHES "Clang" AND
            CAPSID_ENABLE_LTO AND CAPSID_IPO_SUPPORTED)
        set(CAPSID_RESTRICTED_RETAINED_TU_MARKERS ON)
        get_target_property(CAPSID_RESTRICTED_TU_SOURCES tjs SOURCES)
        get_target_property(CAPSID_RESTRICTED_TU_SOURCE_DIR tjs SOURCE_DIR)
        foreach(CAPSID_RESTRICTED_TU_SOURCE IN LISTS CAPSID_RESTRICTED_TU_SOURCES)
            if(CAPSID_RESTRICTED_TU_SOURCE MATCHES "\\.c$")
                get_filename_component(CAPSID_RESTRICTED_TU_PATH
                    "${CAPSID_RESTRICTED_TU_SOURCE}" ABSOLUTE
                    BASE_DIR "${CAPSID_RESTRICTED_TU_SOURCE_DIR}")
                set_property(SOURCE "${CAPSID_RESTRICTED_TU_PATH}"
                    TARGET_DIRECTORY tjs APPEND PROPERTY COMPILE_DEFINITIONS
                    "CAPSID_RESTRICTED_TU_NAME=\"${CAPSID_RESTRICTED_TU_PATH}\"")
            endif()
        endforeach()
        target_compile_options(tjs PRIVATE
            "$<$<COMPILE_LANGUAGE:C>:-include${CMAKE_CURRENT_SOURCE_DIR}/src/worker/restricted_worker_tu_marker.h>")
    endif()
    # Consumers compile C++ against this runtime too (including the shared-loop
    # and Binding tests), so carry the same sanitizer usage requirements.
    target_link_libraries(tjs PUBLIC Iconv::Iconv capsid_sanitizers)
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

    if(CAPSID_ESBUILD_EXECUTABLE)
        set(CAPSID_ESBUILD "${CAPSID_ESBUILD_EXECUTABLE}")
    elseif(WIN32)
        # npm's .bin/esbuild entry is a shell wrapper on Windows; call the
        # platform binary directly.
        set(CAPSID_ESBUILD
            "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/@esbuild/win32-x64/esbuild.exe")
    else()
        set(CAPSID_ESBUILD
            "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/.bin/esbuild")
    endif()
    if(NOT EXISTS "${CAPSID_ESBUILD}")
        message(FATAL_ERROR
            "esbuild is missing; run npm ci --ignore-scripts")
    endif()

    file(GLOB_RECURSE CAPSID_BOOTSTRAP_DEPS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/*.js"
        "${CAPSID_TXIKI_OVERLAY}/src/js/polyfills/*.js"
    )
    # Keep the generated upstream bundle intact. Scope its global writes to a
    # private object so loading one constructor cannot restore a deleted sibling.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/streams.js")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/js/streams.js" CAPSID_STREAMS_SOURCE)
    file(CONFIGURE OUTPUT "${CAPSID_GENERATED_DIR}/stream-module.js" CONTENT
        "import { streamGlobals as globalThis, streamObject as Object, streamPromise as Promise } from 'capsid-stream-globals';\n@CAPSID_STREAMS_SOURCE@" @ONLY)
    unset(CAPSID_STREAMS_SOURCE)
    set(CAPSID_BOOTSTRAP_JS "${CAPSID_GENERATED_DIR}/bootstrap.js")
    set(CAPSID_BOOTSTRAP_C "${CAPSID_GENERATED_DIR}/bootstrap.c")

    add_custom_command(
        OUTPUT "${CAPSID_BOOTSTRAP_JS}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CAPSID_GENERATED_DIR}"
        COMMAND "${CAPSID_ESBUILD}"
            "${CMAKE_CURRENT_SOURCE_DIR}/js/bootstrap.js"
            --bundle
            --minify
            --keep-names
            --target=esnext
            --platform=neutral
            --format=esm
            --external:tjs:*
            "--alias:txiki-polyfills=${CAPSID_TXIKI_OVERLAY}/src/js/polyfills"
            "--alias:capsid-runtime-intrinsics=${CMAKE_CURRENT_SOURCE_DIR}/js/runtime-intrinsics.js"
            "--alias:capsid-stream-globals=${CMAKE_CURRENT_SOURCE_DIR}/js/stream-globals.js"
            "--alias:capsid-streams=${CAPSID_GENERATED_DIR}/stream-module.js"
            "--alias:urlpattern-polyfill=${CMAKE_CURRENT_SOURCE_DIR}/node_modules/urlpattern-polyfill/dist/urlpattern.js"
            "--outfile=${CAPSID_BOOTSTRAP_JS}"
        DEPENDS ${CAPSID_BOOTSTRAP_DEPS} "${CAPSID_GENERATED_DIR}/stream-module.js"
        VERBATIM
    )
    # Non-debugger builds strip line-1 pc2line debug tables (-s -s,
    # JS_WRITE_OBJ_STRIP_DEBUG) while preserving b->func_name so Error.stack
    # function names remain intact and QJS_GetErrorSourceLocation skips stripped
    # internal bootstrap frames straight to the calling user JS source location.
    if(CAPSID_ENABLE_DEBUGGER)
        set(CAPSID_TJSC_STRIP_FLAGS -s)
    else()
        set(CAPSID_TJSC_STRIP_FLAGS -s -s)
    endif()
    add_custom_command(
        OUTPUT "${CAPSID_BOOTSTRAP_C}"
        COMMAND $<TARGET_FILE:tjsc>
            -m ${CAPSID_TJSC_STRIP_FLAGS}
            -o "${CAPSID_BOOTSTRAP_C}"
            -n "tjs:internal/capsid-bootstrap"
            -p capsid__
            "${CAPSID_BOOTSTRAP_JS}"
        DEPENDS tjsc "${CAPSID_BOOTSTRAP_JS}"
        VERBATIM
    )
    # Keep RPC constructors and proxies out of the zero-Binding bytecode.
    set(CAPSID_BINDING_BRIDGE_C "${CAPSID_GENERATED_DIR}/binding_bridge.c")
    set(CAPSID_BINDING_BRIDGE_JS "${CAPSID_GENERATED_DIR}/binding_bridge.js")
    add_custom_command(
        OUTPUT "${CAPSID_BINDING_BRIDGE_C}"
        BYPRODUCTS "${CAPSID_BINDING_BRIDGE_JS}"
        COMMAND "${CAPSID_ESBUILD}" "${CMAKE_CURRENT_SOURCE_DIR}/js/binding-rpc-bridge.js"
            --bundle --minify --keep-names --target=esnext --platform=neutral
            --format=esm --external:tjs:* "--outfile=${CAPSID_BINDING_BRIDGE_JS}"
        COMMAND $<TARGET_FILE:tjsc> -m ${CAPSID_TJSC_STRIP_FLAGS}
            -o "${CAPSID_BINDING_BRIDGE_C}" -n "tjs:internal/capsid-binding-bridge"
            -p capsid__ "${CAPSID_BINDING_BRIDGE_JS}"
        DEPENDS tjsc "${CMAKE_CURRENT_SOURCE_DIR}/js/binding-rpc-bridge.js"
        VERBATIM
    )

    # Separate lazy .rodata bytecode slices for v0.7.0 nodejs_compat (zero
    # startup/heap cost when CAPSID_PROTOCOL_CAP_NODEJS_COMPAT is inactive).
    file(GLOB CAPSID_NODE_JS_DEPS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/js/node/*.js")
    set(CAPSID_NODE_COMPAT_BYTECODE_SRCS "")
    foreach(CAPSID_NODE_SLICE IN ITEMS
        "globals:node_compat_globals:tjs:internal/capsid-node-globals"
        "core_modules:node_compat_core:tjs:internal/capsid-node-core"
        "crypto:node_compat_crypto:tjs:internal/capsid-node-crypto"
        "zlib:node_compat_zlib:tjs:internal/capsid-node-zlib"
        "stream:node_compat_stream:tjs:internal/capsid-node-stream")
        string(REPLACE ":" ";" CAPSID_SLICE_PARTS "${CAPSID_NODE_SLICE}")
        list(GET CAPSID_SLICE_PARTS 0 CAPSID_SLICE_ENTRY)
        list(GET CAPSID_SLICE_PARTS 1 CAPSID_SLICE_OUT)
        list(GET CAPSID_SLICE_PARTS 2 CAPSID_SLICE_MOD_PREFIX)
        list(GET CAPSID_SLICE_PARTS 3 CAPSID_SLICE_MOD_SUFFIX)
        set(CAPSID_SLICE_MOD "${CAPSID_SLICE_MOD_PREFIX}:${CAPSID_SLICE_MOD_SUFFIX}")
        set(CAPSID_SLICE_JS "${CAPSID_GENERATED_DIR}/${CAPSID_SLICE_OUT}.js")
        set(CAPSID_SLICE_C "${CAPSID_GENERATED_DIR}/${CAPSID_SLICE_OUT}.c")
        add_custom_command(
            OUTPUT "${CAPSID_SLICE_C}"
            BYPRODUCTS "${CAPSID_SLICE_JS}"
            COMMAND "${CAPSID_ESBUILD}" "${CMAKE_CURRENT_SOURCE_DIR}/js/node/${CAPSID_SLICE_ENTRY}.js"
                --bundle --minify --keep-names --target=esnext --platform=neutral
                --format=esm "--outfile=${CAPSID_SLICE_JS}"
            COMMAND $<TARGET_FILE:tjsc> -m ${CAPSID_TJSC_STRIP_FLAGS}
                -o "${CAPSID_SLICE_C}" -n "${CAPSID_SLICE_MOD}"
                -p capsid__ "${CAPSID_SLICE_JS}"
            DEPENDS tjsc ${CAPSID_NODE_JS_DEPS}
            VERBATIM
        )
        list(APPEND CAPSID_NODE_COMPAT_BYTECODE_SRCS "${CAPSID_SLICE_C}")
    endforeach()

    # Worker engine core (in-tree CMake STATIC target for single-binary
    # source embedders via add_subdirectory/FetchContent; intentionally not
    # added to install(EXPORT CapsidTargets)).
    # node:crypto reuses vendored mbedcrypto + ed25519 already linked into tjs
    # (zero OpenSSL::Crypto dependency and zero .data.rel.ro overhead on plain Web Workers).
    add_library(capsid_worker_core STATIC
        $<TARGET_OBJECTS:capsid_common>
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
        "${CAPSID_BOOTSTRAP_C}"
        "${CAPSID_BINDING_BRIDGE_C}"
        ${CAPSID_NODE_COMPAT_BYTECODE_SRCS}
    )
    add_library(Capsid::capsid_worker_core ALIAS capsid_worker_core)
    if(CAPSID_ENABLE_LTO AND CAPSID_IPO_SUPPORTED)
        set_property(TARGET capsid_worker_core PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    target_include_directories(capsid_worker_core
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CAPSID_GENERATED_DIR}"
            "${CAPSID_TXIKI_OVERLAY}/src"
            "${CAPSID_TXIKI_OVERLAY}/deps/ada"
            "${CAPSID_TXIKI_OVERLAY}/deps/miniz"
            "${CAPSID_TXIKI_OVERLAY}/deps/mbedtls/include"
    )
    target_link_libraries(capsid_worker_core PUBLIC tjs capsid_sanitizers)
    if(WIN32)
        target_link_libraries(capsid_worker_core PUBLIC advapi32 bcrypt)
    endif()
    target_compile_definitions(
        capsid_worker_core PRIVATE
        "CAPSID_RUNTIME_VERSION=\"${PROJECT_VERSION}\""
        "CAPSID_DEBUGGER_ENABLED=$<BOOL:${CAPSID_ENABLE_DEBUGGER}>"
    )
    if(CAPSID_ENABLE_ASAN)
        target_compile_definitions(capsid_worker_core PRIVATE CAPSID_ASAN_BUILD=1)
    endif()
    if(CAPSID_ENABLE_TSAN)
        target_compile_definitions(capsid_worker_core PRIVATE CAPSID_TSAN_BUILD=1)
    endif()
    set_target_properties(capsid_worker_core PROPERTIES
        CXX_STANDARD 11
        CXX_STANDARD_REQUIRED ON
    )
    if(MSVC)
        # worker_runtime.cc uses std::optional (MSVC's C++14 mode has no
        # <optional>; GNU/Clang already compile this TU as >= C++17 because
        # their default standard exceeds the requested 11). Windows only —
        # the POSIX build surface stays unchanged.
        set_property(TARGET capsid_worker_core PROPERTY CXX_STANDARD 17)
        target_compile_definitions(capsid_worker_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    target_link_libraries(capsid_worker_core PRIVATE
        capsid_warnings
        capsid_warnings_cxx_c99)

    add_executable(capsid-worker
        src/worker/worker_entry.cc
    )
    if(CAPSID_ENABLE_LTO AND CAPSID_IPO_SUPPORTED)
        set_property(TARGET capsid-worker PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
    target_include_directories(capsid-worker PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(capsid-worker PRIVATE
        capsid_worker_core
        capsid_warnings)
    if(CAPSID_GENERATE_LINK_MAP)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
           CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_link_options(
                capsid-worker PRIVATE
                "LINKER:-Map,${CAPSID_WORKER_LINK_MAP}")
        else()
            message(FATAL_ERROR
                "CAPSID_GENERATE_LINK_MAP currently supports GNU/Clang on Linux")
        endif()
    endif()
    set_target_properties(capsid-worker PROPERTIES
        CXX_STANDARD 11
        CXX_STANDARD_REQUIRED ON
        OUTPUT_NAME capsid-worker
    )
    if(MSVC)
        set_property(TARGET capsid-worker PROPERTY CXX_STANDARD 17)
    endif()

    if(CAPSID_BUILD_BYTECODE_COMPILER)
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
        if(NOT TARGET capsid_jansson)
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/vendor/jansson")
        endif()
        add_executable(capsid-bytecode-compile
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/capsid-bytecode-compile.cc")
        target_include_directories(capsid-bytecode-compile PRIVATE
            "${CAPSID_GENERATED_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CAPSID_TXIKI_OVERLAY}/deps/quickjs"
            "${CMAKE_CURRENT_SOURCE_DIR}/vendor/jansson/src")
        target_link_libraries(capsid-bytecode-compile PRIVATE
            tjs
            Iconv::Iconv
            capsid_jansson
            OpenSSL::Crypto
            capsid_sanitizers)
        set_target_properties(capsid-bytecode-compile PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF)
        target_link_libraries(capsid-bytecode-compile PRIVATE capsid_warnings)
    endif()

    add_dependencies(capsid_runtime capsid-worker)
endif()
