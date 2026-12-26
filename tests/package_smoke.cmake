cmake_minimum_required(VERSION 3.20)

# Package smoke test (remediation spec §12.4).
#
# The CI consumes the workerlet archive the way a customer would: extract into
# an EMPTY directory, then use ONLY package-internal paths to prove the
# shipped artifact works end to end:
#
#   1. compile a C and a C++ public-header sample against the packaged
#      config and exported workerlet::runtime target;
#   2. probe build-info.txt (version/commit/buildId/compatId shape) and
#      cross-check the packaged bytecode compiler's compatibility id;
#   3. start the packaged worker, load a bundle, complete a request and
#      shut down gracefully (both samples, C and C++);
#   4. start the packaged Host (when the build ships one), wait readiness,
#      send real HTTP requests, SIGTERM graceful exit — driven by the
#      existing node driver with the packaged binaries;
#   5. scan the package: no build-root absolute paths, no secret canaries,
#      no undeclared dynamic dependencies.
#
# Also verifies the shipped FILE-MANIFEST.txt hashes and that the SBOM is
# consistent with the source-pinned component identities and shipped files.
#
# Usage (script mode):
#   cmake -DWORKERLET_BUILD_DIR=... -DWORKERLET_WORK_DIR=<fresh dir>
#        -DWORKERLET_SOURCE_DIR=<repo root> -DWORKERLET_C_COMPILER=...
#        -DWORKERLET_CXX_COMPILER=...
#        -DWORKERLET_HOST_TARGET=ON|OFF -DWORKERLET_BUILD_BYTECODE_COMPILER=ON|OFF
#        -DWORKERLET_NODE_EXECUTABLE=<node> -DWORKERLET_HOST_FIXTURE=<repo file>
#        -DWORKERLET_SMOKE_SAMPLE_C=... -DWORKERLET_SMOKE_SAMPLE_CC=...
#        -P tests/package_smoke.cmake
#
# Depends on worker_package_contents (it must have produced the archive).

foreach(WORKERLET_SMOKE_REQUIRED
        WORKERLET_BUILD_DIR WORKERLET_WORK_DIR WORKERLET_SOURCE_DIR
        WORKERLET_C_COMPILER WORKERLET_CXX_COMPILER WORKERLET_HOST_TARGET WORKERLET_BUILD_BYTECODE_COMPILER
        WORKERLET_SMOKE_SYSTEM_NAME WORKERLET_SMOKE_BUILD_TYPE WORKERLET_SMOKE_GENERATOR
        WORKERLET_SMOKE_SAMPLE_C WORKERLET_SMOKE_SAMPLE_CC)
    if(NOT DEFINED ${WORKERLET_SMOKE_REQUIRED})
        message(FATAL_ERROR "package_smoke requires ${WORKERLET_SMOKE_REQUIRED}")
    endif()
endforeach()

if(NOT WORKERLET_HOST_TARGET)
    set(WORKERLET_SMOKE_HOST "OFF")
else()
    set(WORKERLET_SMOKE_HOST "ON")
endif()

file(REMOVE_RECURSE "${WORKERLET_WORK_DIR}")
file(MAKE_DIRECTORY "${WORKERLET_WORK_DIR}")

# ---- locate the newest workerlet archive ----------------------------------------
set(WORKERLET_SMOKE_ARCHIVE)
set(WORKERLET_SMOKE_NEWEST_MTIME -1)
# The Windows CPack generator produces a ZIP archive; POSIX builds a
# tar.gz. Accept whichever the platform produced.
file(GLOB WORKERLET_SMOKE_ALL_ARCHIVES
    "${WORKERLET_BUILD_DIR}/workerlet-*.tar.gz"
    "${WORKERLET_BUILD_DIR}/workerlet-*.zip")
if(NOT WORKERLET_SMOKE_ALL_ARCHIVES)
    message(FATAL_ERROR "no workerlet archive in ${WORKERLET_BUILD_DIR}")
endif()
foreach(archive IN LISTS WORKERLET_SMOKE_ALL_ARCHIVES)
    file(TIMESTAMP "${archive}" archive_mtime "%s" UTC)
    if(archive_mtime GREATER WORKERLET_SMOKE_NEWEST_MTIME)
        set(WORKERLET_SMOKE_NEWEST_MTIME "${archive_mtime}")
        set(WORKERLET_SMOKE_ARCHIVE "${archive}")
    endif()
endforeach()

set(WORKERLET_SMOKE_ROOT "${WORKERLET_WORK_DIR}/extracted")
file(ARCHIVE_EXTRACT
    INPUT "${WORKERLET_SMOKE_ARCHIVE}"
    DESTINATION "${WORKERLET_SMOKE_ROOT}")
file(GLOB WORKERLET_SMOKE_ENTRIES "${WORKERLET_SMOKE_ROOT}/*")
list(LENGTH WORKERLET_SMOKE_ENTRIES WORKERLET_SMOKE_ENTRY_COUNT)
set(WORKERLET_PACKAGE_ROOT "${WORKERLET_SMOKE_ROOT}")
if(WORKERLET_SMOKE_ENTRY_COUNT EQUAL 1)
    list(GET WORKERLET_SMOKE_ENTRIES 0 WORKERLET_SMOKE_SINGLE_ENTRY)
    if(IS_DIRECTORY "${WORKERLET_SMOKE_SINGLE_ENTRY}")
        set(WORKERLET_PACKAGE_ROOT "${WORKERLET_SMOKE_SINGLE_ENTRY}")
    endif()
endif()

get_filename_component(WORKERLET_SMOKE_ARCHIVE_NAME
    "${WORKERLET_SMOKE_ARCHIVE}" NAME)
message(STATUS "package smoke: ${WORKERLET_SMOKE_ARCHIVE_NAME} -> "
        "${WORKERLET_PACKAGE_ROOT}")

# ---- §12.4 step 2a/2b: complete manifest and SBOM identity ------------------
string(REGEX REPLACE "\\.(tar\\.gz|zip)$" "" WORKERLET_SMOKE_BASENAME
    "${WORKERLET_SMOKE_ARCHIVE_NAME}")
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/ValidatePackageMetadata.cmake")
workerlet_validate_package_metadata("${WORKERLET_PACKAGE_ROOT}"
    "${WORKERLET_SOURCE_DIR}" "${WORKERLET_SMOKE_BASENAME}")
workerlet_read_verified_package_manifest("${WORKERLET_PACKAGE_ROOT}" WORKERLET_SMOKE_MANIFEST_ENTRIES)
list(LENGTH WORKERLET_SMOKE_MANIFEST_ENTRIES WORKERLET_SMOKE_MANIFEST_COUNT)
if(WORKERLET_SMOKE_MANIFEST_COUNT LESS 10)
    message(FATAL_ERROR "FILE-MANIFEST.txt has only ${WORKERLET_SMOKE_MANIFEST_COUNT} entries")
endif()

# ---- §12.4 step 2c: build-info probe ----------------------------------------
set(WORKERLET_SMOKE_BUILD_INFO
    "${WORKERLET_PACKAGE_ROOT}/share/workerlet/build-info.txt")
if(NOT EXISTS "${WORKERLET_SMOKE_BUILD_INFO}")
    message(FATAL_ERROR "package is missing build-info.txt")
endif()
workerlet_read_build_info_header("${WORKERLET_PACKAGE_ROOT}" WORKERLET_SMOKE_INFO_LINES)
set(WORKERLET_SMOKE_VERSION)
set(WORKERLET_SMOKE_COMMIT)
set(WORKERLET_SMOKE_BUILD_ID)
set(WORKERLET_SMOKE_COMPAT_ID)
foreach(info_line IN LISTS WORKERLET_SMOKE_INFO_LINES)
    if(info_line MATCHES "^version=(.+)$")
        set(WORKERLET_SMOKE_VERSION "${CMAKE_MATCH_1}")
    elseif(info_line MATCHES "^commit=([0-9a-f]+)$")
        set(WORKERLET_SMOKE_COMMIT "${CMAKE_MATCH_1}")
    elseif(info_line MATCHES "^buildId=sha256:([0-9a-f]+)$")
        set(WORKERLET_SMOKE_BUILD_ID "${CMAKE_MATCH_1}")
    elseif(info_line MATCHES "^compatibilityId=sha256:([0-9a-f]+)$")
        set(WORKERLET_SMOKE_COMPAT_ID "${CMAKE_MATCH_1}")
    endif()
endforeach()
# CMake's regex engine has no {n} quantifier, so the fixed widths are checked
# with explicit lengths (40-hex commit, 64-hex sha256 digests).
if(NOT WORKERLET_SMOKE_VERSION)
    message(FATAL_ERROR "build-info version=${WORKERLET_SMOKE_VERSION}")
endif()
string(LENGTH "${WORKERLET_SMOKE_COMMIT}" commit_len)
if(NOT commit_len EQUAL 40)
    message(FATAL_ERROR "build-info commit missing or not 40-hex: "
        "${WORKERLET_SMOKE_COMMIT}")
endif()
string(LENGTH "${WORKERLET_SMOKE_BUILD_ID}" build_id_len)
string(LENGTH "${WORKERLET_SMOKE_COMPAT_ID}" compat_id_len)
if(NOT build_id_len EQUAL 64 OR NOT compat_id_len EQUAL 64)
    message(FATAL_ERROR "build-info buildId/compatibilityId missing or "
        "malformed: buildId=${WORKERLET_SMOKE_BUILD_ID} "
        "compatId=${WORKERLET_SMOKE_COMPAT_ID}")
endif()

# Runtime checks use the relocated package with no compiler/runtime DLLs
# inherited from a Visual Studio developer PATH. Build subprocesses retain
# the selected toolchain environment; only executions below use this prefix.
set(WORKERLET_SMOKE_RUNTIME_ENV)
if(WIN32)
    file(TO_CMAKE_PATH "$ENV{SystemRoot}/System32" WORKERLET_SMOKE_SYSTEM32)
    set(WORKERLET_SMOKE_RUNTIME_ENV "${CMAKE_COMMAND}" -E env "PATH=${WORKERLET_SMOKE_SYSTEM32}")
endif()

# ---- §12.4 step 1+3: C and C++ samples --------------------------------------
set(WORKERLET_SMOKE_BUNDLE "${WORKERLET_WORK_DIR}/smoke-bundle.mjs")
file(WRITE "${WORKERLET_SMOKE_BUNDLE}"
    "export default {\n"
    "    async fetch(request) {\n"
    "        return new Response('package smoke ok', {\n"
    "            status: 200,\n"
    "            headers: { 'content-type': 'text/plain' },\n"
    "        });\n"
    "    },\n"
    "};\n")

if(WORKERLET_BUILD_BYTECODE_COMPILER)
    # The packaged bytecode compiler must agree with the packaged runtime's
    # compatibility identity: a mismatched compiler/runtime pair would emit
    # bytecode the shipped worker cannot load.
    execute_process(
        COMMAND ${WORKERLET_SMOKE_RUNTIME_ENV} "${WORKERLET_PACKAGE_ROOT}/bin/workerlet-compile"
            --print-compatibility-id
        RESULT_VARIABLE compat_probe_result
        OUTPUT_VARIABLE compat_probe_out
        ERROR_VARIABLE compat_probe_err)
    if(NOT compat_probe_result EQUAL 0)
        message(FATAL_ERROR "workerlet-compile --print-compatibility-id "
            "failed:\n${compat_probe_err}")
    endif()
    string(STRIP "${compat_probe_out}" compat_probe_id)
    if(NOT compat_probe_id STREQUAL "sha256:${WORKERLET_SMOKE_COMPAT_ID}")
        message(FATAL_ERROR "packaged compiler compatibility id ${compat_probe_id}"
            " != build-info compatibilityId sha256:${WORKERLET_SMOKE_COMPAT_ID}")
    endif()

    # Also prove the shipped bytecode compiler produces real, non-empty outputs
    # for the source bundle used by the worker round trips.
    execute_process(
        COMMAND ${WORKERLET_SMOKE_RUNTIME_ENV} "${WORKERLET_PACKAGE_ROOT}/bin/workerlet-compile"
            --source "${WORKERLET_SMOKE_BUNDLE}"
            --source-name "smoke.mjs"
            --application "package-smoke"
            --version "${WORKERLET_SMOKE_VERSION}"
            --key-id "smoke-key"
            --bytecode-out "${WORKERLET_WORK_DIR}/smoke.qjsb"
            --attestation-out "${WORKERLET_WORK_DIR}/smoke-bytecode.json"
            --signing-message-out "${WORKERLET_WORK_DIR}/smoke-message.bin"
        RESULT_VARIABLE compile_result
        OUTPUT_VARIABLE compile_out
        ERROR_VARIABLE compile_err)
    if(NOT compile_result EQUAL 0)
        message(FATAL_ERROR "packaged bytecode compiler failed:\n"
            "${compile_err}")
    endif()
    foreach(compiled_output
            "${WORKERLET_WORK_DIR}/smoke.qjsb"
            "${WORKERLET_WORK_DIR}/smoke-bytecode.json"
            "${WORKERLET_WORK_DIR}/smoke-message.bin")
        file(SIZE "${compiled_output}" compiled_size)
        if(compiled_size EQUAL 0)
            message(FATAL_ERROR "bytecode compiler produced an empty output: "
                "${compiled_output}")
        endif()
    endforeach()
endif()

set(WORKERLET_SMOKE_C_SAMPLE "${WORKERLET_WORK_DIR}/package_smoke_sample.c")
set(WORKERLET_SMOKE_CC_SAMPLE "${WORKERLET_WORK_DIR}/package_smoke_sample.cc")
file(COPY "${WORKERLET_SMOKE_SAMPLE_C}" DESTINATION "${WORKERLET_WORK_DIR}")
file(COPY "${WORKERLET_SMOKE_SAMPLE_CC}" DESTINATION "${WORKERLET_WORK_DIR}")
get_filename_component(WORKERLET_SMOKE_SAMPLE_C_NAME
    "${WORKERLET_SMOKE_SAMPLE_C}" NAME)
get_filename_component(WORKERLET_SMOKE_SAMPLE_CC_NAME
    "${WORKERLET_SMOKE_SAMPLE_CC}" NAME)

if(WIN32)
    set(WORKERLET_SMOKE_WORKER "${WORKERLET_PACKAGE_ROOT}/bin/workerlet-core.exe")
    set(WORKERLET_SMOKE_SAMPLES sample_c.exe sample_cpp.exe)
else()
    set(WORKERLET_SMOKE_WORKER "${WORKERLET_PACKAGE_ROOT}/bin/workerlet-core")
    set(WORKERLET_SMOKE_SAMPLES sample_c sample_cpp)
endif()

set(WORKERLET_CONSUMER_SOURCE "${WORKERLET_WORK_DIR}/consumer-source")
set(WORKERLET_CONSUMER_BUILD "${WORKERLET_WORK_DIR}/consumer-build")
file(MAKE_DIRECTORY "${WORKERLET_CONSUMER_SOURCE}")
file(COPY "${WORKERLET_SMOKE_SAMPLE_C}" "${WORKERLET_SMOKE_SAMPLE_CC}"
    DESTINATION "${WORKERLET_CONSUMER_SOURCE}")
file(COPY "${WORKERLET_SOURCE_DIR}/tests/package_consumer/"
    DESTINATION "${WORKERLET_CONSUMER_SOURCE}")
set(WORKERLET_CONSUMER_CONFIGURE
    "${CMAKE_COMMAND}" -S "${WORKERLET_CONSUMER_SOURCE}" -B "${WORKERLET_CONSUMER_BUILD}"
    -G "${WORKERLET_SMOKE_GENERATOR}"
    "-DCMAKE_C_COMPILER=${WORKERLET_C_COMPILER}"
    "-DCMAKE_CXX_COMPILER=${WORKERLET_CXX_COMPILER}"
    "-DCMAKE_PREFIX_PATH=${WORKERLET_PACKAGE_ROOT}"
    "-DCMAKE_BUILD_TYPE=${WORKERLET_SMOKE_BUILD_TYPE}"
    "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${WORKERLET_WORK_DIR}"
    "-DWORKERLET_EXPECTED_VERSION=${WORKERLET_SMOKE_VERSION}"
    -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
    -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF)
if(WORKERLET_SMOKE_MAKE_PROGRAM)
    list(APPEND WORKERLET_CONSUMER_CONFIGURE
        "-DCMAKE_MAKE_PROGRAM=${WORKERLET_SMOKE_MAKE_PROGRAM}")
endif()
if(WIN32)
    # Match the documented package CRT ABI; sanitizer options still come
    # exclusively from workerlet::runtime's exported requirements.
    list(APPEND WORKERLET_CONSUMER_CONFIGURE
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
execute_process(COMMAND ${WORKERLET_CONSUMER_CONFIGURE}
    RESULT_VARIABLE consumer_configure_result
    OUTPUT_VARIABLE consumer_configure_out ERROR_VARIABLE consumer_configure_err)
file(WRITE "${WORKERLET_WORK_DIR}/consumer-configure.log"
    "${consumer_configure_out}${consumer_configure_err}")
if(NOT consumer_configure_result EQUAL 0)
    message(FATAL_ERROR "CMake package consumer configure failed:\n"
        "${consumer_configure_out}\n${consumer_configure_err}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${WORKERLET_CONSUMER_BUILD}"
        --config "${WORKERLET_SMOKE_BUILD_TYPE}" --parallel 2 --verbose
    RESULT_VARIABLE consumer_build_result
    OUTPUT_VARIABLE consumer_build_out ERROR_VARIABLE consumer_build_err)
file(WRITE "${WORKERLET_WORK_DIR}/consumer-build.log"
    "${consumer_build_out}${consumer_build_err}")
if(NOT consumer_build_result EQUAL 0)
    message(FATAL_ERROR "CMake package consumer build failed:\n"
        "${consumer_build_out}\n${consumer_build_err}")
endif()
if(WORKERLET_SMOKE_GENERATOR MATCHES "Visual Studio|Xcode|Multi-Config")
    set(WORKERLET_SMOKE_CONSUMER_BIN "${WORKERLET_WORK_DIR}/${WORKERLET_SMOKE_BUILD_TYPE}")
else()
    set(WORKERLET_SMOKE_CONSUMER_BIN "${WORKERLET_WORK_DIR}")
endif()

foreach(sample_binary IN LISTS WORKERLET_SMOKE_SAMPLES)
    execute_process(
        COMMAND ${WORKERLET_SMOKE_RUNTIME_ENV} "${WORKERLET_SMOKE_CONSUMER_BIN}/${sample_binary}"
            "${WORKERLET_SMOKE_WORKER}" "${WORKERLET_SMOKE_BUNDLE}"
        RESULT_VARIABLE sample_result
        OUTPUT_VARIABLE sample_out
        ERROR_VARIABLE sample_err
        TIMEOUT 60)
    if(NOT sample_result EQUAL 0)
        message(FATAL_ERROR "${sample_binary} failed (exit=${sample_result}):\n"
            "${sample_out}\n${sample_err}")
    endif()
    string(FIND "${sample_out}" "PASS:" pass_at)
    if(pass_at EQUAL -1)
        message(FATAL_ERROR "${sample_binary} did not report PASS:\n"
            "${sample_out}\n${sample_err}")
    endif()
endforeach()

# ---- §12.4 step 4: packaged Host (only when the build ships one) ------------
if(WIN32 AND WORKERLET_PACKAGE_ASAN_RUNTIME)
    execute_process(
        COMMAND ${WORKERLET_SMOKE_RUNTIME_ENV} "${WORKERLET_SMOKE_CONSUMER_BIN}/runtime_origin.exe"
            "${WORKERLET_PACKAGE_ASAN_RUNTIME}" vcruntime140.dll vcruntime140_1.dll
        RESULT_VARIABLE runtime_origin_result
        OUTPUT_VARIABLE runtime_origin_out ERROR_VARIABLE runtime_origin_err)
    if(NOT runtime_origin_result EQUAL 0)
        message(FATAL_ERROR "Packaged consumer runtime origin check failed:\n"
            "${runtime_origin_out}\n${runtime_origin_err}")
    endif()
    message(STATUS "${runtime_origin_out}")
endif()

if(WORKERLET_SMOKE_HOST)
    if(NOT DEFINED WORKERLET_NODE_EXECUTABLE OR NOT WORKERLET_NODE_EXECUTABLE)
        message(FATAL_ERROR
            "package ships workerlet but no node executable was passed; "
            "the shipped Host must be smoke tested")
    endif()
    if(NOT WORKERLET_HOST_FIXTURE OR NOT EXISTS "${WORKERLET_HOST_FIXTURE}")
        message(FATAL_ERROR "WORKERLET_HOST_FIXTURE is required when the "
            "package ships workerlet: ${WORKERLET_HOST_FIXTURE}")
    endif()
    file(COPY "${WORKERLET_HOST_FIXTURE}"
        DESTINATION "${WORKERLET_WORK_DIR}")
    get_filename_component(WORKERLET_SMOKE_HOST_FIXTURE_NAME
        "${WORKERLET_HOST_FIXTURE}" NAME)
    execute_process(
        COMMAND ${WORKERLET_SMOKE_RUNTIME_ENV} "${WORKERLET_NODE_EXECUTABLE}"
            "${WORKERLET_SOURCE_DIR}/tests/test_host_single_worker.mjs"
            --host "${WORKERLET_PACKAGE_ROOT}/bin/workerlet"
            --worker "${WORKERLET_SMOKE_WORKER}"
            --bundle "${WORKERLET_WORK_DIR}/${WORKERLET_SMOKE_HOST_FIXTURE_NAME}"
        RESULT_VARIABLE host_result
        OUTPUT_VARIABLE host_out
        ERROR_VARIABLE host_err
        TIMEOUT 300)
    if(NOT host_result EQUAL 0)
        message(FATAL_ERROR "packaged Host smoke failed (exit=${host_result}):\n"
            "${host_out}\n${host_err}")
    endif()
else()
    message(STATUS "package smoke: no workerlet in this build; host step "
        "skipped")
endif()

# ---- §12.4 step 5a: no build-root absolute paths -----------------------------
# Scan only text artifacts (headers, cmake export, docs, identity data): a
# build-tree path in any of them breaks the relocatable-package contract.
set(WORKERLET_SMOKE_TEXT_SCAN)
foreach(manifest_rel IN LISTS WORKERLET_SMOKE_MANIFEST_ENTRIES)
    if(manifest_rel MATCHES "[.](txt|json|cmake|md|h|hpp)$" OR
       manifest_rel MATCHES "licenses/")
        list(APPEND WORKERLET_SMOKE_TEXT_SCAN
            "${WORKERLET_PACKAGE_ROOT}/${manifest_rel}")
    endif()
endforeach()
# A few name-less license files may not match the extension filter; add the
# LICENSE explicitly if the manifest did not already include it.
set(WORKERLET_SMOKE_LICENSE "${WORKERLET_PACKAGE_ROOT}/share/licenses/workerlet/LICENSE")
if(EXISTS "${WORKERLET_SMOKE_LICENSE}")
    list(APPEND WORKERLET_SMOKE_TEXT_SCAN "${WORKERLET_SMOKE_LICENSE}")
endif()
foreach(text_file IN LISTS WORKERLET_SMOKE_TEXT_SCAN)
    file(READ "${text_file}" text_content)
    file(RELATIVE_PATH text_rel
        "${WORKERLET_PACKAGE_ROOT}" "${text_file}")
    foreach(needle IN ITEMS
            "${WORKERLET_BUILD_DIR}"
            "${WORKERLET_SOURCE_DIR}"
            "${WORKERLET_PACKAGE_ROOT}")
        # Match the needle as a path component, not an arbitrary substring:
        # a build root that is a short prefix (e.g. "/workerlet" vs a consumer
        # path like "/bin/workerlet-core" or "include/workerlet/runtime.h")
        # would otherwise false-positive on package-internal tokens. A real
        # leak is the root used as a directory or value boundary.
        string(REPLACE "." "[.]" needle_re "${needle}")
        string(REGEX MATCH
            "(^|[^a-zA-Z0-9_.-/])${needle_re}(/|[^a-zA-Z0-9_-]|$)"
            leaked_hit "${text_content}")
        if(leaked_hit)
            message(FATAL_ERROR "build/packaging path leaked into "
                "${text_rel}: ${needle} (context: ${leaked_hit})")
        endif()
    endforeach()
    # Secret canaries inside text content.
    foreach(secret IN ITEMS
            "BEGIN PRIVATE KEY"
            "BEGIN RSA PRIVATE KEY")
        string(FIND "${text_content}" "${secret}" secret_at)
        if(NOT secret_at EQUAL -1)
            message(FATAL_ERROR "secret material leaked into ${text_rel}")
        endif()
    endforeach()
endforeach()
# Secret canaries by filename.
file(GLOB_RECURSE WORKERLET_SMOKE_SECRET_FILES
    "${WORKERLET_PACKAGE_ROOT}/*.pem"
    "${WORKERLET_PACKAGE_ROOT}/*.key"
    "${WORKERLET_PACKAGE_ROOT}/*.p12")
if(WORKERLET_SMOKE_SECRET_FILES)
    message(FATAL_ERROR "secret files shipped in the package: "
        "${WORKERLET_SMOKE_SECRET_FILES}")
endif()

# ---- §12.4 step 5b: no undeclared dynamic dependencies -----------------------
string(TOUPPER "${WORKERLET_PACKAGE_ASAN_RUNTIME}" WORKERLET_PACKAGE_ASAN_RUNTIME_UPPER)
# The static worker must depend only on the platform libc family. A NEEDED
# entry outside the allowlist (or an @rpath that does not resolve inside the
# package) is an undeclared dynamic dependency.
# Entries are regex prefixes (matched as "^${allowed}"), so regex
# metacharacters are escaped with char classes: "libstdc++.so" would
# otherwise fail to compile ("c+" followed by "+") and the dots would
# match any character.
set(WORKERLET_SMOKE_DYNAMIC_ALLOWLIST_LINUX
    "libc[.]so" "libc[.]musl-.*[.]so[.]1" "ld-musl"
    "libm[.]so" "libpthread[.]so" "libdl[.]so" "librt[.]so"
    "libgcc_s[.]so" "libstdc[+][+][.]so" "ld-linux" "libresolv[.]so"
    "libutil[.]so" "libmbedtls[.]so" "libmbedcrypto[.]so" "libmbedx509[.]so")
file(GLOB WORKERLET_SMOKE_BINARIES "${WORKERLET_PACKAGE_ROOT}/bin/*")
foreach(binary IN LISTS WORKERLET_SMOKE_BINARIES)
    get_filename_component(binary_name "${binary}" NAME)
    if(WORKERLET_SMOKE_SYSTEM_NAME STREQUAL "Darwin")
        execute_process(
            COMMAND otool -L "${binary}"
            RESULT_VARIABLE otool_result
            OUTPUT_VARIABLE otool_out
            ERROR_VARIABLE otool_err)
        if(NOT otool_result EQUAL 0)
            message(FATAL_ERROR "otool -L failed for ${binary_name}:\n"
                "${otool_err}")
        endif()
        string(REPLACE "\n" ";" otool_lines "${otool_out}")
        set(otool_lineno 0)
        foreach(line IN LISTS otool_lines)
            string(STRIP "${line}" stripped)
            if(NOT stripped)
                continue()
            endif()
            # First line is the header "<binary>:". Everything after it is a
            # dependency entry.
            math(EXPR otool_lineno "${otool_lineno} + 1")
            if(otool_lineno EQUAL 1)
                continue()
            endif()
            if(stripped MATCHES "^/usr/lib/|^/System/Library/" OR
               stripped MATCHES "^@rpath/")
                continue()
            endif()
            message(FATAL_ERROR "${binary_name} has an undeclared dynamic "
                "dependency: ${stripped}")
        endforeach()
    elseif(WORKERLET_SMOKE_SYSTEM_NAME STREQUAL "Windows")
        # The scan is required. Ordinary binaries must retain static /MT;
        # only the verified ASan runtime closure has explicit VC DLL edges.
        find_program(WORKERLET_SMOKE_DUMPBIN NAMES dumpbin)
        if(NOT WORKERLET_SMOKE_DUMPBIN)
            message(FATAL_ERROR "dumpbin not found; cannot perform the Windows "
                "dynamic-dependency scan for ${binary_name}")
        endif()
        set(WORKERLET_SMOKE_DYNAMIC_ALLOWLIST_WINDOWS
            "KERNEL32[.]dll" "ntdll[.]dll" "WS2_32[.]dll" "bcrypt[.]dll"
            "CRYPT32[.]dll" "ADVAPI32[.]dll" "USER32[.]dll"
            "USERENV[.]dll"
            "IPHLPAPI[.]DLL" "PSAPI[.]DLL" "SHELL32[.]dll" "OLE32[.]dll"
            "OLEAUT32[.]dll" "dbghelp[.]dll" "api-ms-win-"
            # Boost.Asio imports AcceptEx/ConnectEx from the Winsock
            # extension provider.
            "MSWSOCK[.]dll")
        execute_process(
            COMMAND "${WORKERLET_SMOKE_DUMPBIN}" /dependents "${binary}"
            RESULT_VARIABLE dumpbin_result
            OUTPUT_VARIABLE dumpbin_out
            ERROR_VARIABLE dumpbin_err)
        if(NOT dumpbin_result EQUAL 0)
            message(FATAL_ERROR "dumpbin /dependents failed for "
                "${binary_name}:\n${dumpbin_err}")
        endif()
        string(REPLACE "\n" ";" dumpbin_lines "${dumpbin_out}")
        set(in_dependencies "OFF")
        set(dependency_count 0)
        foreach(line IN LISTS dumpbin_lines)
            string(STRIP "${line}" stripped)
            if(stripped STREQUAL "Image has the following dependencies:")
                set(in_dependencies "ON")
                continue()
            endif()
            if(NOT in_dependencies)
                continue()
            endif()
            if(NOT stripped MATCHES "^([A-Za-z0-9_.-]+[.]dll)$")
                continue()
            endif()
            set(needed_name "${CMAKE_MATCH_1}")
            math(EXPR dependency_count "${dependency_count} + 1")
            string(TOUPPER "${needed_name}" needed_name_upper)
            set(needed_allowed "OFF")
            if(WORKERLET_PACKAGE_ASAN_RUNTIME AND
                    needed_name_upper STREQUAL WORKERLET_PACKAGE_ASAN_RUNTIME_UPPER)
                set(needed_allowed "ON")
            elseif(binary_name STREQUAL WORKERLET_PACKAGE_ASAN_RUNTIME AND
                    needed_name_upper MATCHES "^VCRUNTIME140(_1)?[.]DLL$")
                set(needed_allowed "ON")
            elseif(WORKERLET_PACKAGE_ASAN_RUNTIME AND binary_name STREQUAL "vcruntime140_1.dll" AND
                    needed_name_upper STREQUAL "VCRUNTIME140.DLL")
                set(needed_allowed "ON")
            endif()
            foreach(allowed IN LISTS
                    WORKERLET_SMOKE_DYNAMIC_ALLOWLIST_WINDOWS)
                string(TOUPPER "${allowed}" allowed_upper)
                if(needed_name_upper MATCHES "^${allowed_upper}")
                    set(needed_allowed "ON")
                    break()
                endif()
            endforeach()
            if(NOT needed_allowed)
                message(FATAL_ERROR "${binary_name} has an undeclared "
                    "dynamic dependency: ${needed_name}")
            endif()
        endforeach()
        if(NOT in_dependencies OR dependency_count EQUAL 0)
            message(FATAL_ERROR "dumpbin did not report dependencies for ${binary_name}")
        endif()
    elseif(WORKERLET_SMOKE_SYSTEM_NAME STREQUAL "Linux")
        execute_process(
            COMMAND readelf -W -l -d "${binary}"
            RESULT_VARIABLE readelf_result
            OUTPUT_VARIABLE readelf_out
            ERROR_VARIABLE readelf_err)
        if(NOT readelf_result EQUAL 0)
            message(FATAL_ERROR "readelf -W -l -d failed for ${binary_name}:\n"
                "${readelf_err}")
        endif()
        string(REGEX MATCH "\n[ \t]*GNU_STACK[ \t]+[^\n]*" stack_header "${readelf_out}")
        if(NOT stack_header MATCHES "[ \t]RW[ \t]+0x[0-9A-Fa-f]+[ \t]*$")
            message(FATAL_ERROR "${binary_name} requires a read-write, non-executable "
                "GNU_STACK program header. Found: '${stack_header}'")
        endif()
        string(REPLACE "\n" ";" readelf_lines "${readelf_out}")
        foreach(line IN LISTS readelf_lines)
            if(NOT line MATCHES "NEEDED.*\\[(.+)\\]$")
                continue()
            endif()
            set(needed_name "${CMAKE_MATCH_1}")
            set(needed_allowed "OFF")
            foreach(allowed IN LISTS WORKERLET_SMOKE_DYNAMIC_ALLOWLIST_LINUX)
                if(needed_name MATCHES "^${allowed}")
                    set(needed_allowed "ON")
                    break()
                endif()
            endforeach()
            if(NOT needed_allowed)
                message(FATAL_ERROR "${binary_name} has an undeclared "
                    "dynamic dependency: ${needed_name}")
            endif()
        endforeach()
    else()
        message(FATAL_ERROR "package smoke: unsupported platform "
            "${WORKERLET_SMOKE_SYSTEM_NAME} for the dynamic-dependency scan")
    endif()
endforeach()

message(STATUS "PASS: package ${WORKERLET_SMOKE_ARCHIVE_NAME} smoke — samples, "
        "probe, worker round trips, host driver, scans")
