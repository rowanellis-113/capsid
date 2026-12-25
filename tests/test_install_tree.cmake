# Install tree test (WP-00 / PR-01 RED gate for P0-6).
#
# The frozen runtime distribution manifest from the execution spec §12.2.
# The test installs the configured build into a FRESH EMPTY prefix and
# asserts every manifest entry exists. The pre-fix tree has no workerlet
# install() rules at all, so `cmake --install` reports success while the
# prefix stays empty.
#
# Usage (script mode):
#   cmake -DWORKERLET_BUILD_DIR=... -DWORKERLET_PREFIX=<fresh dir>
#        -DWORKERLET_HOST_TARGET=ON|OFF -DWORKERLET_BUILD_BYTECODE_COMPILER=ON|OFF
#        -P tests/test_install_tree.cmake

if(NOT DEFINED WORKERLET_HOST_TARGET OR NOT DEFINED WORKERLET_BUILD_BYTECODE_COMPILER)
    message(FATAL_ERROR "WORKERLET_HOST_TARGET and WORKERLET_BUILD_BYTECODE_COMPILER are required")
endif()

if(NOT WORKERLET_BUILD_DIR OR NOT WORKERLET_PREFIX)
    message(FATAL_ERROR
        "WORKERLET_BUILD_DIR and WORKERLET_PREFIX are required")
endif()

file(REMOVE_RECURSE "${WORKERLET_PREFIX}")
file(MAKE_DIRECTORY "${WORKERLET_PREFIX}")

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        --install "${WORKERLET_BUILD_DIR}"
        --prefix "${WORKERLET_PREFIX}"
    RESULT_VARIABLE install_result
    OUTPUT_VARIABLE install_output
    ERROR_VARIABLE install_error)
if(NOT install_result EQUAL 0)
    message(FATAL_ERROR
        "cmake --install failed:\n${install_output}\n${install_error}")
endif()

# Executable names carry the platform suffix on Windows (.exe); the
# manifest is platform-aware so a Windows install tree is verified
# against the names Windows actually produces.
if(WIN32)
    set(WORKERLET_BIN_SUFFIX ".exe")
else()
    set(WORKERLET_BIN_SUFFIX "")
endif()
set(WORKERLET_MANIFEST
    "bin/workerlet-core${WORKERLET_BIN_SUFFIX}"
    "include/workerlet/runtime.h"
    "include/workerlet/runtime.hpp"
    "lib/cmake/workerlet/workerlet-targets.cmake"
    "share/doc/workerlet/README.md"
    "share/doc/workerlet/docs/README.md"
    "share/doc/workerlet/docs/guides/run-application.md"
    "share/doc/workerlet/docs/reference/embedding-api.md"
    "share/doc/workerlet/docs/design/runtime/runtime-architecture.md"
    "share/licenses/workerlet/LICENSE"
    "share/workerlet/build-info.txt"
    "share/workerlet/native-providers.json"
    "share/workerlet/SBOM.spdx.json")
set(WORKERLET_COMPILER_PATH "bin/workerlet-compile${WORKERLET_BIN_SUFFIX}")
if(WORKERLET_BUILD_BYTECODE_COMPILER)
    list(APPEND WORKERLET_MANIFEST "${WORKERLET_COMPILER_PATH}")
elseif(EXISTS "${WORKERLET_PREFIX}/${WORKERLET_COMPILER_PATH}")
    message(FATAL_ERROR "Unexpected bytecode compiler in ${WORKERLET_PREFIX}")
endif()
if(WORKERLET_HOST_TARGET)
    list(APPEND WORKERLET_MANIFEST "bin/workerlet${WORKERLET_BIN_SUFFIX}")
endif()

set(missing)
foreach(entry IN LISTS WORKERLET_MANIFEST)
    if(NOT EXISTS "${WORKERLET_PREFIX}/${entry}")
        list(APPEND missing "${entry}")
    endif()
endforeach()

# Libraries may be static or shared; accept any runtime-library name the
# platform produces (libworkerlet_runtime.* on POSIX, workerlet_runtime.* on
# MSVC).
file(GLOB WORKERLET_RUNTIME_LIBS
    "${WORKERLET_PREFIX}/lib/*workerlet_runtime.*")
if(NOT WORKERLET_RUNTIME_LIBS)
    list(APPEND missing "lib/*workerlet_runtime.*")
endif()

if(missing)
    set(installed)
    file(GLOB_RECURSE WORKERLET_INSTALLED_FILES
        "${WORKERLET_PREFIX}/*")
    foreach(path IN LISTS WORKERLET_INSTALLED_FILES)
        file(RELATIVE_PATH relative
            "${WORKERLET_PREFIX}" "${path}")
        list(APPEND installed "${relative}")
    endforeach()
    message(FATAL_ERROR
        "install tree is missing expected files: ${missing}\n"
        "installed tree contains: ${installed}")
endif()

message(STATUS "PASS: install tree contains the full runtime manifest")
