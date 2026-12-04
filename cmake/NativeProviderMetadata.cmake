# Record the actual linked native provider versions, library digests, and
# source/patch provenance into share/capsid/native-providers.json so the SBOM
# and release package verifier inspect the exact libraries linked into the
# shipped binaries rather than trusting workflow comments.
include_guard(GLOBAL)

function(capsid_resolve_provider_library target fallback_value out_path)
    set(resolved "")
    string(TOUPPER "${CMAKE_BUILD_TYPE}" build_cfg)
    if(NOT build_cfg)
        set(build_cfg "RELEASE")
    endif()
    set(props
        "IMPORTED_LOCATION_${build_cfg}"
        "IMPORTED_IMPLIB_${build_cfg}"
        "IMPORTED_LOCATION"
        "IMPORTED_IMPLIB"
        "IMPORTED_LOCATION_RELEASE"
        "IMPORTED_IMPLIB_RELEASE"
        "IMPORTED_LOCATION_RELWITHDEBINFO"
        "IMPORTED_LOCATION_MINSIZEREL"
        "IMPORTED_LOCATION_NOCONFIG"
        "IMPORTED_LOCATION_NONE"
        "IMPORTED_LOCATION_DEBUG"
        "IMPORTED_IMPLIB_DEBUG")
    set(queue "${target}")
    set(visited "")
    while(queue AND NOT resolved)
        list(POP_FRONT queue current)
        if(current IN_LIST visited OR NOT TARGET "${current}")
            continue()
        endif()
        list(APPEND visited "${current}")
        get_target_property(aliased "${current}" ALIASED_TARGET)
        if(aliased AND TARGET "${aliased}")
            set(current "${aliased}")
        endif()
        foreach(prop IN LISTS props)
            get_target_property(candidate "${current}" "${prop}")
            if(candidate AND NOT candidate STREQUAL "candidate-NOTFOUND" AND EXISTS "${candidate}"
                    AND NOT IS_DIRECTORY "${candidate}")
                set(resolved "${candidate}")
                break()
            endif()
        endforeach()
        if(NOT resolved)
            get_target_property(target_type "${current}" TYPE)
            if(target_type STREQUAL "INTERFACE_LIBRARY")
                get_target_property(iface_libs "${current}" INTERFACE_LINK_LIBRARIES)
                if(iface_libs)
                    foreach(dep IN LISTS iface_libs)
                        if(TARGET "${dep}")
                            list(APPEND queue "${dep}")
                        endif()
                    endforeach()
                endif()
            endif()
        endif()
    endwhile()
    if(NOT resolved AND fallback_value)
        set(want_keyword "optimized")
        if(build_cfg STREQUAL "DEBUG")
            set(want_keyword "debug")
        endif()
        set(capture_next FALSE)
        set(plain_candidate "")
        foreach(item IN LISTS fallback_value)
            if(item STREQUAL "optimized" OR item STREQUAL "debug" OR item STREQUAL "general")
                if(item STREQUAL want_keyword OR item STREQUAL "general")
                    set(capture_next TRUE)
                else()
                    set(capture_next FALSE)
                endif()
            elseif(capture_next)
                if(EXISTS "${item}" AND NOT IS_DIRECTORY "${item}")
                    set(resolved "${item}")
                    break()
                endif()
                set(capture_next FALSE)
            elseif(NOT plain_candidate AND EXISTS "${item}" AND NOT IS_DIRECTORY "${item}")
                set(plain_candidate "${item}")
            endif()
        endforeach()
        if(NOT resolved AND plain_candidate)
            set(resolved "${plain_candidate}")
        endif()
    endif()
    if(NOT resolved OR NOT EXISTS "${resolved}" OR IS_DIRECTORY "${resolved}")
        message(FATAL_ERROR
            "Cannot resolve actual linked library path for native provider target ${target}")
    endif()
    get_filename_component(real_path "${resolved}" REALPATH)
    set(${out_path} "${real_path}" PARENT_SCOPE)
endfunction()

function(capsid_build_provider_record provider_key manifest_provider actual_version
        report_var primary_lib libraries_json out_json)
    set(report_path "${${report_var}}")
    if(report_path)
        if(NOT EXISTS "${report_path}" OR IS_DIRECTORY "${report_path}")
            message(FATAL_ERROR "${report_var} does not name an existing file: ${report_path}")
        endif()
    else()
        get_filename_component(lib_dir "${primary_lib}" DIRECTORY)
        get_filename_component(prefix_dir "${lib_dir}" DIRECTORY)
        set(auto_report "${prefix_dir}/share/capsid-provider-${manifest_provider}.json")
        if(EXISTS "${auto_report}" AND NOT IS_DIRECTORY "${auto_report}")
            set(report_path "${auto_report}")
        endif()
    endif()

    set(record "{}")
    string(JSON record SET "${record}" version "\"${actual_version}\"")
    if(report_path)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${report_path}"
            "${CMAKE_CURRENT_LIST_DIR}/../patches/native-providers/manifest.json")
        file(READ "${report_path}" report_json)
        file(READ "${CMAKE_CURRENT_LIST_DIR}/../patches/native-providers/manifest.json" lock_json)
        string(JSON report_schema GET "${report_json}" schema)
        string(JSON report_provider GET "${report_json}" provider)
        string(JSON report_version GET "${report_json}" version)
        string(JSON report_status GET "${report_json}" status)
        string(JSON report_upstream GET "${report_json}" upstreamArchiveSHA256)
        string(JSON report_patch GET "${report_json}" patchSHA256)
        string(JSON lock_version GET "${lock_json}" providers "${manifest_provider}" version)
        string(JSON lock_upstream GET "${lock_json}" providers "${manifest_provider}" source sha256)
        string(JSON lock_patch GET "${lock_json}" providers "${manifest_provider}" patchSHA256)
        if(NOT report_schema STREQUAL "capsid-native-provider-install-v1" OR
                NOT report_provider STREQUAL manifest_provider OR
                (NOT report_status STREQUAL "corrections-applied" AND
                 NOT report_status STREQUAL "patched-source-verified"))
            message(FATAL_ERROR
                "Invalid native provider install report for ${provider_key} "
                "(requires schema capsid-native-provider-install-v1): ${report_path}")
        endif()
        if(NOT report_version STREQUAL actual_version)
            message(FATAL_ERROR
                "Linked ${provider_key} version (${actual_version}) differs from provider report "
                "(${report_version}) in ${report_path}")
        endif()
        if(NOT report_version STREQUAL lock_version OR
                NOT report_upstream STREQUAL lock_upstream OR
                NOT report_patch STREQUAL lock_patch)
            message(FATAL_ERROR
                "Provider report ${report_path} does not match patches/native-providers/manifest.json")
        endif()
        string(JSON report_lib_count LENGTH "${report_json}" libraries)
        if(manifest_provider STREQUAL "openssl")
            set(expected_report_roles crypto ssl)
        else()
            set(expected_report_roles cares)
        endif()
        list(LENGTH expected_report_roles expected_role_count)
        if(NOT report_lib_count EQUAL expected_role_count)
            message(FATAL_ERROR
                "Provider install report ${report_path} must record ${expected_role_count} "
                "built libraries for ${provider_key}, found ${report_lib_count}")
        endif()
        set(seen_report_roles)
        math(EXPR last_report_lib "${report_lib_count} - 1")
        foreach(idx RANGE 0 ${last_report_lib})
            string(JSON r_role GET "${report_json}" libraries ${idx} role)
            string(JSON r_file GET "${report_json}" libraries ${idx} file)
            string(JSON r_sha GET "${report_json}" libraries ${idx} sha256)
            string(LENGTH "${r_sha}" r_sha_len)
            if(NOT r_role IN_LIST expected_report_roles OR r_role IN_LIST seen_report_roles OR
                    NOT r_sha_len EQUAL 64 OR NOT r_sha MATCHES "^[0-9a-f]+$")
                message(FATAL_ERROR
                    "Malformed built library entry in ${report_path} for ${provider_key}")
            endif()
            list(APPEND seen_report_roles "${r_role}")
            set(report_file_${r_role} "${r_file}")
            set(report_sha_${r_role} "${r_sha}")
        endforeach()
        string(JSON actual_lib_count LENGTH "${libraries_json}")
        math(EXPR last_actual_lib "${actual_lib_count} - 1")
        foreach(idx RANGE 0 ${last_actual_lib})
            string(JSON a_role GET "${libraries_json}" ${idx} role)
            string(JSON a_file GET "${libraries_json}" ${idx} file)
            string(JSON a_sha GET "${libraries_json}" ${idx} sha256)
            if(NOT DEFINED report_sha_${a_role} OR
                    NOT a_file STREQUAL report_file_${a_role} OR
                    NOT a_sha STREQUAL report_sha_${a_role})
                message(FATAL_ERROR
                    "Linked ${provider_key} ${a_role} library (${a_file}, sha256=${a_sha}) "
                    "differs from built provider digest "
                    "(${report_file_${a_role}}, sha256=${report_sha_${a_role}}) "
                    "recorded in ${report_path}")
            endif()
        endforeach()
        string(JSON record SET "${record}" provenance "\"patched-source\"")
        string(JSON record SET "${record}" upstreamArchiveSHA256 "\"${report_upstream}\"")
        string(JSON record SET "${record}" patchSHA256 "\"${report_patch}\"")
    else()
        string(JSON record SET "${record}" provenance "\"system\"")
    endif()
    string(JSON record SET "${record}" libraries "${libraries_json}")
    set(${out_json} "${record}" PARENT_SCOPE)
endfunction()

set(CAPSID_OPENSSL_PROVIDER_REPORT "" CACHE FILEPATH
    "Optional apply-native-provider-patches.py report JSON for the linked OpenSSL installation")
set(CAPSID_CARES_PROVIDER_REPORT "" CACHE FILEPATH
    "Optional apply-native-provider-patches.py report JSON for the linked c-ares installation")

set(CAPSID_NATIVE_PROVIDERS_OBJ "{}")

if(TARGET capsid-bytecode-compile OR TARGET capsid-host OR TARGET capsid_host_core)
    if(NOT DEFINED OPENSSL_VERSION OR NOT OPENSSL_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+")
        message(FATAL_ERROR "Cannot determine linked OpenSSL version")
    endif()
    capsid_resolve_provider_library(OpenSSL::Crypto "${OPENSSL_CRYPTO_LIBRARY}" CAPSID_CRYPTO_LIB_PATH)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CAPSID_CRYPTO_LIB_PATH}")
    if(DEFINED OPENSSL_INCLUDE_DIR AND EXISTS "${OPENSSL_INCLUDE_DIR}/openssl/opensslv.h")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${OPENSSL_INCLUDE_DIR}/openssl/opensslv.h")
    endif()
    get_filename_component(CAPSID_CRYPTO_LIB_NAME "${CAPSID_CRYPTO_LIB_PATH}" NAME)
    file(SHA256 "${CAPSID_CRYPTO_LIB_PATH}" CAPSID_CRYPTO_LIB_SHA256)
    string(JSON CAPSID_CRYPTO_ENTRY SET "{}" role "\"crypto\"")
    string(JSON CAPSID_CRYPTO_ENTRY SET "${CAPSID_CRYPTO_ENTRY}" file "\"${CAPSID_CRYPTO_LIB_NAME}\"")
    string(JSON CAPSID_CRYPTO_ENTRY SET "${CAPSID_CRYPTO_ENTRY}" sha256 "\"${CAPSID_CRYPTO_LIB_SHA256}\"")
    set(CAPSID_OPENSSL_LIBS "${CAPSID_CRYPTO_ENTRY}")

    if(TARGET capsid-host AND TARGET OpenSSL::SSL)
        capsid_resolve_provider_library(OpenSSL::SSL "${OPENSSL_SSL_LIBRARY}" CAPSID_SSL_LIB_PATH)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CAPSID_SSL_LIB_PATH}")
        get_filename_component(CAPSID_SSL_LIB_NAME "${CAPSID_SSL_LIB_PATH}" NAME)
        file(SHA256 "${CAPSID_SSL_LIB_PATH}" CAPSID_SSL_LIB_SHA256)
        string(JSON CAPSID_SSL_ENTRY SET "{}" role "\"ssl\"")
        string(JSON CAPSID_SSL_ENTRY SET "${CAPSID_SSL_ENTRY}" file "\"${CAPSID_SSL_LIB_NAME}\"")
        string(JSON CAPSID_SSL_ENTRY SET "${CAPSID_SSL_ENTRY}" sha256 "\"${CAPSID_SSL_LIB_SHA256}\"")
        string(APPEND CAPSID_OPENSSL_LIBS ",${CAPSID_SSL_ENTRY}")
    endif()

    capsid_build_provider_record("openssl" "openssl" "${OPENSSL_VERSION}"
        CAPSID_OPENSSL_PROVIDER_REPORT "${CAPSID_CRYPTO_LIB_PATH}"
        "[${CAPSID_OPENSSL_LIBS}]" CAPSID_OPENSSL_PROVIDER_JSON)
    string(JSON CAPSID_NATIVE_PROVIDERS_OBJ SET "${CAPSID_NATIVE_PROVIDERS_OBJ}"
        "openssl" "${CAPSID_OPENSSL_PROVIDER_JSON}")
endif()

if(TARGET capsid-host AND CAPSID_CARES_TARGET)
    if(NOT EXISTS "${CAPSID_CARES_PROVIDER_DIR}/ares_version.h")
        message(FATAL_ERROR
            "Cannot locate linked c-ares header: ${CAPSID_CARES_PROVIDER_DIR}/ares_version.h")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CAPSID_CARES_PROVIDER_DIR}/ares_version.h")
    file(STRINGS "${CAPSID_CARES_PROVIDER_DIR}/ares_version.h" CAPSID_CARES_VER_LINE
        REGEX "^#define ARES_VERSION_STR ")
    string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" CAPSID_CARES_ACTUAL_VERSION
        "${CAPSID_CARES_VER_LINE}")
    if(NOT CAPSID_CARES_ACTUAL_VERSION)
        message(FATAL_ERROR
            "Cannot parse ARES_VERSION_STR from ${CAPSID_CARES_PROVIDER_DIR}/ares_version.h")
    endif()
    capsid_resolve_provider_library("${CAPSID_CARES_TARGET}" "${CAPSID_CARES_LIBRARY}"
        CAPSID_CARES_LIB_PATH)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CAPSID_CARES_LIB_PATH}")
    get_filename_component(CAPSID_CARES_LIB_NAME "${CAPSID_CARES_LIB_PATH}" NAME)
    file(SHA256 "${CAPSID_CARES_LIB_PATH}" CAPSID_CARES_LIB_SHA256)
    string(JSON CAPSID_CARES_ENTRY SET "{}" role "\"cares\"")
    string(JSON CAPSID_CARES_ENTRY SET "${CAPSID_CARES_ENTRY}" file "\"${CAPSID_CARES_LIB_NAME}\"")
    string(JSON CAPSID_CARES_ENTRY SET "${CAPSID_CARES_ENTRY}" sha256 "\"${CAPSID_CARES_LIB_SHA256}\"")

    capsid_build_provider_record("c-ares" "cares" "${CAPSID_CARES_ACTUAL_VERSION}"
        CAPSID_CARES_PROVIDER_REPORT "${CAPSID_CARES_LIB_PATH}"
        "[${CAPSID_CARES_ENTRY}]" CAPSID_CARES_PROVIDER_JSON)
    string(JSON CAPSID_NATIVE_PROVIDERS_OBJ SET "${CAPSID_NATIVE_PROVIDERS_OBJ}"
        "c-ares" "${CAPSID_CARES_PROVIDER_JSON}")
endif()

if(WIN32 AND TARGET capsid-worker)
    set(CAPSID_WINICONV_DIR "${CMAKE_CURRENT_LIST_DIR}/../vendor/win-iconv")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CAPSID_WINICONV_DIR}/VENDOR.txt"
        "${CAPSID_WINICONV_DIR}/iconv.h"
        "${CAPSID_WINICONV_DIR}/readme.txt"
        "${CAPSID_WINICONV_DIR}/win_iconv.c")
    file(READ "${CAPSID_WINICONV_DIR}/VENDOR.txt" CAPSID_WINICONV_VENDOR)
    string(REGEX MATCH "Locked tag:[ \t]+(v([0-9]+\\.[0-9]+\\.[0-9]+))" CAPSID_WINICONV_TAG_MATCH
        "${CAPSID_WINICONV_VENDOR}")
    if(NOT CAPSID_WINICONV_TAG_MATCH)
        message(FATAL_ERROR "Cannot parse locked tag from vendor/win-iconv/VENDOR.txt")
    endif()
    set(CAPSID_WINICONV_TAG "${CMAKE_MATCH_1}")
    set(CAPSID_WINICONV_VERSION "${CMAKE_MATCH_2}")
    string(REGEX MATCH "Locked commit:[ \t]+([0-9a-f]+)" CAPSID_WINICONV_COMMIT_MATCH
        "${CAPSID_WINICONV_VENDOR}")
    set(CAPSID_WINICONV_COMMIT "${CMAKE_MATCH_1}")
    string(LENGTH "${CAPSID_WINICONV_COMMIT}" CAPSID_WINICONV_COMMIT_LEN)
    if(NOT CAPSID_WINICONV_COMMIT_MATCH OR NOT CAPSID_WINICONV_COMMIT_LEN EQUAL 40)
        message(FATAL_ERROR "Cannot parse 40-hex locked commit from vendor/win-iconv/VENDOR.txt")
    endif()
    set(CAPSID_WINICONV_FILES_JSON "")
    foreach(CAPSID_WINICONV_FILE IN ITEMS iconv.h readme.txt win_iconv.c)
        if(NOT EXISTS "${CAPSID_WINICONV_DIR}/${CAPSID_WINICONV_FILE}")
            message(FATAL_ERROR "Missing vendored win-iconv file: ${CAPSID_WINICONV_FILE}")
        endif()
        file(SHA256 "${CAPSID_WINICONV_DIR}/${CAPSID_WINICONV_FILE}" CAPSID_WINICONV_FILE_SHA)
        string(JSON CAPSID_WINICONV_FILE_ENTRY SET "{}" file "\"${CAPSID_WINICONV_FILE}\"")
        string(JSON CAPSID_WINICONV_FILE_ENTRY SET "${CAPSID_WINICONV_FILE_ENTRY}"
            sha256 "\"${CAPSID_WINICONV_FILE_SHA}\"")
        if(CAPSID_WINICONV_FILES_JSON)
            string(APPEND CAPSID_WINICONV_FILES_JSON ",${CAPSID_WINICONV_FILE_ENTRY}")
        else()
            set(CAPSID_WINICONV_FILES_JSON "${CAPSID_WINICONV_FILE_ENTRY}")
        endif()
    endforeach()
    string(JSON CAPSID_WINICONV_JSON SET "{}" version "\"${CAPSID_WINICONV_VERSION}\"")
    string(JSON CAPSID_WINICONV_JSON SET "${CAPSID_WINICONV_JSON}" provenance "\"vendored\"")
    string(JSON CAPSID_WINICONV_JSON SET "${CAPSID_WINICONV_JSON}" tag "\"${CAPSID_WINICONV_TAG}\"")
    string(JSON CAPSID_WINICONV_JSON SET "${CAPSID_WINICONV_JSON}"
        vendorCommit "\"${CAPSID_WINICONV_COMMIT}\"")
    string(JSON CAPSID_WINICONV_JSON SET "${CAPSID_WINICONV_JSON}"
        files "[${CAPSID_WINICONV_FILES_JSON}]")
    string(JSON CAPSID_NATIVE_PROVIDERS_OBJ SET "${CAPSID_NATIVE_PROVIDERS_OBJ}"
        "win-iconv" "${CAPSID_WINICONV_JSON}")
endif()

string(JSON CAPSID_NATIVE_PROVIDERS_DOC SET "{}"
    schema "\"capsid-native-providers-v1\"")
string(JSON CAPSID_NATIVE_PROVIDERS_DOC SET "${CAPSID_NATIVE_PROVIDERS_DOC}"
    providers "${CAPSID_NATIVE_PROVIDERS_OBJ}")
file(WRITE "${CAPSID_GENERATED_DIR}/native-providers.json" "${CAPSID_NATIVE_PROVIDERS_DOC}\n")
install(FILES "${CAPSID_GENERATED_DIR}/native-providers.json" DESTINATION share/capsid)
