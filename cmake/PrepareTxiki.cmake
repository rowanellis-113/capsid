if(NOT DEFINED CAPSID_VENDOR_SOURCE OR NOT DEFINED CAPSID_VENDOR_OVERLAY)
    message(FATAL_ERROR "CAPSID_VENDOR_SOURCE and CAPSID_VENDOR_OVERLAY are required")
endif()
if(NOT DEFINED CAPSID_QUICKJS_TURBO_SOURCE)
    get_filename_component(
        CAPSID_QUICKJS_TURBO_SOURCE
        "${CMAKE_CURRENT_LIST_DIR}/../vendor/quickjs-turbo"
        ABSOLUTE
    )
endif()
if(NOT EXISTS "${CAPSID_QUICKJS_TURBO_SOURCE}/vm/CMakeLists.txt")
    message(FATAL_ERROR
        "CAPSID_QUICKJS_TURBO_SOURCE is missing vm/CMakeLists.txt: ${CAPSID_QUICKJS_TURBO_SOURCE}")
endif()

file(REMOVE_RECURSE "${CAPSID_VENDOR_OVERLAY}")
file(MAKE_DIRECTORY "${CAPSID_VENDOR_OVERLAY}")
file(COPY
    "${CAPSID_VENDOR_SOURCE}/CMakeLists.txt"
    "${CAPSID_VENDOR_SOURCE}/LICENSE"
    DESTINATION "${CAPSID_VENDOR_OVERLAY}"
)
file(COPY "${CAPSID_VENDOR_SOURCE}/src" DESTINATION "${CAPSID_VENDOR_OVERLAY}")
file(COPY "${CAPSID_VENDOR_SOURCE}/tests/fixtures" DESTINATION "${CAPSID_VENDOR_OVERLAY}/tests")
# Dependencies are mostly immutable and can stay symlinked. libwebsockets,
# WAMR, quickjs, mbedtls, miniz, and sqlite3 are patched by the restricted runtime overlay,
# however, so they need copy-on-write storage. Patching through a symlink
# would either fail or silently dirty the vendor submodule.
file(MAKE_DIRECTORY "${CAPSID_VENDOR_OVERLAY}/deps")
file(GLOB CAPSID_VENDOR_DEPS
    RELATIVE "${CAPSID_VENDOR_SOURCE}/deps"
    "${CAPSID_VENDOR_SOURCE}/deps/*")
foreach(CAPSID_VENDOR_DEP IN LISTS CAPSID_VENDOR_DEPS)
    if(NOT CAPSID_VENDOR_DEP STREQUAL "libwebsockets"
       AND NOT CAPSID_VENDOR_DEP STREQUAL "wamr"
       AND NOT CAPSID_VENDOR_DEP STREQUAL "quickjs"
       AND NOT CAPSID_VENDOR_DEP STREQUAL "mbedtls"
       AND NOT CAPSID_VENDOR_DEP STREQUAL "miniz"
       AND NOT CAPSID_VENDOR_DEP STREQUAL "sqlite3")
        if(WIN32)
            # Windows without Developer Mode cannot create symlinks, and
            # CMake's COPY_ON_ERROR fallback does not populate directories;
            # copy the dependency tree outright (content-identical, and the
            # overlay key hashes files, not link topology).
            file(COPY
                "${CAPSID_VENDOR_SOURCE}/deps/${CAPSID_VENDOR_DEP}"
                DESTINATION "${CAPSID_VENDOR_OVERLAY}/deps"
            )
        else()
            file(CREATE_LINK
                "${CAPSID_VENDOR_SOURCE}/deps/${CAPSID_VENDOR_DEP}"
                "${CAPSID_VENDOR_OVERLAY}/deps/${CAPSID_VENDOR_DEP}"
                SYMBOLIC
            )
        endif()
    endif()
endforeach()

# WAMR, quickjs, mbedtls, miniz, and sqlite3 are copied as a unit because patches may span
# their loaders, runtimes, and public headers over time. Keeping the whole
# dependency private to the overlay also makes vendor-clean checks
# unambiguous.
file(COPY
    "${CAPSID_VENDOR_SOURCE}/deps/wamr"
    "${CAPSID_VENDOR_SOURCE}/deps/mbedtls"
    "${CAPSID_VENDOR_SOURCE}/deps/miniz"
    "${CAPSID_VENDOR_SOURCE}/deps/sqlite3"
    DESTINATION "${CAPSID_VENDOR_OVERLAY}/deps"
)
# Use the core and VM from the same Turbo tag. The QuickJS checkout nested in
# txiki.js targets a different upstream revision.
file(GLOB CAPSID_QUICKJS_CORE LIST_DIRECTORIES FALSE
    "${CAPSID_QUICKJS_TURBO_SOURCE}/*.c"
    "${CAPSID_QUICKJS_TURBO_SOURCE}/*.h")
file(COPY
    ${CAPSID_QUICKJS_CORE}
    "${CAPSID_QUICKJS_TURBO_SOURCE}/vm"
    DESTINATION "${CAPSID_VENDOR_OVERLAY}/deps/quickjs"
)

set(CAPSID_LWS_SOURCE "${CAPSID_VENDOR_SOURCE}/deps/libwebsockets")
set(CAPSID_LWS_OVERLAY "${CAPSID_VENDOR_OVERLAY}/deps/libwebsockets")
file(MAKE_DIRECTORY "${CAPSID_LWS_OVERLAY}")
file(GLOB CAPSID_LWS_ENTRIES
    RELATIVE "${CAPSID_LWS_SOURCE}"
    "${CAPSID_LWS_SOURCE}/*")
foreach(CAPSID_LWS_ENTRY IN LISTS CAPSID_LWS_ENTRIES)
    # CMakeLists.txt is also copied: 0011-lws-cpack-top-level.patch gates
    # libwebsockets' include(CPack) on top-level-ness, and a subproject
    # CPack would silently take over the parent `package` target (remediation
    # spec §12.1). Patching through a symlink would dirty the vendor
    # submodule, so the build file must be copy-on-write like include/ and
    # lib/.
    if(CAPSID_LWS_ENTRY STREQUAL "include" OR
       CAPSID_LWS_ENTRY STREQUAL "lib" OR
       CAPSID_LWS_ENTRY STREQUAL "CMakeLists.txt")
        file(COPY
            "${CAPSID_LWS_SOURCE}/${CAPSID_LWS_ENTRY}"
            DESTINATION "${CAPSID_LWS_OVERLAY}"
        )
    elseif(WIN32)
        # See the dependency loop above: no Developer Mode -> no symlinks,
        # and COPY_ON_ERROR does not populate directories, so copy.
        file(COPY
            "${CAPSID_LWS_SOURCE}/${CAPSID_LWS_ENTRY}"
            DESTINATION "${CAPSID_LWS_OVERLAY}"
        )
    else()
        file(CREATE_LINK
            "${CAPSID_LWS_SOURCE}/${CAPSID_LWS_ENTRY}"
            "${CAPSID_LWS_OVERLAY}/${CAPSID_LWS_ENTRY}"
            SYMBOLIC
        )
    endif()
endforeach()

# The patch stack is applied with git apply rather than PATH's patch:
# patch binaries differ per machine (GNU patch from git-bash, Strawberry
# Perl's patch — which asserts on mixed line endings), while git is
# already a hard build requirement. --ignore-whitespace lets the context
# match across CRLF/LF checkout conventions.
find_program(CAPSID_GIT_EXECUTABLE git REQUIRED)
# An empty repository inside the overlay stops `git apply` from
# discovering the parent Capsid repository (the build tree lives inside
# it), whose root re-roots the patch paths and silently skips hunks.
execute_process(
    COMMAND "${CAPSID_GIT_EXECUTABLE}" init -q
    WORKING_DIRECTORY "${CAPSID_VENDOR_OVERLAY}"
    RESULT_VARIABLE CAPSID_GIT_INIT_RESULT)
if(NOT CAPSID_GIT_INIT_RESULT EQUAL 0)
    message(FATAL_ERROR "Could not initialize the overlay repository")
endif()

# Stage 1: apply upstream txiki.js carried patches into the private copy-on-write
# mbedtls and libwebsockets trees. Restricted builds skip txiki's in-tree
# tjs_apply_patches() so vendor/txiki.js remains pristine on disk.
file(GLOB CAPSID_UPSTREAM_MBEDTLS_PATCHES
    "${CAPSID_VENDOR_SOURCE}/patches/mbedtls-*.patch")
list(SORT CAPSID_UPSTREAM_MBEDTLS_PATCHES)
foreach(CAPSID_PATCH IN LISTS CAPSID_UPSTREAM_MBEDTLS_PATCHES)
    execute_process(
        COMMAND "${CAPSID_GIT_EXECUTABLE}"
            apply -p1 --directory=deps/mbedtls --ignore-whitespace "${CAPSID_PATCH}"
        WORKING_DIRECTORY "${CAPSID_VENDOR_OVERLAY}"
        RESULT_VARIABLE CAPSID_PATCH_RESULT
        OUTPUT_VARIABLE CAPSID_PATCH_OUTPUT
        ERROR_VARIABLE CAPSID_PATCH_ERROR
    )
    if(NOT CAPSID_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply upstream mbedtls patch ${CAPSID_PATCH}\n${CAPSID_PATCH_OUTPUT}\n${CAPSID_PATCH_ERROR}")
    endif()
endforeach()

file(GLOB CAPSID_UPSTREAM_LWS_PATCHES
    "${CAPSID_VENDOR_SOURCE}/patches/lws-*.patch")
list(SORT CAPSID_UPSTREAM_LWS_PATCHES)
foreach(CAPSID_PATCH IN LISTS CAPSID_UPSTREAM_LWS_PATCHES)
    execute_process(
        COMMAND "${CAPSID_GIT_EXECUTABLE}"
            apply -p1 --directory=deps/libwebsockets --ignore-whitespace "${CAPSID_PATCH}"
        WORKING_DIRECTORY "${CAPSID_VENDOR_OVERLAY}"
        RESULT_VARIABLE CAPSID_PATCH_RESULT
        OUTPUT_VARIABLE CAPSID_PATCH_OUTPUT
        ERROR_VARIABLE CAPSID_PATCH_ERROR
    )
    if(NOT CAPSID_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply upstream lws patch ${CAPSID_PATCH}\n${CAPSID_PATCH_OUTPUT}\n${CAPSID_PATCH_ERROR}")
    endif()
endforeach()

# Stage 2: apply Capsid's audited overlay patch stack in order.
file(GLOB CAPSID_PATCHES "${CMAKE_CURRENT_LIST_DIR}/../patches/txiki/*.patch")
list(SORT CAPSID_PATCHES)
foreach(CAPSID_PATCH IN LISTS CAPSID_PATCHES)
    # WORKING_DIRECTORY alone (no `git -C`): mingw git mis-resolves
    # drive-lettered -C paths and then fails deps-relative hunks with
    # "No such file or directory".
    execute_process(
        COMMAND "${CAPSID_GIT_EXECUTABLE}"
            apply -p1 --ignore-whitespace "${CAPSID_PATCH}"
        WORKING_DIRECTORY "${CAPSID_VENDOR_OVERLAY}"
        RESULT_VARIABLE CAPSID_PATCH_RESULT
        OUTPUT_VARIABLE CAPSID_PATCH_OUTPUT
        ERROR_VARIABLE CAPSID_PATCH_ERROR
    )
    if(NOT CAPSID_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply ${CAPSID_PATCH}\n${CAPSID_PATCH_OUTPUT}\n${CAPSID_PATCH_ERROR}")
    endif()
endforeach()
