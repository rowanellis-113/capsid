cmake_minimum_required(VERSION 3.18)

# Package contents test (WP-00 / PR-01 RED gate for P0-6).
#
# The `package` target must produce the workerlet distribution archive
# (`workerlet-<version>-<system>-<arch>.tar.gz`) and must NOT be taken over
# by a third-party CPack configuration. The extracted archive must contain
# the frozen runtime manifest from the execution spec §12.2.
#
# Pre-fix behavior: libwebsockets owns `include(CPack)`, so `--target
# package` silently produces a libwebsockets-*.tar.gz with workerlet's name
# nowhere in it.
#
# Usage (script mode):
#   cmake -DWORKERLET_BUILD_DIR=... -DWORKERLET_WORK_DIR=<dir inside build>
#        -DWORKERLET_HOST_TARGET=ON|OFF -DWORKERLET_BUILD_BYTECODE_COMPILER=ON|OFF
#        -P tests/test_package_contents.cmake

if(NOT DEFINED WORKERLET_HOST_TARGET OR NOT DEFINED WORKERLET_BUILD_BYTECODE_COMPILER)
    message(FATAL_ERROR "WORKERLET_HOST_TARGET and WORKERLET_BUILD_BYTECODE_COMPILER are required")
endif()

if(NOT WORKERLET_BUILD_DIR OR NOT WORKERLET_WORK_DIR)
    message(FATAL_ERROR
        "WORKERLET_BUILD_DIR and WORKERLET_WORK_DIR are required")
endif()

get_filename_component(WORKERLET_BUILD_DIR "${WORKERLET_BUILD_DIR}" REALPATH)
get_filename_component(WORKERLET_WORK_DIR "${WORKERLET_WORK_DIR}" REALPATH)
file(RELATIVE_PATH WORKERLET_WORK_RELATIVE "${WORKERLET_BUILD_DIR}" "${WORKERLET_WORK_DIR}")
if(IS_ABSOLUTE "${WORKERLET_WORK_RELATIVE}" OR WORKERLET_WORK_RELATIVE STREQUAL ""
        OR WORKERLET_WORK_RELATIVE STREQUAL "." OR WORKERLET_WORK_RELATIVE MATCHES "^\.\.(/|$)")
    message(FATAL_ERROR "WORKERLET_WORK_DIR must be a strict descendant of WORKERLET_BUILD_DIR")
endif()
if(NOT EXISTS "${WORKERLET_BUILD_DIR}/CMakeCache.txt")
    message(FATAL_ERROR "package contents requires a configured build directory")
endif()

# Copy-if-different packaging legitimately preserves an identical archive's
# mtime. Move earlier outputs into a fresh, retained run directory before
# invoking the actual package target. A no-op target then cannot pass by
# leaving an older workerlet archive behind. Never remove the build/work tree.
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef WORKERLET_RUN_ID)
set(WORKERLET_RUN_DIR "${WORKERLET_WORK_DIR}/run-${WORKERLET_RUN_ID}")
set(WORKERLET_PREVIOUS_ARCHIVES "${WORKERLET_RUN_DIR}/previous-archives")
file(MAKE_DIRECTORY "${WORKERLET_PREVIOUS_ARCHIVES}")
# Resolve again after creation, so an existing parent junction cannot redirect
# a new run outside the build before we move any earlier archive.
get_filename_component(WORKERLET_PREVIOUS_ARCHIVES "${WORKERLET_PREVIOUS_ARCHIVES}" REALPATH)
file(RELATIVE_PATH WORKERLET_PREVIOUS_RELATIVE "${WORKERLET_BUILD_DIR}" "${WORKERLET_PREVIOUS_ARCHIVES}")
if(IS_ABSOLUTE "${WORKERLET_PREVIOUS_RELATIVE}" OR WORKERLET_PREVIOUS_RELATIVE MATCHES "^\.\.(/|$)"
        OR WORKERLET_PREVIOUS_RELATIVE STREQUAL "" OR WORKERLET_PREVIOUS_RELATIVE STREQUAL ".")
    message(FATAL_ERROR "WORKERLET_WORK_DIR must be a strict descendant of WORKERLET_BUILD_DIR")
endif()
file(GLOB WORKERLET_ALL_ARCHIVES_BEFORE
    "${WORKERLET_BUILD_DIR}/*.tar.gz"
    "${WORKERLET_BUILD_DIR}/*.zip")
foreach(archive IN LISTS WORKERLET_ALL_ARCHIVES_BEFORE)
    if(IS_DIRECTORY "${archive}" OR IS_SYMLINK "${archive}")
        message(FATAL_ERROR "package archive candidate is not a regular file: ${archive}")
    endif()
endforeach()
foreach(archive IN LISTS WORKERLET_ALL_ARCHIVES_BEFORE)
    get_filename_component(archive_name "${archive}" NAME)
    file(SHA256 "${archive}" archive_hash)
    file(APPEND "${WORKERLET_RUN_DIR}/previous-archives.txt" "${archive_name}\t${archive_hash}\n")
    file(RENAME "${archive}" "${WORKERLET_PREVIOUS_ARCHIVES}/${archive_name}")
endforeach()
message(STATUS "package contents: previous outputs retained in ${WORKERLET_PREVIOUS_ARCHIVES}")

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        --build "${WORKERLET_BUILD_DIR}"
        --target package
    RESULT_VARIABLE package_result
    OUTPUT_VARIABLE package_output
    ERROR_VARIABLE package_error)
file(WRITE "${WORKERLET_RUN_DIR}/package.log" "${package_output}${package_error}")
if(NOT package_result STREQUAL "0")
    message(FATAL_ERROR
        "package target failed:\n${package_output}\n${package_error}")
endif()

set(WORKERLET_PACKAGE_ARCHIVES)
file(GLOB WORKERLET_ALL_ARCHIVES
    "${WORKERLET_BUILD_DIR}/*.tar.gz"
    "${WORKERLET_BUILD_DIR}/*.zip")
foreach(archive IN LISTS WORKERLET_ALL_ARCHIVES)
    if(IS_DIRECTORY "${archive}" OR IS_SYMLINK "${archive}")
        message(FATAL_ERROR "package archive candidate is not a regular file: ${archive}")
    endif()
    get_filename_component(archive_name "${archive}" NAME)
    if(NOT archive_name MATCHES "^workerlet-")
        message(FATAL_ERROR "package target produced a third-party archive: ${archive_name}")
    endif()
    list(APPEND WORKERLET_PACKAGE_ARCHIVES "${archive}")
endforeach()
if(NOT WORKERLET_PACKAGE_ARCHIVES)
    message(FATAL_ERROR
        "package target produced no new workerlet archive. All archives: "
        "${WORKERLET_ALL_ARCHIVES}\n${package_output}")
endif()

list(LENGTH WORKERLET_PACKAGE_ARCHIVES archive_count)
if(NOT archive_count EQUAL 1)
    message(FATAL_ERROR
        "expected exactly one new workerlet archive, found ${archive_count}: "
        "${WORKERLET_PACKAGE_ARCHIVES}")
endif()
list(GET WORKERLET_PACKAGE_ARCHIVES 0 WORKERLET_PACKAGE_ARCHIVE)

# A workerlet-looking name from another build is not this build's distribution.
# Read the generated identity after packaging, which may reconfigure the build.
file(STRINGS "${WORKERLET_BUILD_DIR}/CPackConfig.cmake" WORKERLET_PACKAGE_CONFIG
    REGEX "^set\\(CPACK_PACKAGE_FILE_NAME ")
if(NOT WORKERLET_PACKAGE_CONFIG MATCHES "^set\\(CPACK_PACKAGE_FILE_NAME \"([^\"]+)\"\\)$")
    message(FATAL_ERROR "cannot identify this build's package archive")
endif()
set(WORKERLET_EXPECTED_BASENAME "${CMAKE_MATCH_1}")
if(NOT WORKERLET_EXPECTED_BASENAME MATCHES "^workerlet-[^/\\;]+$")
    message(FATAL_ERROR "invalid workerlet package basename: ${WORKERLET_EXPECTED_BASENAME}")
endif()
get_filename_component(WORKERLET_PACKAGE_NAME "${WORKERLET_PACKAGE_ARCHIVE}" NAME)
if(NOT WORKERLET_PACKAGE_NAME STREQUAL "${WORKERLET_EXPECTED_BASENAME}.zip"
        AND NOT WORKERLET_PACKAGE_NAME STREQUAL "${WORKERLET_EXPECTED_BASENAME}.tar.gz")
    message(FATAL_ERROR "unexpected workerlet archive ${WORKERLET_PACKAGE_NAME}; expected ${WORKERLET_EXPECTED_BASENAME}")
endif()

file(ARCHIVE_EXTRACT
    INPUT "${WORKERLET_PACKAGE_ARCHIVE}"
    DESTINATION "${WORKERLET_RUN_DIR}/extracted")
set(WORKERLET_EXTRACT_ROOT "${WORKERLET_RUN_DIR}/extracted")

# Locate the archive root: either the files sit at the root or under a
# single top-level directory named after the package.
file(GLOB WORKERLET_EXTRACTED_ENTRIES
    "${WORKERLET_EXTRACT_ROOT}/*")
list(LENGTH WORKERLET_EXTRACTED_ENTRIES entry_count)
set(WORKERLET_MANIFEST_ROOT "${WORKERLET_EXTRACT_ROOT}")
if(entry_count EQUAL 1)
    list(GET WORKERLET_EXTRACTED_ENTRIES 0 single_entry)
    if(IS_DIRECTORY "${single_entry}")
        set(WORKERLET_MANIFEST_ROOT "${single_entry}")
    endif()
endif()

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
    "share/licenses/workerlet/LICENSE"
    "share/licenses/workerlet/web-streams-polyfill/LICENSE"
    "share/workerlet/build-info.txt"
    "share/workerlet/native-providers.json"
    "share/workerlet/SBOM.spdx.json")
set(WORKERLET_COMPILER_PATH "bin/workerlet-compile${WORKERLET_BIN_SUFFIX}")
if(WORKERLET_BUILD_BYTECODE_COMPILER)
    list(APPEND WORKERLET_MANIFEST "${WORKERLET_COMPILER_PATH}")
elseif(EXISTS "${WORKERLET_MANIFEST_ROOT}/${WORKERLET_COMPILER_PATH}")
    message(FATAL_ERROR "Unexpected bytecode compiler in ${WORKERLET_MANIFEST_ROOT}")
endif()
if(WORKERLET_HOST_TARGET)
    list(APPEND WORKERLET_MANIFEST "bin/workerlet${WORKERLET_BIN_SUFFIX}")
endif()
list(APPEND WORKERLET_MANIFEST
    "lib/cmake/workerlet/workerlet-config.cmake"
    "lib/cmake/workerlet/workerlet-config-version.cmake")

set(missing)
foreach(entry IN LISTS WORKERLET_MANIFEST)
    if(NOT EXISTS "${WORKERLET_MANIFEST_ROOT}/${entry}")
        list(APPEND missing "${entry}")
    endif()
endforeach()

if(WIN32)
    if(NOT EXISTS "${WORKERLET_MANIFEST_ROOT}/lib/workerlet_runtime.lib")
        list(APPEND missing "lib/workerlet_runtime.lib")
    endif()
else()
    file(GLOB WORKERLET_PACKAGE_LIBS
        "${WORKERLET_MANIFEST_ROOT}/lib/libworkerlet_runtime.*")
    if(NOT WORKERLET_PACKAGE_LIBS)
        list(APPEND missing "lib/libworkerlet_runtime.*")
    endif()
endif()

file(GLOB_RECURSE WORKERLET_PACKAGE_DOC
    "${WORKERLET_MANIFEST_ROOT}/share/doc/workerlet/*")
if(NOT WORKERLET_PACKAGE_DOC)
    list(APPEND missing "share/doc/workerlet/")
endif()

if(missing)
    set(contents)
    file(GLOB_RECURSE WORKERLET_PACKAGED_FILES
        "${WORKERLET_MANIFEST_ROOT}/*")
    foreach(path IN LISTS WORKERLET_PACKAGED_FILES)
        file(RELATIVE_PATH relative
            "${WORKERLET_MANIFEST_ROOT}" "${path}")
        list(APPEND contents "${relative}")
    endforeach()
    message(FATAL_ERROR
        "workerlet archive ${WORKERLET_PACKAGE_ARCHIVE} is missing "
        "${missing};\npackage contents: ${contents}")
endif()

get_filename_component(WORKERLET_PACKAGE_NAME
    "${WORKERLET_PACKAGE_ARCHIVE}" NAME)
message(STATUS "PASS: package ${WORKERLET_PACKAGE_NAME} contains the full "
        "runtime manifest")
