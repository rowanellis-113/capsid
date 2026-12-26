cmake_minimum_required(VERSION 3.18)

project(workerlet_runtime VERSION 0.7.1 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)

if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR
        "workerlet builds on Windows with MSVC only: the Ninja generator "
        "otherwise picks mingw gcc off PATH, which cannot build the "
        "CRT/winsock port. Pass -DCMAKE_C_COMPILER=cl "
        "-DCMAKE_CXX_COMPILER=cl alongside -G Ninja.")
endif()

if(MSVC)
    include(cmake/msvc_dependency_prefix.cmake)
    # Static CRT everywhere: the vendored txiki.js build pins
    # CMAKE_MSVC_RUNTIME_LIBRARY to MultiThreaded (its CMakeLists.txt line
    # 23), and vcpkg's x64-windows-static triplet links /MT libraries, so
    # mixing in the default /MD runtime would fail at link time with
    # LNK2038 mismatches. workerlet's Windows package is fully static for the
    # same self-containment reason as the musl Linux package.
    cmake_policy(SET CMP0091 NEW)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    # Every project and vendored source is UTF-8 (comments include
    # em-dashes etc.). MSVC otherwise assumes the ANSI codepage, and C4819
    # becomes a hard error under /WX on non-Western-locale machines.
    add_compile_options(/utf-8)
    # single_worker_server.cc is compiled into ~20 host/test targets; in
    # Debug, MSVC emits one COMDAT section per inline function and blows
    # past the default 2^16-section object limit (C1128). /bigobj lifts
    # the limit and is inert for ordinary TUs.
    add_compile_options(/bigobj)
    # The portability layer deliberately uses the POSIX-named CRT entry
    # points (open/read/write/close/...); without these defines every
    # such call warns C4996 and fails /WX. The secure-CRT deprecations
    # (fopen/strcpy families) are suppressed too: this codebase is a
    # POSIX port with explicit bounds checking and never relied on the
    # ISO-secure variants; warning-level correctness still gates through
    # /W4 /WX.
    add_compile_definitions(
        _CRT_NONSTDC_NO_DEPRECATE
        _CRT_SECURE_NO_DEPRECATE
    )
endif()

option(WORKERLET_BUILD_WORKER "Build the txiki.js worker process" ON)
option(WORKERLET_BUILD_BYTECODE_COMPILER
    "Build the offline OpenSSL-attested workerlet-compile CLI" ON)
option(WORKERLET_BUILD_HOST "Build the first-party workerlet Host" OFF)
option(WORKERLET_BUILD_BENCH_TOOLS
    "Build Linux benchmark helper binaries (cold-start, and loadgen when Go is installed)" ON)
option(WORKERLET_STATIC_PROVIDERS
    "Link OpenSSL and Boost statically (required for release packaging)" ON)
option(WORKERLET_ENABLE_DEBUGGER "Enable single-worker loopback CDP debugger core" OFF)
option(WORKERLET_STRICT_WARNINGS "Treat workerlet Runtime warnings as errors" ON)
option(WORKERLET_USE_MIMALLOC "Use mimalloc for the txiki.js worker" OFF)
option(WORKERLET_ENABLE_LTO "Enable interprocedural optimization for production targets" ON)
if(WIN32 AND WORKERLET_ENABLE_LTO)
    # MSVC /GL binds operator new/delete at compile time, so replaceable
    # global overrides — which the ABI guard tests use to inject
    # allocation failures — no longer intercept allocations in IPO'd
    # translation units. Disable IPO on Windows to keep that contract
    # testable (GCC/Clang preserve the replaceable symbols under LTO).
    set(WORKERLET_ENABLE_LTO OFF CACHE BOOL
        "Enable interprocedural optimization for production targets" FORCE)
    message(STATUS "Disabling WORKERLET_ENABLE_LTO on Windows (MSVC /GL binds "
        "replaceable operator new/delete)")
endif()
option(WORKERLET_ENABLE_ASAN "Build all runtime targets with AddressSanitizer" OFF)
option(WORKERLET_ENABLE_UBSAN "Build all runtime targets with UndefinedBehaviorSanitizer" OFF)
option(WORKERLET_ENABLE_TSAN "Build all runtime targets with ThreadSanitizer" OFF)
option(WORKERLET_BUILD_FUZZERS "Build the libFuzzer protocol boundary targets" OFF)

set(WORKERLET_SANDBOX_PROFILE "production" CACHE STRING
    "Linux sandbox policy: production or sanitizer (diagnostic builds only)")
set_property(CACHE WORKERLET_SANDBOX_PROFILE PROPERTY STRINGS production sanitizer)
if(NOT WORKERLET_SANDBOX_PROFILE STREQUAL "production" AND
   NOT WORKERLET_SANDBOX_PROFILE STREQUAL "sanitizer")
    message(FATAL_ERROR "WORKERLET_SANDBOX_PROFILE must be production or sanitizer")
endif()
if(WORKERLET_SANDBOX_PROFILE STREQUAL "sanitizer")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The sanitizer sandbox profile is Linux-only")
    endif()
    if(NOT (WORKERLET_ENABLE_ASAN OR WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN))
        message(FATAL_ERROR "The sanitizer sandbox profile requires sanitizer instrumentation")
    endif()
endif()
option(WORKERLET_GENERATE_LINK_MAP
    "Generate a workerlet-core linker map for artifact audits" OFF)
option(WORKERLET_ENABLE_FFI_CAPABILITY
    "Enable the process-escape FFI capability (not implemented)" OFF)
option(WORKERLET_ENABLE_RAW_SOCKET_CAPABILITY
    "Enable the process-escape raw-socket capability (not implemented)" OFF)
set(WORKERLET_WPT_ROOT "" CACHE PATH
    "Optional checkout of the WPT repository at the revision locked by tests/wpt/manifest.json")
set(WORKERLET_SANDBOX_TEST_DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/sandbox-test-data"
    CACHE PATH "Filesystem test data and TLS CA fixtures; use a native Linux filesystem for Landlock tests")
set(WORKERLET_ESBUILD_EXECUTABLE "" CACHE FILEPATH
    "Optional host esbuild executable (defaults to root node_modules)")

if(WORKERLET_ENABLE_FFI_CAPABILITY OR
   WORKERLET_ENABLE_RAW_SOCKET_CAPABILITY OR
   (DEFINED BUILD_WITH_FFI AND BUILD_WITH_FFI))
    message(FATAL_ERROR
        "FFI/raw-socket escape capabilities are intentionally unavailable: "
        "they can bypass ordinary JavaScript policy and require a separate "
        "audited ABI, OS-sandbox profile and negative-test suite")
endif()
set(WORKERLET_WORKER_LINK_MAP
    "${CMAKE_CURRENT_BINARY_DIR}/workerlet-core.map" CACHE FILEPATH
    "workerlet-core linker map path when WORKERLET_GENERATE_LINK_MAP is enabled")

if(WORKERLET_ENABLE_ASAN OR WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN OR
   WORKERLET_BUILD_FUZZERS)
    if(WORKERLET_USE_MIMALLOC)
        message(FATAL_ERROR
            "Sanitizer and fuzz builds require the system allocator; "
            "configure with WORKERLET_USE_MIMALLOC=OFF")
    endif()
    if(WORKERLET_ENABLE_LTO)
        message(STATUS "Disabling WORKERLET_ENABLE_LTO for sanitizer/fuzz instrumentation")
        set(WORKERLET_ENABLE_LTO OFF CACHE BOOL
            "Enable interprocedural optimization for production targets" FORCE)
    endif()
endif()
if(WORKERLET_ENABLE_TSAN AND (WORKERLET_ENABLE_ASAN OR WORKERLET_ENABLE_UBSAN))
    message(FATAL_ERROR
        "TSan cannot be combined with ASan or UBSan; use a dedicated build")
endif()
if(MSVC AND (WORKERLET_ENABLE_UBSAN OR WORKERLET_BUILD_FUZZERS))
    message(FATAL_ERROR "UBSan and libFuzzer builds are not supported with MSVC")
endif()
if(WORKERLET_BUILD_FUZZERS AND NOT BUILD_TESTING)
    message(FATAL_ERROR "WORKERLET_BUILD_FUZZERS requires BUILD_TESTING=ON")
endif()
if(WORKERLET_BUILD_FUZZERS AND
   NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "WORKERLET_BUILD_FUZZERS requires Clang or AppleClang")
endif()

include(cmake/CheckBuildPrerequisites.cmake)
workerlet_check_build_prerequisites()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(WORKERLET_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(WORKERLET_CAPABILITY_MANIFEST
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/data/capability-manifest.json")
set(WORKERLET_LOCKED_IDENTITY_MANIFEST
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/data/txiki-upgrade-baseline.json"
    CACHE FILEPATH
    "Locked vendor/QuickJS manifest backing the bytecode-compatibility record")
set_property(
    DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WORKERLET_CAPABILITY_MANIFEST}"
    "${WORKERLET_LOCKED_IDENTITY_MANIFEST}"
)
file(SHA256
    "${WORKERLET_CAPABILITY_MANIFEST}"
    WORKERLET_CAPABILITY_MANIFEST_SHA256
)
file(MAKE_DIRECTORY "${WORKERLET_GENERATED_DIR}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/capability_manifest_hash.h.in"
    "${WORKERLET_GENERATED_DIR}/capability_manifest_hash.h"
    @ONLY
)

add_library(workerlet_sanitizers INTERFACE)
add_library(workerlet_warnings INTERFACE)
add_library(workerlet_warnings_cxx_c99 INTERFACE)
add_library(workerlet_warnings_no_maybe_uninit INTERFACE)
if(WORKERLET_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(workerlet_warnings INTERFACE /W4 /WX)
    else()
        target_compile_options(workerlet_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(workerlet_warnings_cxx_c99 INTERFACE
            "$<$<COMPILE_LANGUAGE:CXX>:-Wno-c99-extensions>")
        # GCC 13/14 reports spurious -Wmaybe-uninitialized inside Boost.Beast and
        # std::optional/std::variant headers under sanitizer instrumentation,
        # and GCC 14 reports spurious -Wstringop-overflow inside libstdc++
        # std::vector::_M_range_insert at -O3 (GCC PR109531 / PR114758).
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
            target_compile_options(workerlet_warnings_no_maybe_uninit INTERFACE
                -Wno-maybe-uninitialized)
            if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "14.0")
                target_compile_options(workerlet_warnings INTERFACE
                    "$<$<COMPILE_LANGUAGE:CXX>:-Wno-error=stringop-overflow>")
            endif()
        endif()
    endif()
endif()
if(WORKERLET_SANDBOX_PROFILE STREQUAL "sanitizer")
    target_compile_definitions(workerlet_sanitizers INTERFACE WORKERLET_SANITIZER_SANDBOX=1)
endif()

if(WORKERLET_ENABLE_ASAN)
    if(MSVC)
        target_compile_options(workerlet_sanitizers INTERFACE /fsanitize=address)
    else()
        target_compile_options(workerlet_sanitizers INTERFACE
            -fsanitize=address
            -fno-omit-frame-pointer
            -fno-sanitize-recover=all
        )
        target_link_options(workerlet_sanitizers INTERFACE -fsanitize=address)
    endif()
endif()
if(WORKERLET_ENABLE_UBSAN)
    target_compile_options(workerlet_sanitizers INTERFACE
        -fsanitize=undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(workerlet_sanitizers INTERFACE -fsanitize=undefined)
endif()
if(WORKERLET_ENABLE_TSAN)
    if(MSVC)
        message(FATAL_ERROR "TSan requires Clang or GCC on Linux")
    endif()
    # GCC 15.x regressed: libstdc++'s std::atomic_thread_fence trips
    # -Werror=tsan in every translation unit that includes <atomic>.
    # Demote ONLY that warning class so the TSan instrumentation itself
    # stays on — this is a downgraded compile diagnostic, never a race
    # suppression. Clang does not need it (and is rejected below when its
    # TSan runtime is missing).
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        target_compile_options(workerlet_sanitizers INTERFACE -Wno-error=tsan)
    endif()
    target_compile_options(workerlet_sanitizers INTERFACE
        -fsanitize=thread
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(workerlet_sanitizers INTERFACE -fsanitize=thread)
    # Clang on Alpine/musl ships no TSan runtime (libclang_rt.tsan_cxx.a).
    # Fail at configure time with the remedy instead of at link time with
    # an incomprehensible missing-library error.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" -print-runtime-dir
            OUTPUT_VARIABLE WORKERLET_CLANG_RUNTIME_DIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE WORKERLET_CLANG_RUNTIME_RESULT
        )
        # Distro layouts suffix the runtime with the target triple
        # (Ubuntu: libclang_rt.tsan_cxx-x86_64.a); the linker resolves the
        # suffixed form automatically, so accept either spelling.
        file(GLOB WORKERLET_CLANG_TSAN_RUNTIMES
             "${WORKERLET_CLANG_RUNTIME_DIR}/libclang_rt.tsan_cxx*.a")
        if(NOT WORKERLET_CLANG_RUNTIME_RESULT EQUAL 0 OR
           NOT WORKERLET_CLANG_TSAN_RUNTIMES)
            message(FATAL_ERROR
                "Clang TSan runtime is not installed (Alpine/musl ships no "
                "libclang_rt.tsan_cxx.a). Configure with GCC instead: "
                "-DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc")
        endif()
    endif()
endif()

# Shared zero-dependency protocol/policy/validation object library compiled once
# and folded into both workerlet_runtime (preserving a single self-contained
# libworkerlet_runtime archive for C/C++/FFI embedders and install(EXPORT)) and
# workerlet_worker_core.
if(APPLE)
    # Consumers include workerlet_common via TARGET_OBJECTS, without link propagation.
    find_library(WORKERLET_COREFOUNDATION CoreFoundation REQUIRED)
    link_libraries("${WORKERLET_COREFOUNDATION}")
endif()

add_library(workerlet_common OBJECT
    src/common/capability_policy.cc
    src/common/channel_io.cc
    src/common/channel_registry.cc
    src/common/egress_policy.cc
    src/common/ipc_validation.cc
    src/common/protocol.cc
    src/common/response_headers.cc
    src/common/sandbox_win32_token.cc
)
set_target_properties(workerlet_common PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(workerlet_common PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${WORKERLET_GENERATED_DIR}"
)
target_link_libraries(workerlet_common PUBLIC workerlet_sanitizers)
target_link_libraries(workerlet_common PRIVATE workerlet_warnings)
if(WORKERLET_ENABLE_ASAN)
    target_compile_definitions(workerlet_common PRIVATE WORKERLET_ASAN_BUILD=1)
endif()
if(WORKERLET_ENABLE_TSAN)
    target_compile_definitions(workerlet_common PRIVATE WORKERLET_TSAN_BUILD=1)
endif()

add_library(workerlet_runtime STATIC
    $<TARGET_OBJECTS:workerlet_common>
    src/runtime/audit.cc
    src/runtime/build_info.cc
    src/runtime/client.cc
    src/runtime/cpu_topology.cc
    src/runtime/memory_metrics.cc
    src/runtime/sandboxed_compile.cc
)
add_library(workerlet::runtime ALIAS workerlet_runtime)
set_target_properties(workerlet_runtime PROPERTIES OUTPUT_NAME workerlet_runtime EXPORT_NAME runtime)
target_link_libraries(workerlet_runtime PUBLIC workerlet_sanitizers)
if(WIN32)
    # egress_policy uses inet_pton/ntohs; sandbox_win32_token uses advapi32
    # security APIs; every consumer of the runtime must carry both.
    target_link_libraries(workerlet_runtime PUBLIC ws2_32 advapi32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(workerlet_runtime PUBLIC Threads::Threads)
endif()
if(WORKERLET_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT WORKERLET_IPO_SUPPORTED OUTPUT WORKERLET_IPO_ERROR)
    if(WORKERLET_IPO_SUPPORTED)
        set_property(TARGET workerlet_runtime PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        message(WARNING
            "WORKERLET_ENABLE_LTO requested but unsupported: ${WORKERLET_IPO_ERROR}")
    endif()
endif()
target_include_directories(workerlet_runtime
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${WORKERLET_GENERATED_DIR}"
)
target_compile_definitions(workerlet_runtime PRIVATE WORKERLET_WORKER_DEFAULT_PATH="workerlet-core")
if(WORKERLET_ENABLE_ASAN)
    # ASan reserves a very large shadow address range. A production RLIMIT_AS
    # default prevents the instrumented worker from mapping that range, so
    # sanitizer builds retain the QuickJS heap limit but leave RLIMIT_AS off.
    target_compile_definitions(workerlet_runtime PRIVATE WORKERLET_ASAN_BUILD=1)
endif()
if(WORKERLET_ENABLE_TSAN)
    # TSan reserves shadow memory across a large virtual range as well; the
    # same RLIMIT_AS carve-out applies (see WORKERLET_ASAN_BUILD).
    target_compile_definitions(workerlet_runtime PRIVATE WORKERLET_TSAN_BUILD=1)
endif()

target_link_libraries(workerlet_runtime PRIVATE $<BUILD_INTERFACE:workerlet_warnings>)


# --- Sub-sections ---
# OpenSSL is the digest/signature provider for the shipped binaries
# (workerlet-compile, workerlet). Release packaging links it statically
# so shipped archives carry no undeclared dynamic dependencies. Local developers
# on distros without static archives may configure -DWORKERLET_STATIC_PROVIDERS=OFF.
if(WORKERLET_STATIC_PROVIDERS)
    set(OPENSSL_USE_STATIC_LIBS TRUE CACHE BOOL
        "link OpenSSL statically into shipped binaries" FORCE)
else()
    set(OPENSSL_USE_STATIC_LIBS FALSE CACHE BOOL
        "link OpenSSL statically into shipped binaries" FORCE)
endif()
include(cmake/build_worker.cmake)
include(cmake/build_host.cmake)
include(cmake/build_bench_tools.cmake)
include(cmake/build_tests.cmake)

# --- Single generated build-identity source ---
# One canonical record shared by workerlet_runtime, workerlet-core and
# workerlet-compile. Locked inputs come from
# docs/data/txiki-upgrade-baseline.json; with WORKERLET_BUILD_WORKER=ON the locked
# values are validated against the prepared overlay and any mismatch fails
# the configure step.
include(cmake/ComputeBuildIdentity.cmake)
include(TestBigEndian)
test_big_endian(WORKERLET_WORDS_BIG_ENDIAN)
if(WORKERLET_WORDS_BIG_ENDIAN)
    set(WORKERLET_BUILD_ENDIANNESS "big")
else()
    set(WORKERLET_BUILD_ENDIANNESS "little")
endif()
# Compile flags that affect QuickJS bytecode compatibility. Kept canonical
# and stable for a given configuration; bytecode never crosses builds that
# differ here (see the Host design review §13.1). WP-07, spec §11.1: the
# value must be ONE canonical string — a multi-argument set() would form a
# CMake semicolon list and a one-value argument would silently truncate it.
set(WORKERLET_BUILD_COMPILE_FLAGS
    "build_type=${CMAKE_BUILD_TYPE} lto=${WORKERLET_ENABLE_LTO} asan=${WORKERLET_ENABLE_ASAN} ubsan=${WORKERLET_ENABLE_UBSAN} mimalloc=${WORKERLET_USE_MIMALLOC}")
math(EXPR WORKERLET_POINTER_WIDTH_BITS "${CMAKE_SIZEOF_VOID_P} * 8")
# Provenance target triple. A cross compiler reports its own triple; native
# builds compose one from the platform the CMake toolchain targets.
if(CMAKE_CXX_COMPILER_TARGET)
    set(WORKERLET_BUILD_TARGET_TRIPLE "${CMAKE_CXX_COMPILER_TARGET}")
else()
    set(WORKERLET_BUILD_TARGET_TRIPLE
        "${CMAKE_SYSTEM_PROCESSOR}-unknown-${CMAKE_SYSTEM_NAME}")
endif()
# Override point for the locked identity manifest (docs/txiki-upgrade-
# baseline.json). The build-identity matrix uses it to prove that a real
# bytecode-ABI difference changes the compatibility ID.
workerlet_generate_build_identity(
    OUT_HEADER "${WORKERLET_GENERATED_DIR}/build_identity.h"
    LOCKED_MANIFEST "${WORKERLET_LOCKED_IDENTITY_MANIFEST}"
    WORKERLET_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
    RUNTIME_VERSION "${PROJECT_VERSION}"
    ABI_VERSION "8"
    FETCHRPC_VERSION "4"
    COMPILE_FLAGS "${WORKERLET_BUILD_COMPILE_FLAGS}"
    ARCHITECTURE "${CMAKE_SYSTEM_PROCESSOR}"
    ENDIANNESS "${WORKERLET_BUILD_ENDIANNESS}"
    POINTER_WIDTH_BITS "${WORKERLET_POINTER_WIDTH_BITS}"
    BYTECODE_FORMAT "quickjs-ng-bytecode-v1"
    CAPABILITY_MANIFEST_SHA256 "${WORKERLET_CAPABILITY_MANIFEST_SHA256}"
    BUILD_TYPE "${CMAKE_BUILD_TYPE}"
    LTO "${WORKERLET_ENABLE_LTO}"
    ASAN "${WORKERLET_ENABLE_ASAN}"
    UBSAN "${WORKERLET_ENABLE_UBSAN}"
    TSAN "${WORKERLET_ENABLE_TSAN}"
    SANDBOX_PROFILE "${WORKERLET_SANDBOX_PROFILE}"
    MIMALLOC "${WORKERLET_USE_MIMALLOC}"
    HOST "${WORKERLET_BUILD_HOST}"
    WORKER "${WORKERLET_BUILD_WORKER}"
    DEBUGGER "${WORKERLET_ENABLE_DEBUGGER}"
    COMPILER_ID "${CMAKE_CXX_COMPILER_ID}"
    COMPILER_VERSION "${CMAKE_CXX_COMPILER_VERSION}"
    TARGET_TRIPLE "${WORKERLET_BUILD_TARGET_TRIPLE}")

# Keep all identity consumers current even when an older incremental object
# has no cached header dependencies. The compiler must never retain a stale
# bytecode compatibility ID while the Worker and library use the new header.
set_property(SOURCE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/build_info.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/client.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/worker_main.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/worker/worker_runtime.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/host/main.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/host/managed_runtime.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/workerlet-compile.cc"
    APPEND PROPERTY OBJECT_DEPENDS "${WORKERLET_GENERATED_DIR}/build_identity.h")

# WP-08, spec §12: install rules, CPack packaging, build-info.txt/SBOM
# packaging. Included LAST so workerlet owns the CPack configuration and the
# CPACK_PACKAGE_NAME tripwire (§12.1) runs after every third-party include.
include(cmake/workerlet-package.cmake)

# IPO static archives contain compiler IR. Publish the link-driver requirement
# to ordinary tests and installed consumers as well as production executables.
# Run after all nested targets exist; leave non-IPO archives and LTO-off builds
# unchanged.
if(WORKERLET_ENABLE_LTO AND WORKERLET_IPO_SUPPORTED)
    function(workerlet_propagate_lto_link_requirements directory)
        get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(target IN LISTS targets)
            get_target_property(type "${target}" TYPE)
            get_target_property(ipo "${target}" INTERPROCEDURAL_OPTIMIZATION)
            if(type STREQUAL "STATIC_LIBRARY" AND ipo)
                target_link_options("${target}" INTERFACE
                    "$<$<LINK_LANG_AND_ID:C,GNU,Clang,AppleClang>:-flto>"
                    "$<$<LINK_LANG_AND_ID:CXX,GNU,Clang,AppleClang>:-flto>")
            endif()
        endforeach()
        get_property(subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
        foreach(subdirectory IN LISTS subdirectories)
            workerlet_propagate_lto_link_requirements("${subdirectory}")
        endforeach()
    endfunction()
    workerlet_propagate_lto_link_requirements("${CMAKE_CURRENT_SOURCE_DIR}")
endif()
