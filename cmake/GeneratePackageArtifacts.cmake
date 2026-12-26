# Package artifact generation (remediation spec §12.2/§12.3).
#
# Runs at INSTALL time (via install(CODE) in workerlet-package.cmake) against
# the completed install prefix, so the manifest and SBOM describe exactly
# what ships. Produces:
#
#   <prefix>/share/workerlet/FILE-MANIFEST.txt   every file, name <tab> size
#                                             <tab> sha256
#   <prefix>/share/workerlet/SBOM.spdx.json      SPDX 2.3 document: the workerlet
#                                             package (build_id etc.), the
#                                             vendored dependency packages
#                                             pinned by overlay commit, and
#                                             every shipped file with its
#                                             SHA-256
#
# The two output files exclude themselves (and each other) from the walk.
# 'created' in the SBOM is the workerlet commit date, which is deterministic
# per commit — two builds of the same commit produce byte-identical SBOMs.
#
# Usage (script mode, invoked by install(CODE)):
#   cmake -DWORKERLET_SBOM_NAME=... -DWORKERLET_SBOM_VERSION=...
#         -DWORKERLET_SBOM_BUILD_ID=... -DWORKERLET_SBOM_COMPAT_ID=...
#         -DWORKERLET_SBOM_COMMIT=... -DWORKERLET_SBOM_COMMIT_DATE=...
#         -DWORKERLET_SBOM_QUICKJS=... -DWORKERLET_SBOM_OVERLAY_KEY=...
#         -DWORKERLET_SBOM_OVERLAY_MANIFEST=...
#         -DWORKERLET_SBOM_PREFIX=<install prefix>
#         -P cmake/GeneratePackageArtifacts.cmake
#
# CMake 4.4 string(JSON) semantics used below (verified against 4.4.0):
#   * there is no document-init mode; SET with json-string "{}" creates the
#     document and each subsequent SET carries the accumulated JSON back in
#   * the SET <value> must itself be valid JSON text — a bare string like
#     SPDX-2.3 is a parse error, so every scalar is passed JSON-escaped
#     ("\"${VAR}\""); arrays and objects pass through as JSON
#   * a multi-argument set() forms a semicolon list; joining JSON fragments
#     must therefore happen inside ONE quoted argument.

cmake_policy(SET CMP0057 NEW)

foreach(WORKERLET_GPA_REQUIRED
        WORKERLET_SBOM_NAME WORKERLET_SBOM_VERSION WORKERLET_SBOM_BUILD_ID
        WORKERLET_SBOM_COMPAT_ID WORKERLET_SBOM_COMMIT WORKERLET_SBOM_COMMIT_DATE
        WORKERLET_SBOM_QUICKJS WORKERLET_SBOM_OVERLAY_KEY
        WORKERLET_SBOM_OVERLAY_MANIFEST WORKERLET_SBOM_PREFIX)
    if(NOT DEFINED ${WORKERLET_GPA_REQUIRED})
        message(FATAL_ERROR "GeneratePackageArtifacts requires "
            "${WORKERLET_GPA_REQUIRED}")
    endif()
    # Fail closed against the install(CODE) quoting hazard: a quoted -D value
    # arrives with literal quote characters, and string(JSON) SET truncates
    # double-quoted JSON to its first valid value instead of erroring — an
    # empty documentNamespace/created would silently ship. The install prefix
    # is a filesystem path, not a JSON identity scalar; spaces are valid there.
    if(WORKERLET_GPA_REQUIRED STREQUAL "WORKERLET_SBOM_PREFIX")
        set(WORKERLET_GPA_INVALID "[\"\n\r\t;]")
    else()
        set(WORKERLET_GPA_INVALID "[\"\n\r\t ]")
    endif()
    if("${${WORKERLET_GPA_REQUIRED}}" MATCHES "${WORKERLET_GPA_INVALID}")
        message(FATAL_ERROR "GeneratePackageArtifacts: ${WORKERLET_GPA_REQUIRED} "
            "contains quoting/whitespace (install(CODE) quoting violated): "
            "[${${WORKERLET_GPA_REQUIRED}}]")
    endif()
endforeach()

set(WORKERLET_GPA_OUT_DIR "${WORKERLET_SBOM_PREFIX}/share/workerlet")
set(WORKERLET_GPA_MANIFEST "${WORKERLET_GPA_OUT_DIR}/FILE-MANIFEST.txt")
set(WORKERLET_GPA_SBOM "${WORKERLET_GPA_OUT_DIR}/SBOM.spdx.json")

# ---- walk the installed tree ------------------------------------------------
set(WORKERLET_GPA_ENTRIES)
set(WORKERLET_GPA_MANIFEST_LINES)
file(GLOB_RECURSE WORKERLET_GPA_ALL_FILES
    "${WORKERLET_SBOM_PREFIX}/*")
list(SORT WORKERLET_GPA_ALL_FILES)
foreach(WORKERLET_GPA_FILE IN LISTS WORKERLET_GPA_ALL_FILES)
    get_filename_component(WORKERLET_GPA_BASENAME "${WORKERLET_GPA_FILE}" NAME)
    if(WORKERLET_GPA_BASENAME STREQUAL "FILE-MANIFEST.txt" OR
       WORKERLET_GPA_BASENAME STREQUAL "SBOM.spdx.json")
        continue()
    endif()
    file(SHA256 "${WORKERLET_GPA_FILE}" WORKERLET_GPA_SHA)
    file(SIZE "${WORKERLET_GPA_FILE}" WORKERLET_GPA_SIZE)
    file(RELATIVE_PATH WORKERLET_GPA_REL
        "${WORKERLET_SBOM_PREFIX}" "${WORKERLET_GPA_FILE}")
    string(APPEND WORKERLET_GPA_MANIFEST_LINES
        "${WORKERLET_GPA_REL}\t${WORKERLET_GPA_SIZE}\t${WORKERLET_GPA_SHA}\n")
    list(APPEND WORKERLET_GPA_ENTRIES
        "${WORKERLET_GPA_REL}|${WORKERLET_GPA_SIZE}|${WORKERLET_GPA_SHA}")
endforeach()
file(WRITE "${WORKERLET_GPA_MANIFEST}" "${WORKERLET_GPA_MANIFEST_LINES}")

# ---- SPDX 2.3 document ------------------------------------------------------
# Packages: workerlet (the artifact) and the vendored dependencies pinned by
# the overlay — each is identifiable by its locked commit. Files: every
# shipped file with its SHA-256. Relationships connect document → package →
# files and package → dependency packages.
string(JSON WORKERLET_GPA_SBOM_JSON SET "{}"
    "spdxVersion" "\"SPDX-2.3\"")
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "dataLicense" "\"CC0-1.0\"")
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "SPDXID" "\"SPDXRef-DOCUMENT\"")
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "name" "\"${WORKERLET_SBOM_NAME}-sbom\"")
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "documentNamespace"
    "\"https://workerlet.dev/sbom/${WORKERLET_SBOM_BUILD_ID}\"")
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "documentDescribes" ["SPDXRef-Package-workerlet"])
# Dotted member names are NOT path navigation in string(JSON) — they create
# flat keys — so nested objects are built bottom-up and inserted as values.
string(JSON WORKERLET_GPA_CREATION SET "{}"
    "created" "\"${WORKERLET_SBOM_COMMIT_DATE}\"")
string(JSON WORKERLET_GPA_CREATION SET "${WORKERLET_GPA_CREATION}"
    "creators" ["Tool: workerlet-build"])
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "creationInfo" "${WORKERLET_GPA_CREATION}")

# workerlet package: build_id and compatibility_id are the identity anchors
# the CI evidence index records (spec §12.5).
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "{}"
    "SPDXID" "\"SPDXRef-Package-workerlet\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "name" "\"workerlet\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "versionInfo" "\"${WORKERLET_SBOM_VERSION}\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "licenseConcluded" "\"Apache-2.0\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "downloadLocation" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "copyrightText" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "builtDate" "\"${WORKERLET_SBOM_COMMIT_DATE}\"")
string(JSON WORKERLET_GPA_PKG_WORKERLET SET "${WORKERLET_GPA_PKG_WORKERLET}"
    "comment"
    "\"build_id=${WORKERLET_SBOM_BUILD_ID} compatibility_id=${WORKERLET_SBOM_COMPAT_ID}\"")

# Vendored dependency packages pinned by the overlay. Commit hashes are the
# txiki.js overlay values from the locked manifest (vendor + quickjs), the
# overlay key/manifest identify the patched set.
string(JSON WORKERLET_GPA_PKG_TXIKI SET "{}"
    "SPDXID" "\"SPDXRef-Package-Txiki\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "name" "\"txiki.js\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "versionInfo" "\"v26.11.0\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "licenseConcluded" "\"MIT\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "downloadLocation" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "copyrightText" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_TXIKI SET "${WORKERLET_GPA_PKG_TXIKI}"
    "comment"
    "\"overlay_key=${WORKERLET_SBOM_OVERLAY_KEY} overlay_manifest=${WORKERLET_SBOM_OVERLAY_MANIFEST}\"")

string(JSON WORKERLET_GPA_PKG_QUICKJS SET "{}"
    "SPDXID" "\"SPDXRef-Package-QuickJS\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "name" "\"quickjs-turbo\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "versionInfo" "\"${WORKERLET_SBOM_QUICKJS}\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "licenseConcluded" "\"MIT\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "downloadLocation" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "copyrightText" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_QUICKJS SET "${WORKERLET_GPA_PKG_QUICKJS}"
    "comment" "\"locked quickjs-turbo commit layered over the txiki.js overlay\"")

file(READ "${CMAKE_CURRENT_LIST_DIR}/../vendor/txiki.js/deps/libwebsockets/CMakeLists.txt" _workerlet_gpa_lws_cmake)
foreach(_part MAJOR MINOR PATCH_NUMBER)
    string(REGEX MATCH "set\\(CPACK_PACKAGE_VERSION_${_part} \"([0-9]+)\"\\)" _lws_match "${_workerlet_gpa_lws_cmake}")
    if(NOT _lws_match)
        message(FATAL_ERROR "GeneratePackageArtifacts: cannot read libwebsockets ${_part} version")
    endif()
    set(_workerlet_gpa_lws_${_part} "${CMAKE_MATCH_1}")
endforeach()
set(WORKERLET_GPA_LWS_VERSION "${_workerlet_gpa_lws_MAJOR}.${_workerlet_gpa_lws_MINOR}.${_workerlet_gpa_lws_PATCH_NUMBER}")

string(JSON WORKERLET_GPA_PKG_LWS SET "{}"
    "SPDXID" "\"SPDXRef-Package-LibWebSockets\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "name" "\"libwebsockets\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "versionInfo" "\"${WORKERLET_GPA_LWS_VERSION}\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "licenseConcluded" "\"MIT\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "downloadLocation" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "copyrightText" "\"NOASSERTION\"")
string(JSON WORKERLET_GPA_PKG_LWS SET "${WORKERLET_GPA_PKG_LWS}"
    "comment" "\"vendored under the txiki.js overlay (0011-lws-cpack-top-level)\"")

# string(CONCAT) only: a multi-argument set() would form a semicolon list
# and corrupt the JSON array at install time.
string(CONCAT WORKERLET_GPA_PACKAGES
    "${WORKERLET_GPA_PKG_WORKERLET},${WORKERLET_GPA_PKG_TXIKI},"
    "${WORKERLET_GPA_PKG_QUICKJS},${WORKERLET_GPA_PKG_LWS}")
set(WORKERLET_GPA_EXTRA_RELS "")
set(vec_vendor "${WORKERLET_SBOM_PREFIX}/share/licenses/workerlet/sqlite-vec/VENDOR.txt")
if(EXISTS "${vec_vendor}")
    file(STRINGS "${vec_vendor}" vec_header LIMIT_COUNT 1)
    if(NOT vec_header MATCHES "^sqlite-vec v([0-9]+[.][0-9]+[.][0-9]+) ")
        message(FATAL_ERROR "Invalid sqlite-vec version in ${vec_vendor}")
    endif()
    string(APPEND WORKERLET_GPA_PACKAGES
        ",{\"SPDXID\":\"SPDXRef-Package-SqliteVec\",\"name\":\"sqlite-vec\","
        "\"versionInfo\":\"${CMAKE_MATCH_1}\",\"licenseConcluded\":\"MIT\","
        "\"downloadLocation\":\"NOASSERTION\",\"copyrightText\":\"NOASSERTION\"}")
    string(APPEND WORKERLET_GPA_EXTRA_RELS
        ",{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"SPDXRef-Package-SqliteVec\","
        "\"relationshipType\":\"DEPENDS_ON\"}")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/ReadPackageNativeProviders.cmake")
workerlet_read_package_native_providers("${WORKERLET_SBOM_PREFIX}" "")
if(WORKERLET_PACKAGE_HAS_OPENSSL)
    set(WORKERLET_GPA_PKG_OPENSSL "{}")
    foreach(pair
            "SPDXID|SPDXRef-Package-OpenSSL"
            "name|openssl"
            "versionInfo|${WORKERLET_PACKAGE_OPENSSL_VERSION}"
            "licenseConcluded|Apache-2.0"
            "downloadLocation|NOASSERTION"
            "copyrightText|NOASSERTION"
            "comment|${WORKERLET_PACKAGE_OPENSSL_COMMENT}")
        string(REPLACE "|" ";" parts "${pair}")
        list(GET parts 0 key)
        list(GET parts 1 value)
        string(JSON WORKERLET_GPA_PKG_OPENSSL SET "${WORKERLET_GPA_PKG_OPENSSL}" "${key}" "\"${value}\"")
    endforeach()
    string(APPEND WORKERLET_GPA_PACKAGES ",${WORKERLET_GPA_PKG_OPENSSL}")
    string(APPEND WORKERLET_GPA_EXTRA_RELS
        ",{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"SPDXRef-Package-OpenSSL\","
        "\"relationshipType\":\"DEPENDS_ON\"}")
endif()
if(WORKERLET_PACKAGE_HAS_CARES)
    set(WORKERLET_GPA_PKG_CARES "{}")
    foreach(pair
            "SPDXID|SPDXRef-Package-CAres"
            "name|c-ares"
            "versionInfo|${WORKERLET_PACKAGE_CARES_VERSION}"
            "licenseConcluded|MIT"
            "downloadLocation|NOASSERTION"
            "copyrightText|NOASSERTION"
            "comment|${WORKERLET_PACKAGE_CARES_COMMENT}")
        string(REPLACE "|" ";" parts "${pair}")
        list(GET parts 0 key)
        list(GET parts 1 value)
        string(JSON WORKERLET_GPA_PKG_CARES SET "${WORKERLET_GPA_PKG_CARES}" "${key}" "\"${value}\"")
    endforeach()
    string(APPEND WORKERLET_GPA_PACKAGES ",${WORKERLET_GPA_PKG_CARES}")
    string(APPEND WORKERLET_GPA_EXTRA_RELS
        ",{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"SPDXRef-Package-CAres\","
        "\"relationshipType\":\"DEPENDS_ON\"}")
endif()
if(WORKERLET_PACKAGE_HAS_WINICONV)
    set(WORKERLET_GPA_PKG_WINICONV "{}")
    foreach(pair
            "SPDXID|SPDXRef-Package-WinIconv"
            "name|win-iconv"
            "versionInfo|${WORKERLET_PACKAGE_WINICONV_VERSION}"
            "licenseConcluded|NOASSERTION"
            "downloadLocation|NOASSERTION"
            "copyrightText|NOASSERTION"
            "comment|${WORKERLET_PACKAGE_WINICONV_COMMENT}")
        string(REPLACE "|" ";" parts "${pair}")
        list(GET parts 0 key)
        list(GET parts 1 value)
        string(JSON WORKERLET_GPA_PKG_WINICONV SET "${WORKERLET_GPA_PKG_WINICONV}" "${key}" "\"${value}\"")
    endforeach()
    string(APPEND WORKERLET_GPA_PACKAGES ",${WORKERLET_GPA_PKG_WINICONV}")
    string(APPEND WORKERLET_GPA_EXTRA_RELS
        ",{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"SPDXRef-Package-WinIconv\","
        "\"relationshipType\":\"DEPENDS_ON\"}")
endif()
set(WORKERLET_PACKAGE_RUNTIME_FILES)
if(EXISTS "${WORKERLET_SBOM_PREFIX}/share/workerlet/asan-runtime.json")
    include("${CMAKE_CURRENT_LIST_DIR}/ReadPackageAsanRuntime.cmake")
    workerlet_read_package_asan_runtime("${WORKERLET_SBOM_PREFIX}")
    set(WORKERLET_GPA_PKG_MSVC "{}")
    foreach(pair
            "SPDXID|SPDXRef-Package-MsvcRuntime"
            "name|msvc-runtime"
            "versionInfo|${WORKERLET_PACKAGE_RUNTIME_COMPILER_VERSION}"
            "licenseConcluded|NOASSERTION"
            "downloadLocation|NOASSERTION"
            "copyrightText|NOASSERTION"
            "comment|${WORKERLET_PACKAGE_RUNTIME_COMMENT}")
        string(REPLACE "|" ";" parts "${pair}")
        list(GET parts 0 key)
        list(GET parts 1 value)
        string(JSON WORKERLET_GPA_PKG_MSVC SET "${WORKERLET_GPA_PKG_MSVC}" "${key}" "\"${value}\"")
    endforeach()
    string(APPEND WORKERLET_GPA_PACKAGES ",${WORKERLET_GPA_PKG_MSVC}")
endif()
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "packages" "[${WORKERLET_GPA_PACKAGES}]")

# Files with hashes.
set(WORKERLET_GPA_FILE_OBJS)
set(WORKERLET_GPA_RELATIONSHIPS)
list(LENGTH WORKERLET_GPA_ENTRIES WORKERLET_GPA_ENTRY_COUNT)
set(WORKERLET_GPA_INDEX 0)
foreach(WORKERLET_GPA_ENTRY IN LISTS WORKERLET_GPA_ENTRIES)
    string(REPLACE "|" ";" WORKERLET_GPA_PARTS "${WORKERLET_GPA_ENTRY}")
    list(GET WORKERLET_GPA_PARTS 0 WORKERLET_GPA_REL)
    list(GET WORKERLET_GPA_PARTS 1 WORKERLET_GPA_SIZE)
    list(GET WORKERLET_GPA_PARTS 2 WORKERLET_GPA_SHA)
    set(WORKERLET_GPA_FILE_ID "SPDXRef-File-${WORKERLET_GPA_INDEX}")
    string(JSON WORKERLET_GPA_FILE_OBJ SET "{}"
        "SPDXID" "\"${WORKERLET_GPA_FILE_ID}\"")
    string(JSON WORKERLET_GPA_FILE_OBJ SET "${WORKERLET_GPA_FILE_OBJ}"
        "fileName" "\"/${WORKERLET_GPA_REL}\"")
    string(JSON WORKERLET_GPA_FILE_OBJ SET "${WORKERLET_GPA_FILE_OBJ}"
        "licenseConcluded" "\"Apache-2.0\"")
    string(REGEX REPLACE "^bin/" "" WORKERLET_GPA_DLL "${WORKERLET_GPA_REL}")
    if(WORKERLET_GPA_REL STREQUAL "bin/${WORKERLET_GPA_DLL}" AND
            WORKERLET_GPA_DLL IN_LIST WORKERLET_PACKAGE_RUNTIME_FILES)
        string(JSON WORKERLET_GPA_FILE_OBJ SET "${WORKERLET_GPA_FILE_OBJ}"
            "licenseConcluded" "\"NOASSERTION\"")
    endif()
    string(JSON WORKERLET_GPA_FILE_OBJ SET "${WORKERLET_GPA_FILE_OBJ}"
        "copyrightText" "\"NOASSERTION\"")
    string(JSON WORKERLET_GPA_CHECKSUM SET "{}"
        "algorithm" "\"SHA256\"")
    string(JSON WORKERLET_GPA_CHECKSUM SET "${WORKERLET_GPA_CHECKSUM}"
        "checksumValue" "\"${WORKERLET_GPA_SHA}\"")
    string(JSON WORKERLET_GPA_FILE_OBJ SET "${WORKERLET_GPA_FILE_OBJ}"
        "checksums" "[${WORKERLET_GPA_CHECKSUM}]")
    if(WORKERLET_GPA_FILE_OBJS)
        set(WORKERLET_GPA_FILE_OBJS
            "${WORKERLET_GPA_FILE_OBJS},${WORKERLET_GPA_FILE_OBJ}")
    else()
        set(WORKERLET_GPA_FILE_OBJS "${WORKERLET_GPA_FILE_OBJ}")
    endif()
    if(WORKERLET_GPA_RELATIONSHIPS)
        string(APPEND WORKERLET_GPA_RELATIONSHIPS ",")
    endif()
    string(APPEND WORKERLET_GPA_RELATIONSHIPS
        "{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"${WORKERLET_GPA_FILE_ID}\","
        "\"relationshipType\":\"CONTAINS\"}")
    math(EXPR WORKERLET_GPA_INDEX "${WORKERLET_GPA_INDEX} + 1")
endforeach()
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "files" "[${WORKERLET_GPA_FILE_OBJS}]")

# Relationships: document → workerlet package; workerlet → dependency packages.
# string(CONCAT) again — the fragments must not become a semicolon list.
string(CONCAT WORKERLET_GPA_DOC_RELS
    "{\"spdxElementId\":\"SPDXRef-DOCUMENT\","
    "\"relatedSpdxElement\":\"SPDXRef-Package-workerlet\","
    "\"relationshipType\":\"DESCRIBES\"},"
    "{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
    "\"relatedSpdxElement\":\"SPDXRef-Package-Txiki\","
    "\"relationshipType\":\"DEPENDS_ON\"},"
    "{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
    "\"relatedSpdxElement\":\"SPDXRef-Package-QuickJS\","
    "\"relationshipType\":\"DEPENDS_ON\"},"
    "{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
    "\"relatedSpdxElement\":\"SPDXRef-Package-LibWebSockets\","
    "\"relationshipType\":\"DEPENDS_ON\"}")
set(WORKERLET_GPA_ALL_RELS "${WORKERLET_GPA_DOC_RELS}${WORKERLET_GPA_EXTRA_RELS}")
if(WORKERLET_PACKAGE_RUNTIME_FILES)
    string(APPEND WORKERLET_GPA_ALL_RELS
        ",{\"spdxElementId\":\"SPDXRef-Package-workerlet\","
        "\"relatedSpdxElement\":\"SPDXRef-Package-MsvcRuntime\","
        "\"relationshipType\":\"DEPENDS_ON\"}")
endif()
if(WORKERLET_GPA_RELATIONSHIPS)
    string(APPEND WORKERLET_GPA_ALL_RELS ",${WORKERLET_GPA_RELATIONSHIPS}")
endif()
string(JSON WORKERLET_GPA_SBOM_JSON SET "${WORKERLET_GPA_SBOM_JSON}"
    "relationships" "[${WORKERLET_GPA_ALL_RELS}]")

file(WRITE "${WORKERLET_GPA_SBOM}" "${WORKERLET_GPA_SBOM_JSON}\n")
