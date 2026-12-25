# First-party workerlet Host targets. Only active with WORKERLET_BUILD_HOST=ON.
#
# workerlet_host_core is a C++20 internal library. Both workerlet_host_core and
# workerlet_jansson link workerlet_sanitizers, the same way workerlet_runtime does:
# for static libraries the sanitizer flags must be applied at compile time
# to the library objects themselves, not only to test executables, or the
# sanitizer coverage of the parsing core is fake (see
# cmake/TestHostSanitizerInstrumentation.cmake). Hosted TSan runs in
# .github/workflows/testing-validity.yml.

if(WORKERLET_BUILD_HOST)
    # OpenSSL 3.5 LTS is the Host's digest/signature provider. On Apple
    # machines the Homebrew keg may live outside CMake's default search
    # paths; hint it before find_package.
    if(APPLE)
        if(EXISTS "/usr/local/opt/openssl@3.5")
            list(APPEND CMAKE_PREFIX_PATH "/usr/local/opt/openssl@3.5")
        elseif(EXISTS "/opt/homebrew/opt/openssl@3.5")
            list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew/opt/openssl@3.5")
        endif()
    endif()
    find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)

    if(NOT TARGET workerlet_jansson)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/vendor/jansson")
    endif()

    add_library(workerlet_host_core STATIC
        src/host/net_target.cc
        src/host/active_state.cc
        src/host/artifact_safe_read.cc
        src/host/binding_compile.cc
        src/host/binding_registry.cc
        src/host/bytecode_attestation.cc
        src/host/config.cc
        src/host/channel_ledger.cc
        src/host/eviction_coordinator.cc
        src/host/generation_identity.cc
        src/host/generation_pool.cc
        src/host/host_config_model.cc
        src/host/inspector_service.cc
        src/host/ipc_metrics.cc
        src/host/json_codec.cc
        src/host/listener_cors.cc
        src/host/local_bytecode_cache.cc
        src/host/memory_sampler.cc
        src/host/metrics.cc
        src/host/parent_stop_monitor.cc
        src/host/policy_compiler.cc
        src/host/process_snapshot.cc
        src/host/request_normalization.cc
        src/host/safe_fd_read.cc
        src/host/secret_snapshot.cc
        src/host/structured_log.cc
        src/host/trusted_key_store.cc
        src/host/units.cc
        src/host/ws_codec.cc
        src/host/ws_stream.cc
        src/host/worker_capacity_ledger.cc
        src/host/worker_cgroup.cc
        src/host/worker_event_source.cc
        src/host/worker_executor.cc
        src/host/worker_recovery.cc
        src/host/worker_supervisor.cc
    )
    if(NOT WIN32)
        # The managed coordinator is POSIX-only (dirfd-relative openat/
        # mkdirat state walks, uid-based verification, UDS admin plane);
        # Windows builds ship the local dev Host (LocalDevHost) only
        # (see docs/guides/build-on-windows.md).
        target_sources(workerlet_host_core PRIVATE
            src/host/admin_api.cc
            src/host/managed_admin_backend.cc
            src/host/managed_host.cc
            src/host/managed_registry.cc
            src/host/quarantine_dispatcher.cc
            src/host/secret_file_provider.cc
        )
    endif()
    # managed_host.cc and the Admin adapters call the worker API; the
    # dependency is PUBLIC so every consumer of the core links the worker
    # runtime, including adapters whose own test code never touches
    # workerlet_worker_* directly.
    target_link_libraries(workerlet_host_core PUBLIC workerlet_runtime)
    set_target_properties(workerlet_host_core PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_link_libraries(workerlet_jansson PRIVATE workerlet_sanitizers)
    target_link_libraries(workerlet_host_core PRIVATE
        workerlet_jansson
        OpenSSL::Crypto
        workerlet_sanitizers
    )
    target_include_directories(workerlet_host_core PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_compile_definitions(workerlet_host_core PUBLIC
        "WORKERLET_DEBUGGER_ENABLED=$<BOOL:${WORKERLET_ENABLE_DEBUGGER}>"
    )
    # managed_host.cc constructs the worker configuration itself, so it must
    # see the sanitizer identity instead of relying on workerlet_runtime's
    # PRIVATE definitions. Both sanitizers reserve a vast shadow address
    # range and therefore cannot run a worker under finite RLIMIT_AS.
    if(WORKERLET_ENABLE_ASAN)
        target_compile_definitions(workerlet_host_core PRIVATE
            WORKERLET_ASAN_BUILD=1)
    endif()
    if(WORKERLET_ENABLE_TSAN)
        target_compile_definitions(workerlet_host_core PRIVATE
            WORKERLET_TSAN_BUILD=1)
    endif()
    target_link_libraries(workerlet_host_core PRIVATE workerlet_warnings)

    # Host data plane (LocalDevHost and ManagedListener). System
    # Boost.Asio/Beast only: no FetchContent, no configure-time downloads,
    # no hand-written HTTP parser. Platforms without system Boost configure
    # fine but get no workerlet.
    # Shipped Hosts must not require an undeclared system Boost library.
    # Select the archive before resolving Boost::system even when libc and
    # the platform loader remain dynamic. Newer header-only Boost.System
    # releases continue through the component fallback below.
    if(WORKERLET_STATIC_PROVIDERS)
        set(Boost_USE_STATIC_LIBS ON)
    else()
        set(Boost_USE_STATIC_LIBS OFF)
    endif()
    find_package(Boost 1.81 QUIET COMPONENTS system)
    if(NOT Boost_FOUND)
        # Boost >= 1.87 ships Boost.System as header-only and no longer
        # provides the `system` component; the config package still works
        # without components. Recover Boost_FOUND and synthesize the
        # Boost::system target from header-only Boost::headers so every
        # link site keeps a single target name on both eras.
        find_package(Boost 1.81 QUIET)
        if(Boost_FOUND AND NOT TARGET Boost::system)
            add_library(Boost::system INTERFACE IMPORTED)
            set_target_properties(Boost::system PROPERTIES
                INTERFACE_LINK_LIBRARIES Boost::headers)
        endif()
    endif()
    if(NOT Boost_FOUND)
        message(FATAL_ERROR
            "WORKERLET_BUILD_HOST=ON requires Boost >= 1.81 (Boost.Asio/Boost.Beast). "
            "Ubuntu 20.04 ships Boost 1.71 and Ubuntu 22.04 ships Boost 1.74; "
            "run 'tools/bootstrap-linux-deps.sh --prefix \"$HOME/.local/workerlet-deps\"' "
            "and pass -DCMAKE_PREFIX_PATH=\"$HOME/.local/workerlet-deps\", install Boost >= 1.81, "
            "or configure with -DWORKERLET_BUILD_HOST=OFF. See docs/guides/build-from-source.md.")
    endif()
    if(Boost_FOUND AND TARGET Boost::system)
        # CMake 4.1 removed the FindBoost module; the config-package
        # targets (vcpkg in particular) do not always carry the include
        # directory. Attach it explicitly when missing so the data-plane
        # sources find <boost/asio.hpp>.
        get_target_property(WORKERLET_BOOST_INCLUDE_DIRS Boost::system
            INTERFACE_INCLUDE_DIRECTORIES)
        if(NOT WORKERLET_BOOST_INCLUDE_DIRS)
            find_path(WORKERLET_BOOST_SYSTEM_INCLUDE_DIR
                NAMES boost/version.hpp REQUIRED)
            set_target_properties(Boost::system PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES
                "${WORKERLET_BOOST_SYSTEM_INCLUDE_DIR}")
            set(WORKERLET_BOOST_INCLUDE_DIRS "${WORKERLET_BOOST_SYSTEM_INCLUDE_DIR}")
        endif()
        find_path(WORKERLET_BOOST_BEAST_HEADER
            NAMES boost/beast/http.hpp
            HINTS ${WORKERLET_BOOST_INCLUDE_DIRS})
        if(NOT WORKERLET_BOOST_BEAST_HEADER)
            message(FATAL_ERROR
                "Found Boost, but <boost/beast/http.hpp> is missing. "
                "Install full Boost development headers (e.g. 'libboost-dev libboost-system-dev' "
                "on Ubuntu 24.04, 'boost-beast' on vcpkg, or run tools/bootstrap-linux-deps.sh).")
        endif()
    endif()
    if(Boost_FOUND)
        find_package(OpenSSL 3.0 QUIET COMPONENTS Crypto SSL)
        if(NOT OpenSSL_FOUND)
            message(FATAL_ERROR
                "WORKERLET_BUILD_HOST=ON requires OpenSSL >= 3.0 "
                "(WORKERLET_STATIC_PROVIDERS=${WORKERLET_STATIC_PROVIDERS}). "
                "Ubuntu 20.04 ships OpenSSL 1.1.1; run 'tools/bootstrap-linux-deps.sh' "
                "and pass -DCMAKE_PREFIX_PATH, or for local dynamic dev builds pass "
                "-DWORKERLET_STATIC_PROVIDERS=OFF. See docs/guides/build-from-source.md.")
        endif()
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/host_dns.cmake")
        target_link_libraries(workerlet_host_core PRIVATE OpenSSL::SSL)
        target_compile_definitions(workerlet_host_core PUBLIC WORKERLET_HOST_NETWORKING=1)
        # LocalDevHost and the managed coordinator reference this
        # transport. Keep its implementation in the same archive so core
        # consumers need no private source copy to satisfy the link closure.
        # Tests with their own transport object still resolve that object
        # first; the archive member is extracted only when it is needed.
        target_sources(workerlet_host_core PRIVATE
            src/host/websocket_session.cc
            src/host/websocket_dialer.cc)
        # Design gate: only the WorkerEventSource adapter may call
        # workerlet_worker_fd(); every other Host module observes worker IPC
        # through readable/writable semantics (worker_supervisor.cc is kept
        # in the historical allowlist below but observes workers through
        # WorkerExecutor/GenerationPool and does not call workerlet_worker_fd()).
        # Furthermore, src/host/* must never include src/worker/* or sandbox
        # internals — all worker engine and strict-sandbox implementation lives
        # inside src/worker/ + src/runtime/. Enforce both boundaries at
        # configure time.
        file(GLOB WORKERLET_HOST_ALL_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/src/host/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/host/*.h")
        foreach(WORKERLET_HOST_AUDIT_SOURCE IN LISTS WORKERLET_HOST_ALL_SOURCES)
            file(READ "${WORKERLET_HOST_AUDIT_SOURCE}" WORKERLET_HOST_AUDIT_TEXT)
            if(WORKERLET_HOST_AUDIT_TEXT MATCHES "#include[ \t]+[\"<](worker/|sandbox\\.h)")
                message(FATAL_ERROR
                    "src/host/* must not include src/worker/* or sandbox internals "
                    "(found in ${WORKERLET_HOST_AUDIT_SOURCE})")
            endif()
            if(WORKERLET_HOST_AUDIT_SOURCE MATCHES "\\.cc$"
                   AND NOT WORKERLET_HOST_AUDIT_SOURCE
                   MATCHES "worker_event_source\\.cc$"
                   AND NOT WORKERLET_HOST_AUDIT_SOURCE
                   MATCHES "worker_supervisor\\.cc$")
                if(WORKERLET_HOST_AUDIT_TEXT MATCHES "workerlet_worker_fd")
                    message(FATAL_ERROR
                        "only WorkerEventSource may call workerlet_worker_fd() "
                        "(found in ${WORKERLET_HOST_AUDIT_SOURCE})")
                endif()
            endif()
        endforeach()

        add_executable(workerlet
            src/host/main.cc)
        if(NOT WIN32)
            target_sources(workerlet PRIVATE src/host/managed_runtime.cc)
        endif()
        target_include_directories(workerlet PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${WORKERLET_GENERATED_DIR}")
        target_link_libraries(workerlet PRIVATE
            workerlet_runtime
            workerlet_host_core
            workerlet_jansson
            OpenSSL::Crypto
            Boost::system
            workerlet_sanitizers)
        set_target_properties(workerlet PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF)
        target_link_libraries(workerlet PRIVATE
            workerlet_warnings
            workerlet_warnings_no_maybe_uninit)
        if(WORKERLET_GENERATE_LINK_MAP)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
               CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
                target_link_options(
                    workerlet PRIVATE
                    "LINKER:-Map,${WORKERLET_GENERATED_DIR}/workerlet.map")
            endif()
        endif()
        # The Admin HTTP transport uses Boost.Beast as the HTTP/1 framing
        # authority; it joins the host core only when Boost is available,
        # so a Boost-less platform still builds the pure Admin dispatcher.
        # The long-lived Admin service depends on the accepted-connection
        # transport, so it joins in the same gate. (Managed-only sources;
        # excluded on Windows with the rest of the coordinator.)
        if(NOT WIN32)
            target_sources(workerlet_host_core PRIVATE
                src/host/admin_http.cc
                src/host/admin_service.cc)
        endif()
        # The WP-05 data plane joins the same gate: the Managed listener
        # is Boost.Asio. (RoutingTable publishes through the C++11 shared_ptr
        # atomic free functions, so it no longer needs C++20
        # std::atomic<shared_ptr> — Apple libc++ was the blocker, PR-10.)
        # A Boost-less platform (e.g. the macOS portable-unit gate, spec
        # §9.6-10) builds the pure coordinator surface and skips the data
        # plane; the data-plane tests are already registered under UNIX AND
        # Boost_FOUND.
        target_sources(workerlet_host_core PRIVATE
            src/host/local_dev_host.cc
            src/host/managed_listener.cc
            src/host/routing_snapshot.cc)
        target_link_libraries(workerlet_host_core PRIVATE Boost::system)
    else()
        message(STATUS "workerlet skipped: system Boost not found")
    endif()
endif()
