if(NOT DEFINED WORKERLET_VENDOR_SOURCE OR NOT DEFINED WORKERLET_VENDOR_OVERLAY)
    message(FATAL_ERROR "WORKERLET_VENDOR_SOURCE and WORKERLET_VENDOR_OVERLAY are required")
endif()
if(NOT DEFINED WORKERLET_QUICKJS_TURBO_SOURCE)
    get_filename_component(
        WORKERLET_QUICKJS_TURBO_SOURCE
        "${CMAKE_CURRENT_LIST_DIR}/../vendor/quickjs-turbo"
        ABSOLUTE
    )
endif()
if(NOT EXISTS "${WORKERLET_QUICKJS_TURBO_SOURCE}/vm/CMakeLists.txt")
    message(FATAL_ERROR
        "WORKERLET_QUICKJS_TURBO_SOURCE is missing vm/CMakeLists.txt: ${WORKERLET_QUICKJS_TURBO_SOURCE}")
endif()

file(REMOVE_RECURSE "${WORKERLET_VENDOR_OVERLAY}")
file(MAKE_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}")
file(COPY
    "${WORKERLET_VENDOR_SOURCE}/CMakeLists.txt"
    "${WORKERLET_VENDOR_SOURCE}/LICENSE"
    DESTINATION "${WORKERLET_VENDOR_OVERLAY}"
)
file(COPY "${WORKERLET_VENDOR_SOURCE}/src" DESTINATION "${WORKERLET_VENDOR_OVERLAY}")
file(COPY "${WORKERLET_VENDOR_SOURCE}/tests/fixtures" DESTINATION "${WORKERLET_VENDOR_OVERLAY}/tests")
# Dependencies are mostly immutable and can stay symlinked. libwebsockets,
# WAMR, quickjs, mbedtls, miniz, and sqlite3 are patched by the restricted runtime overlay,
# however, so they need copy-on-write storage. Patching through a symlink
# would either fail or silently dirty the vendor submodule.
file(MAKE_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}/deps")
file(GLOB WORKERLET_VENDOR_DEPS
    RELATIVE "${WORKERLET_VENDOR_SOURCE}/deps"
    "${WORKERLET_VENDOR_SOURCE}/deps/*")
foreach(WORKERLET_VENDOR_DEP IN LISTS WORKERLET_VENDOR_DEPS)
    if(NOT WORKERLET_VENDOR_DEP STREQUAL "libwebsockets"
       AND NOT WORKERLET_VENDOR_DEP STREQUAL "wamr"
       AND NOT WORKERLET_VENDOR_DEP STREQUAL "quickjs"
       AND NOT WORKERLET_VENDOR_DEP STREQUAL "mbedtls"
       AND NOT WORKERLET_VENDOR_DEP STREQUAL "miniz"
       AND NOT WORKERLET_VENDOR_DEP STREQUAL "sqlite3")
        if(WIN32)
            # Windows without Developer Mode cannot create symlinks, and
            # CMake's COPY_ON_ERROR fallback does not populate directories;
            # copy the dependency tree outright (content-identical, and the
            # overlay key hashes files, not link topology).
            file(COPY
                "${WORKERLET_VENDOR_SOURCE}/deps/${WORKERLET_VENDOR_DEP}"
                DESTINATION "${WORKERLET_VENDOR_OVERLAY}/deps"
            )
        else()
            file(CREATE_LINK
                "${WORKERLET_VENDOR_SOURCE}/deps/${WORKERLET_VENDOR_DEP}"
                "${WORKERLET_VENDOR_OVERLAY}/deps/${WORKERLET_VENDOR_DEP}"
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
    "${WORKERLET_VENDOR_SOURCE}/deps/wamr"
    "${WORKERLET_VENDOR_SOURCE}/deps/mbedtls"
    "${WORKERLET_VENDOR_SOURCE}/deps/miniz"
    "${WORKERLET_VENDOR_SOURCE}/deps/sqlite3"
    DESTINATION "${WORKERLET_VENDOR_OVERLAY}/deps"
)
# Use the core and VM from the same Turbo tag. The QuickJS checkout nested in
# txiki.js targets a different upstream revision.
file(GLOB WORKERLET_QUICKJS_CORE LIST_DIRECTORIES FALSE
    "${WORKERLET_QUICKJS_TURBO_SOURCE}/*.c"
    "${WORKERLET_QUICKJS_TURBO_SOURCE}/*.h")
file(COPY
    ${WORKERLET_QUICKJS_CORE}
    "${WORKERLET_QUICKJS_TURBO_SOURCE}/vm"
    DESTINATION "${WORKERLET_VENDOR_OVERLAY}/deps/quickjs"
)

set(WORKERLET_LWS_SOURCE "${WORKERLET_VENDOR_SOURCE}/deps/libwebsockets")
set(WORKERLET_LWS_OVERLAY "${WORKERLET_VENDOR_OVERLAY}/deps/libwebsockets")
file(MAKE_DIRECTORY "${WORKERLET_LWS_OVERLAY}")
file(GLOB WORKERLET_LWS_ENTRIES
    RELATIVE "${WORKERLET_LWS_SOURCE}"
    "${WORKERLET_LWS_SOURCE}/*")
foreach(WORKERLET_LWS_ENTRY IN LISTS WORKERLET_LWS_ENTRIES)
    # CMakeLists.txt is also copied: 0011-lws-cpack-top-level.patch gates
    # libwebsockets' include(CPack) on top-level-ness, and a subproject
    # CPack would silently take over the parent `package` target (remediation
    # spec §12.1). Patching through a symlink would dirty the vendor
    # submodule, so the build file must be copy-on-write like include/ and
    # lib/.
    if(WORKERLET_LWS_ENTRY STREQUAL "include" OR
       WORKERLET_LWS_ENTRY STREQUAL "lib" OR
       WORKERLET_LWS_ENTRY STREQUAL "CMakeLists.txt")
        file(COPY
            "${WORKERLET_LWS_SOURCE}/${WORKERLET_LWS_ENTRY}"
            DESTINATION "${WORKERLET_LWS_OVERLAY}"
        )
    elseif(WIN32)
        # See the dependency loop above: no Developer Mode -> no symlinks,
        # and COPY_ON_ERROR does not populate directories, so copy.
        file(COPY
            "${WORKERLET_LWS_SOURCE}/${WORKERLET_LWS_ENTRY}"
            DESTINATION "${WORKERLET_LWS_OVERLAY}"
        )
    else()
        file(CREATE_LINK
            "${WORKERLET_LWS_SOURCE}/${WORKERLET_LWS_ENTRY}"
            "${WORKERLET_LWS_OVERLAY}/${WORKERLET_LWS_ENTRY}"
            SYMBOLIC
        )
    endif()
endforeach()

# The patch stack is applied with git apply rather than PATH's patch:
# patch binaries differ per machine (GNU patch from git-bash, Strawberry
# Perl's patch — which asserts on mixed line endings), while git is
# already a hard build requirement. --ignore-whitespace lets the context
# match across CRLF/LF checkout conventions.
find_program(WORKERLET_GIT_EXECUTABLE git REQUIRED)
# An empty repository inside the overlay stops `git apply` from
# discovering the parent workerlet repository (the build tree lives inside
# it), whose root re-roots the patch paths and silently skips hunks.
execute_process(
    COMMAND "${WORKERLET_GIT_EXECUTABLE}" init -q
    WORKING_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}"
    RESULT_VARIABLE WORKERLET_GIT_INIT_RESULT)
if(NOT WORKERLET_GIT_INIT_RESULT EQUAL 0)
    message(FATAL_ERROR "Could not initialize the overlay repository")
endif()

# Stage 1: apply upstream txiki.js carried patches into the private copy-on-write
# mbedtls and libwebsockets trees. Restricted builds skip txiki's in-tree
# tjs_apply_patches() so vendor/txiki.js remains pristine on disk.
file(GLOB WORKERLET_UPSTREAM_MBEDTLS_PATCHES
    "${WORKERLET_VENDOR_SOURCE}/patches/mbedtls-*.patch")
list(SORT WORKERLET_UPSTREAM_MBEDTLS_PATCHES)
foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_MBEDTLS_PATCHES)
    execute_process(
        COMMAND "${WORKERLET_GIT_EXECUTABLE}"
            apply -p1 --directory=deps/mbedtls --ignore-whitespace "${WORKERLET_PATCH}"
        WORKING_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}"
        RESULT_VARIABLE WORKERLET_PATCH_RESULT
        OUTPUT_VARIABLE WORKERLET_PATCH_OUTPUT
        ERROR_VARIABLE WORKERLET_PATCH_ERROR
    )
    if(NOT WORKERLET_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply upstream mbedtls patch ${WORKERLET_PATCH}\n${WORKERLET_PATCH_OUTPUT}\n${WORKERLET_PATCH_ERROR}")
    endif()
endforeach()

file(GLOB WORKERLET_UPSTREAM_LWS_PATCHES
    "${WORKERLET_VENDOR_SOURCE}/patches/lws-*.patch")
list(SORT WORKERLET_UPSTREAM_LWS_PATCHES)
foreach(WORKERLET_PATCH IN LISTS WORKERLET_UPSTREAM_LWS_PATCHES)
    execute_process(
        COMMAND "${WORKERLET_GIT_EXECUTABLE}"
            apply -p1 --directory=deps/libwebsockets --ignore-whitespace "${WORKERLET_PATCH}"
        WORKING_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}"
        RESULT_VARIABLE WORKERLET_PATCH_RESULT
        OUTPUT_VARIABLE WORKERLET_PATCH_OUTPUT
        ERROR_VARIABLE WORKERLET_PATCH_ERROR
    )
    if(NOT WORKERLET_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply upstream lws patch ${WORKERLET_PATCH}\n${WORKERLET_PATCH_OUTPUT}\n${WORKERLET_PATCH_ERROR}")
    endif()
endforeach()

# Stage 2: apply workerlet's audited overlay patch stack in order.
file(GLOB WORKERLET_PATCHES "${CMAKE_CURRENT_LIST_DIR}/../patches/txiki/*.patch")
list(SORT WORKERLET_PATCHES)
foreach(WORKERLET_PATCH IN LISTS WORKERLET_PATCHES)
    # WORKING_DIRECTORY alone (no `git -C`): mingw git mis-resolves
    # drive-lettered -C paths and then fails deps-relative hunks with
    # "No such file or directory".
    execute_process(
        COMMAND "${WORKERLET_GIT_EXECUTABLE}"
            apply -p1 --ignore-whitespace "${WORKERLET_PATCH}"
        WORKING_DIRECTORY "${WORKERLET_VENDOR_OVERLAY}"
        RESULT_VARIABLE WORKERLET_PATCH_RESULT
        OUTPUT_VARIABLE WORKERLET_PATCH_OUTPUT
        ERROR_VARIABLE WORKERLET_PATCH_ERROR
    )
    if(NOT WORKERLET_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Failed to apply ${WORKERLET_PATCH}\n${WORKERLET_PATCH_OUTPUT}\n${WORKERLET_PATCH_ERROR}")
    endif()
endforeach()
