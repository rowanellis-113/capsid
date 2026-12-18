cmake_minimum_required(VERSION 3.18)

project(capsid_runtime VERSION 0.6.1 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)

if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR
        "Capsid builds on Windows with MSVC only: the Ninja generator "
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
    # LNK2038 mismatches. Capsid's Windows package is fully static for the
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

option(CAPSID_BUILD_WORKER "Build the txiki.js worker process" ON)
option(CAPSID_BUILD_BYTECODE_COMPILER
    "Build the offline OpenSSL-attested capsid-bytecode-compile CLI" ON)
option(CAPSID_BUILD_HOST "Build the first-party Capsid Host" OFF)
option(CAPSID_BUILD_BENCH_TOOLS
    "Build Linux benchmark helper binaries (cold-start, and loadgen when Go is installed)" ON)
option(CAPSID_STATIC_PROVIDERS
    "Link OpenSSL and Boost statically (required for release packaging)" ON)
option(CAPSID_ENABLE_DEBUGGER "Enable single-worker loopback CDP debugger core" OFF)
option(CAPSID_STRICT_WARNINGS "Treat Capsid Runtime warnings as errors" ON)
option(CAPSID_USE_MIMALLOC "Use mimalloc for the txiki.js worker" OFF)
option(CAPSID_ENABLE_LTO "Enable interprocedural optimization for production targets" ON)
if(WIN32 AND CAPSID_ENABLE_LTO)
    # MSVC /GL binds operator new/delete at compile time, so replaceable
    # global overrides — which the ABI guard tests use to inject
    # allocation failures — no longer intercept allocations in IPO'd
    # translation units. Disable IPO on Windows to keep that contract
    # testable (GCC/Clang preserve the replaceable symbols under LTO).
    set(CAPSID_ENABLE_LTO OFF CACHE BOOL
        "Enable interprocedural optimization for production targets" FORCE)
    message(STATUS "Disabling CAPSID_ENABLE_LTO on Windows (MSVC /GL binds "
        "replaceable operator new/delete)")
endif()
option(CAPSID_ENABLE_ASAN "Build all runtime targets with AddressSanitizer" OFF)
option(CAPSID_ENABLE_UBSAN "Build all runtime targets with UndefinedBehaviorSanitizer" OFF)
option(CAPSID_ENABLE_TSAN "Build all runtime targets with ThreadSanitizer" OFF)
option(CAPSID_BUILD_FUZZERS "Build the libFuzzer protocol boundary targets" OFF)

set(CAPSID_SANDBOX_PROFILE "production" CACHE STRING
    "Linux sandbox policy: production or sanitizer (diagnostic builds only)")
set_property(CACHE CAPSID_SANDBOX_PROFILE PROPERTY STRINGS production sanitizer)
if(NOT CAPSID_SANDBOX_PROFILE STREQUAL "production" AND
   NOT CAPSID_SANDBOX_PROFILE STREQUAL "sanitizer")
    message(FATAL_ERROR "CAPSID_SANDBOX_PROFILE must be production or sanitizer")
endif()
if(CAPSID_SANDBOX_PROFILE STREQUAL "sanitizer")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The sanitizer sandbox profile is Linux-only")
    endif()
    if(NOT (CAPSID_ENABLE_ASAN OR CAPSID_ENABLE_UBSAN OR CAPSID_ENABLE_TSAN))
        message(FATAL_ERROR "The sanitizer sandbox profile requires sanitizer instrumentation")
    endif()
endif()
option(CAPSID_GENERATE_LINK_MAP
    "Generate a capsid-worker linker map for artifact audits" OFF)
option(CAPSID_ENABLE_FFI_CAPABILITY
    "Enable the process-escape FFI capability (not implemented)" OFF)
option(CAPSID_ENABLE_RAW_SOCKET_CAPABILITY
    "Enable the process-escape raw-socket capability (not implemented)" OFF)
set(CAPSID_WPT_ROOT "" CACHE PATH
    "Optional checkout of the WPT repository at the revision locked by tests/wpt/manifest.json")
set(CAPSID_SANDBOX_TEST_DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/sandbox-test-data"
    CACHE PATH "Filesystem test data and TLS CA fixtures; use a native Linux filesystem for Landlock tests")
set(CAPSID_ESBUILD_EXECUTABLE "" CACHE FILEPATH
    "Optional host esbuild executable (defaults to root node_modules)")

if(CAPSID_ENABLE_FFI_CAPABILITY OR
   CAPSID_ENABLE_RAW_SOCKET_CAPABILITY OR
   (DEFINED BUILD_WITH_FFI AND BUILD_WITH_FFI))
    message(FATAL_ERROR
        "FFI/raw-socket escape capabilities are intentionally unavailable: "
        "they can bypass ordinary JavaScript policy and require a separate "
        "audited ABI, OS-sandbox profile and negative-test suite")
endif()
set(CAPSID_WORKER_LINK_MAP
    "${CMAKE_CURRENT_BINARY_DIR}/capsid-worker.map" CACHE FILEPATH
    "capsid-worker linker map path when CAPSID_GENERATE_LINK_MAP is enabled")

if(CAPSID_ENABLE_ASAN OR CAPSID_ENABLE_UBSAN OR CAPSID_ENABLE_TSAN OR
   CAPSID_BUILD_FUZZERS)
    if(CAPSID_USE_MIMALLOC)
        message(FATAL_ERROR
            "Sanitizer and fuzz builds require the system allocator; "
            "configure with CAPSID_USE_MIMALLOC=OFF")
    endif()
    if(CAPSID_ENABLE_LTO)
        message(STATUS "Disabling CAPSID_ENABLE_LTO for sanitizer/fuzz instrumentation")
        set(CAPSID_ENABLE_LTO OFF CACHE BOOL
            "Enable interprocedural optimization for production targets" FORCE)
    endif()
endif()
if(CAPSID_ENABLE_TSAN AND (CAPSID_ENABLE_ASAN OR CAPSID_ENABLE_UBSAN))
    message(FATAL_ERROR
        "TSan cannot be combined with ASan or UBSan; use a dedicated build")
endif()
if(MSVC AND (CAPSID_ENABLE_UBSAN OR CAPSID_BUILD_FUZZERS))
    message(FATAL_ERROR "UBSan and libFuzzer builds are not supported with MSVC")
endif()
if(CAPSID_BUILD_FUZZERS AND NOT BUILD_TESTING)
    message(FATAL_ERROR "CAPSID_BUILD_FUZZERS requires BUILD_TESTING=ON")
endif()
if(CAPSID_BUILD_FUZZERS AND
   NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "CAPSID_BUILD_FUZZERS requires Clang or AppleClang")
endif()

include(cmake/CheckBuildPrerequisites.cmake)
capsid_check_build_prerequisites()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CAPSID_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(CAPSID_CAPABILITY_MANIFEST
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/data/capability-manifest.json")
set(CAPSID_LOCKED_IDENTITY_MANIFEST
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/data/txiki-upgrade-baseline.json"
    CACHE FILEPATH
    "Locked vendor/QuickJS manifest backing the bytecode-compatibility record")
set_property(
    DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CAPSID_CAPABILITY_MANIFEST}"
    "${CAPSID_LOCKED_IDENTITY_MANIFEST}"
)
file(SHA256
    "${CAPSID_CAPABILITY_MANIFEST}"
    CAPSID_CAPABILITY_MANIFEST_SHA256
)
file(MAKE_DIRECTORY "${CAPSID_GENERATED_DIR}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/capability_manifest_hash.h.in"
    "${CAPSID_GENERATED_DIR}/capability_manifest_hash.h"
    @ONLY
)

add_library(capsid_sanitizers INTERFACE)
add_library(capsid_warnings INTERFACE)
add_library(capsid_warnings_cxx_c99 INTERFACE)
add_library(capsid_warnings_no_maybe_uninit INTERFACE)
if(CAPSID_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(capsid_warnings INTERFACE /W4 /WX)
    else()
        target_compile_options(capsid_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)
        target_compile_options(capsid_warnings_cxx_c99 INTERFACE
            "$<$<COMPILE_LANGUAGE:CXX>:-Wno-c99-extensions>")
        # GCC 13/14 reports spurious -Wmaybe-uninitialized inside Boost.Beast and
        # std::optional/std::variant headers under sanitizer instrumentation,
        # and GCC 14 reports spurious -Wstringop-overflow inside libstdc++
        # std::vector::_M_range_insert at -O3 (GCC PR109531 / PR114758).
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
            target_compile_options(capsid_warnings_no_maybe_uninit INTERFACE
                -Wno-maybe-uninitialized)
            if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "14.0")
                target_compile_options(capsid_warnings INTERFACE
                    "$<$<COMPILE_LANGUAGE:CXX>:-Wno-error=stringop-overflow>")
            endif()
        endif()
    endif()
endif()
if(CAPSID_SANDBOX_PROFILE STREQUAL "sanitizer")
    target_compile_definitions(capsid_sanitizers INTERFACE CAPSID_SANITIZER_SANDBOX=1)
endif()

if(CAPSID_ENABLE_ASAN)
    if(MSVC)
        target_compile_options(capsid_sanitizers INTERFACE /fsanitize=address)
    else()
        target_compile_options(capsid_sanitizers INTERFACE
            -fsanitize=address
            -fno-omit-frame-pointer
            -fno-sanitize-recover=all
        )
        target_link_options(capsid_sanitizers INTERFACE -fsanitize=address)
    endif()
endif()
if(CAPSID_ENABLE_UBSAN)
    target_compile_options(capsid_sanitizers INTERFACE
        -fsanitize=undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(capsid_sanitizers INTERFACE -fsanitize=undefined)
endif()
if(CAPSID_ENABLE_TSAN)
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
        target_compile_options(capsid_sanitizers INTERFACE -Wno-error=tsan)
    endif()
    target_compile_options(capsid_sanitizers INTERFACE
        -fsanitize=thread
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(capsid_sanitizers INTERFACE -fsanitize=thread)
    # Clang on Alpine/musl ships no TSan runtime (libclang_rt.tsan_cxx.a).
    # Fail at configure time with the remedy instead of at link time with
    # an incomprehensible missing-library error.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" -print-runtime-dir
            OUTPUT_VARIABLE CAPSID_CLANG_RUNTIME_DIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE CAPSID_CLANG_RUNTIME_RESULT
        )
        # Distro layouts suffix the runtime with the target triple
        # (Ubuntu: libclang_rt.tsan_cxx-x86_64.a); the linker resolves the
        # suffixed form automatically, so accept either spelling.
        file(GLOB CAPSID_CLANG_TSAN_RUNTIMES
             "${CAPSID_CLANG_RUNTIME_DIR}/libclang_rt.tsan_cxx*.a")
        if(NOT CAPSID_CLANG_RUNTIME_RESULT EQUAL 0 OR
           NOT CAPSID_CLANG_TSAN_RUNTIMES)
            message(FATAL_ERROR
                "Clang TSan runtime is not installed (Alpine/musl ships no "
                "libclang_rt.tsan_cxx.a). Configure with GCC instead: "
                "-DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc")
        endif()
    endif()
endif()

# Shared zero-dependency protocol/policy/validation object library compiled once
# and folded into both capsid_runtime (preserving a single self-contained
# libcapsid_runtime archive for C/C++/FFI embedders and install(EXPORT)) and
# capsid_worker_core.
if(APPLE)
    # Consumers include capsid_common via TARGET_OBJECTS, without link propagation.
    find_library(CAPSID_COREFOUNDATION CoreFoundation REQUIRED)
    link_libraries("${CAPSID_COREFOUNDATION}")
endif()

add_library(capsid_common OBJECT
    src/common/capability_policy.cc
    src/common/channel_io.cc
    src/common/channel_registry.cc
    src/common/egress_policy.cc
    src/common/ipc_validation.cc
    src/common/protocol.cc
    src/common/response_headers.cc
    src/common/sandbox_win32_token.cc
)
set_target_properties(capsid_common PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(capsid_common PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CAPSID_GENERATED_DIR}"
)
target_link_libraries(capsid_common PUBLIC capsid_sanitizers)
target_link_libraries(capsid_common PRIVATE capsid_warnings)
if(CAPSID_ENABLE_ASAN)
    target_compile_definitions(capsid_common PRIVATE CAPSID_ASAN_BUILD=1)
endif()
if(CAPSID_ENABLE_TSAN)
    target_compile_definitions(capsid_common PRIVATE CAPSID_TSAN_BUILD=1)
endif()

add_library(capsid_runtime STATIC
    $<TARGET_OBJECTS:capsid_common>
    src/runtime/audit.cc
    src/runtime/build_info.cc
    src/runtime/client.cc
    src/runtime/cpu_topology.cc
    src/runtime/memory_metrics.cc
    src/runtime/sandboxed_compile.cc
)
add_library(capsid::runtime ALIAS capsid_runtime)
set_target_properties(capsid_runtime PROPERTIES OUTPUT_NAME capsid_runtime)
target_link_libraries(capsid_runtime PUBLIC capsid_sanitizers)
if(WIN32)
    # egress_policy uses inet_pton/ntohs; sandbox_win32_token uses advapi32
    # security APIs; every consumer of the runtime must carry both.
    target_link_libraries(capsid_runtime PUBLIC ws2_32 advapi32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(capsid_runtime PUBLIC Threads::Threads)
endif()
if(CAPSID_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT CAPSID_IPO_SUPPORTED OUTPUT CAPSID_IPO_ERROR)
    if(CAPSID_IPO_SUPPORTED)
        set_property(TARGET capsid_runtime PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        message(WARNING
            "CAPSID_ENABLE_LTO requested but unsupported: ${CAPSID_IPO_ERROR}")
    endif()
endif()
target_include_directories(capsid_runtime
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CAPSID_GENERATED_DIR}"
)
target_compile_definitions(capsid_runtime PRIVATE CAPSID_WORKER_DEFAULT_PATH="capsid-worker")
if(CAPSID_ENABLE_ASAN)
    # ASan reserves a very large shadow address range. A production RLIMIT_AS
    # default prevents the instrumented worker from mapping that range, so
    # sanitizer builds retain the QuickJS heap limit but leave RLIMIT_AS off.
    target_compile_definitions(capsid_runtime PRIVATE CAPSID_ASAN_BUILD=1)
endif()
if(CAPSID_ENABLE_TSAN)
    # TSan reserves shadow memory across a large virtual range as well; the
    # same RLIMIT_AS carve-out applies (see CAPSID_ASAN_BUILD).
    target_compile_definitions(capsid_runtime PRIVATE CAPSID_TSAN_BUILD=1)
endif()

target_link_libraries(capsid_runtime PRIVATE $<BUILD_INTERFACE:capsid_warnings>)


# --- Sub-sections ---
# OpenSSL is the digest/signature provider for the shipped binaries
# (capsid-bytecode-compile, capsid-host). Release packaging links it statically
# so shipped archives carry no undeclared dynamic dependencies. Local developers
# on distros without static archives may configure -DCAPSID_STATIC_PROVIDERS=OFF.
if(CAPSID_STATIC_PROVIDERS)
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
# One canonical record shared by capsid_runtime, capsid-worker and
# capsid-bytecode-compile. Locked inputs come from
# docs/data/txiki-upgrade-baseline.json; with CAPSID_BUILD_WORKER=ON the locked
# values are validated against the prepared overlay and any mismatch fails
# the configure step.
include(cmake/ComputeBuildIdentity.cmake)
include(TestBigEndian)
test_big_endian(CAPSID_WORDS_BIG_ENDIAN)
if(CAPSID_WORDS_BIG_ENDIAN)
    set(CAPSID_BUILD_ENDIANNESS "big")
else()
    set(CAPSID_BUILD_ENDIANNESS "little")
endif()
# Compile flags that affect QuickJS bytecode compatibility. Kept canonical
# and stable for a given configuration; bytecode never crosses builds that
# differ here (see the Host design review §13.1). WP-07, spec §11.1: the
# value must be ONE canonical string — a multi-argument set() would form a
# CMake semicolon list and a one-value argument would silently truncate it.
set(CAPSID_BUILD_COMPILE_FLAGS
    "build_type=${CMAKE_BUILD_TYPE} lto=${CAPSID_ENABLE_LTO} asan=${CAPSID_ENABLE_ASAN} ubsan=${CAPSID_ENABLE_UBSAN} mimalloc=${CAPSID_USE_MIMALLOC}")
math(EXPR CAPSID_POINTER_WIDTH_BITS "${CMAKE_SIZEOF_VOID_P} * 8")
# Provenance target triple. A cross compiler reports its own triple; native
# builds compose one from the platform the CMake toolchain targets.
if(CMAKE_CXX_COMPILER_TARGET)
    set(CAPSID_BUILD_TARGET_TRIPLE "${CMAKE_CXX_COMPILER_TARGET}")
else()
    set(CAPSID_BUILD_TARGET_TRIPLE
        "${CMAKE_SYSTEM_PROCESSOR}-unknown-${CMAKE_SYSTEM_NAME}")
endif()
# Override point for the locked identity manifest (docs/txiki-upgrade-
# baseline.json). The build-identity matrix uses it to prove that a real
# bytecode-ABI difference changes the compatibility ID.
capsid_generate_build_identity(
    OUT_HEADER "${CAPSID_GENERATED_DIR}/build_identity.h"
    LOCKED_MANIFEST "${CAPSID_LOCKED_IDENTITY_MANIFEST}"
    CAPSID_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
    RUNTIME_VERSION "${PROJECT_VERSION}"
    ABI_VERSION "8"
    FETCHRPC_VERSION "4"
    COMPILE_FLAGS "${CAPSID_BUILD_COMPILE_FLAGS}"
    ARCHITECTURE "${CMAKE_SYSTEM_PROCESSOR}"
    ENDIANNESS "${CAPSID_BUILD_ENDIANNESS}"
    POINTER_WIDTH_BITS "${CAPSID_POINTER_WIDTH_BITS}"
    BYTECODE_FORMAT "quickjs-ng-bytecode-v1"
    CAPABILITY_MANIFEST_SHA256 "${CAPSID_CAPABILITY_MANIFEST_SHA256}"
    BUILD_TYPE "${CMAKE_BUILD_TYPE}"
    LTO "${CAPSID_ENABLE_LTO}"
    ASAN "${CAPSID_ENABLE_ASAN}"
    UBSAN "${CAPSID_ENABLE_UBSAN}"
    TSAN "${CAPSID_ENABLE_TSAN}"
    SANDBOX_PROFILE "${CAPSID_SANDBOX_PROFILE}"
    MIMALLOC "${CAPSID_USE_MIMALLOC}"
    HOST "${CAPSID_BUILD_HOST}"
    WORKER "${CAPSID_BUILD_WORKER}"
    DEBUGGER "${CAPSID_ENABLE_DEBUGGER}"
    COMPILER_ID "${CMAKE_CXX_COMPILER_ID}"
    COMPILER_VERSION "${CMAKE_CXX_COMPILER_VERSION}"
    TARGET_TRIPLE "${CAPSID_BUILD_TARGET_TRIPLE}")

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
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/capsid-bytecode-compile.cc"
    APPEND PROPERTY OBJECT_DEPENDS "${CAPSID_GENERATED_DIR}/build_identity.h")

# WP-08, spec §12: install rules, CPack packaging, build-info.txt/SBOM
# packaging. Included LAST so capsid owns the CPack configuration and the
# CPACK_PACKAGE_NAME tripwire (§12.1) runs after every third-party include.
include(cmake/CapsidPackage.cmake)

# IPO static archives contain compiler IR. Publish the link-driver requirement
# to ordinary tests and installed consumers as well as production executables.
# Run after all nested targets exist; leave non-IPO archives and LTO-off builds
# unchanged.
if(CAPSID_ENABLE_LTO AND CAPSID_IPO_SUPPORTED)
    function(capsid_propagate_lto_link_requirements directory)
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
            capsid_propagate_lto_link_requirements("${subdirectory}")
        endforeach()
    endfunction()
    capsid_propagate_lto_link_requirements("${CMAKE_CURRENT_SOURCE_DIR}")
endif()
