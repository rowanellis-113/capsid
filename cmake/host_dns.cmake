# System c-ares only, like Boost/OpenSSL: no configure-time downloads.
# 1.27 is available in Ubuntu 24.04. Do not silently fall back to the
# blocking system resolver: that would restore unbounded DNS shutdown.
find_package(c-ares 1.27 CONFIG QUIET)
if(TARGET c-ares::cares_static)
    set(WORKERLET_CARES_TARGET c-ares::cares_static)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND
   CMAKE_EXE_LINKER_FLAGS MATCHES "(^| )-static( |$)")
    find_path(WORKERLET_CARES_INCLUDE_DIR NAMES ares.h REQUIRED)
    find_library(WORKERLET_CARES_LIBRARY NAMES libcares.a libcares_static.a REQUIRED)
    set(WORKERLET_CARES_USE_MANUAL ON)
elseif(TARGET c-ares::cares)
    set(WORKERLET_CARES_TARGET c-ares::cares)
else()
    find_path(WORKERLET_CARES_INCLUDE_DIR NAMES ares.h REQUIRED)
    find_library(WORKERLET_CARES_LIBRARY NAMES cares cares_static REQUIRED)
    set(WORKERLET_CARES_USE_MANUAL ON)
endif()
if(WORKERLET_CARES_USE_MANUAL)
    file(STRINGS "${WORKERLET_CARES_INCLUDE_DIR}/ares_version.h"
        WORKERLET_CARES_VERSION_LINE REGEX "^#define ARES_VERSION_STR ")
    string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+"
        WORKERLET_CARES_VERSION "${WORKERLET_CARES_VERSION_LINE}")
    if(NOT WORKERLET_CARES_VERSION OR WORKERLET_CARES_VERSION VERSION_LESS 1.27)
        message(FATAL_ERROR
            "Host networking requires system c-ares >= 1.27 (found '${WORKERLET_CARES_VERSION}'). "
            "Ubuntu 20.04 ships 1.15 and Ubuntu 22.04 ships 1.18; run "
            "'tools/bootstrap-linux-deps.sh --prefix \"$HOME/.local/workerlet-deps\"' and pass "
            "-DCMAKE_PREFIX_PATH=\"$HOME/.local/workerlet-deps\". See docs/guides/build-from-source.md.")
    endif()
    add_library(workerlet_cares UNKNOWN IMPORTED)
    set_target_properties(workerlet_cares PROPERTIES
        IMPORTED_LOCATION "${WORKERLET_CARES_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${WORKERLET_CARES_INCLUDE_DIR}")
    set(WORKERLET_CARES_TARGET workerlet_cares)
endif()
target_link_libraries(workerlet_host_core PRIVATE ${WORKERLET_CARES_TARGET})
get_target_property(WORKERLET_CARES_PROVIDER_INCLUDES ${WORKERLET_CARES_TARGET}
    INTERFACE_INCLUDE_DIRECTORIES)
if(NOT WORKERLET_CARES_PROVIDER_INCLUDES)
    set(WORKERLET_CARES_PROVIDER_INCLUDES "${c-ares_INCLUDE_DIR}")
endif()
# Another dependency (e.g. Boost in a conda prefix) can put a different
# ares.h ahead of implicit /usr/include. Bind the private wrapper to this
# provider's header, whose quoted sibling includes also stay in its prefix.
unset(WORKERLET_CARES_PROVIDER_DIR CACHE)
find_path(WORKERLET_CARES_PROVIDER_DIR NAMES ares.h
    PATHS ${WORKERLET_CARES_PROVIDER_INCLUDES} NO_DEFAULT_PATH REQUIRED)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/host_dns_provider.h.in"
    "${WORKERLET_GENERATED_DIR}/host_dns_provider.h" @ONLY)
target_include_directories(workerlet_host_core PRIVATE "${WORKERLET_GENERATED_DIR}")
target_sources(workerlet_host_core PRIVATE src/host/async_resolver.cc)
