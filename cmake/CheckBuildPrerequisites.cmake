# Fail-closed configure-time prerequisite checks with actionable diagnostics.
#
# Runs early in CMakeLists.txt so users on older distributions (such as
# Ubuntu 20.04 or 22.04 with default apt packages) receive a single complete
# report of missing or outdated toolchains instead of failing mid-compile or
# silently degrading to the portable C VM backend.

function(workerlet_check_build_prerequisites)
    set(_errors "")
    set(_warnings "")
    set(_needs_cxx20 FALSE)
    if(WORKERLET_BUILD_HOST OR BUILD_TESTING OR
       (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WORKERLET_BUILD_WORKER AND WORKERLET_BUILD_BENCH_TOOLS))
        set(_needs_cxx20 TRUE)
    endif()

    # 1. C/C++ compiler minimums.
    if(_needs_cxx20)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12.0)
                list(APPEND _errors
                    "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old (minimum GCC 12 for C++20; GCC 13+ recommended on Linux for the quickjs-turbo native register-frame VM). "
                    "Ubuntu 20.04 ships GCC 9.4 and Ubuntu 22.04 defaults to GCC 11.4; install gcc-13/g++-13 or use Ubuntu 24.04+.")
            endif()
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.0)
                list(APPEND _errors
                    "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old (minimum Clang 16 for C++20). "
                    "Upgrade Clang or build with GCC 13+.")
            endif()
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
            if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15.0)
                list(APPEND _errors
                    "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old (minimum AppleClang 15 / Xcode 15).")
            endif()
        elseif(MSVC)
            if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.38)
                list(APPEND _errors
                    "MSVC ${CMAKE_CXX_COMPILER_VERSION} is too old (minimum Visual Studio 2022 17.8 / MSVC 19.38).")
            endif()
        endif()
    endif()

    # Linux Release performance warning when native register-frame VM cannot be enabled.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WORKERLET_BUILD_WORKER AND
       CMAKE_BUILD_TYPE STREQUAL "Release" AND
       NOT (WORKERLET_ENABLE_ASAN OR WORKERLET_ENABLE_UBSAN OR WORKERLET_ENABLE_TSAN))
        if(CMAKE_VERSION VERSION_LESS 3.20)
            list(APPEND _warnings
                "CMake ${CMAKE_VERSION} is below 3.20: quickjs-turbo will fall back to the portable C interpreter instead of the native register-frame ASM VM.")
        endif()
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.0)
            list(APPEND _warnings
                "GCC ${CMAKE_CXX_COMPILER_VERSION} is below 13: quickjs-turbo will fall back to the portable C interpreter instead of the native register-frame ASM VM. Install GCC 13+ for production performance.")
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            list(APPEND _warnings
                "Linux Clang builds compile cleanly but use the quickjs-turbo portable C interpreter backend. Use GCC 13+ on Linux for native register-frame ASM performance.")
        endif()
    endif()

    # 2. Python 3.10+ for quickjs-turbo VM generation and test/build scripts.
    if(WORKERLET_BUILD_WORKER OR BUILD_TESTING)
        find_program(_workerlet_python3 NAMES python3 python)
        if(NOT _workerlet_python3)
            list(APPEND _errors
                "Python 3.10+ was not found on PATH (required for quickjs-turbo VM code generation and build/test scripts).")
        else()
            execute_process(
                COMMAND "${_workerlet_python3}" -c
                    "import sys; print(f'{sys.version_info.major}.{sys.version_info.minor}.{sys.version_info.micro}')"
                OUTPUT_VARIABLE _workerlet_python_ver
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE _workerlet_python_rc
            )
            if(NOT _workerlet_python_rc EQUAL 0 OR _workerlet_python_ver VERSION_LESS 3.10)
                list(APPEND _errors
                    "Python ${_workerlet_python_ver} at ${_workerlet_python3} is too old (minimum Python 3.10; Ubuntu 20.04 defaults to Python 3.8).")
            endif()
        endif()
    endif()

    # 3. Node.js 20.19+ and esbuild prelude dependencies when building the worker.
    if(WORKERLET_BUILD_WORKER AND NOT WORKERLET_ESBUILD_EXECUTABLE)
        find_program(_workerlet_node NAMES node nodejs)
        if(NOT _workerlet_node)
            list(APPEND _errors
                "Node.js 20.19+ was not found on PATH (required to bundle the worker JS prelude with esbuild). Install Node.js 20.19+ (24.14.0 in CI) and run 'npm ci --ignore-scripts'.")
        else()
            execute_process(
                COMMAND "${_workerlet_node}" --version
                OUTPUT_VARIABLE _workerlet_node_raw
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE _workerlet_node_rc
            )
            string(REGEX REPLACE "^v" "" _workerlet_node_ver "${_workerlet_node_raw}")
            if(NOT _workerlet_node_rc EQUAL 0 OR _workerlet_node_ver VERSION_LESS 20.19.0)
                list(APPEND _errors
                    "Node.js ${_workerlet_node_raw} at ${_workerlet_node} is too old (minimum Node.js 20.19.0; CI uses 24.14.0). Ubuntu 20.04/22.04 default apt nodejs packages are Node 10/12; install Node 20.19+ via nvm or NodeSource.")
            endif()
        endif()

        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/.bin/esbuild" AND
           NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/.bin/esbuild.cmd" AND
           NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/@esbuild/win32-x64/esbuild.exe")
            list(APPEND _errors
                "esbuild is not installed in node_modules (required to bundle the worker JS prelude). Run 'npm ci --ignore-scripts' in the repository root first.")
        endif()
    endif()

    # 4. Linux GNU binutils for native quickjs-turbo register-frame builds.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WORKERLET_BUILD_WORKER AND
       CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.0 AND
       NOT CMAKE_VERSION VERSION_LESS 3.20)
        find_program(_workerlet_readelf NAMES readelf)
        find_program(_workerlet_objdump NAMES objdump)
        if(NOT _workerlet_readelf OR NOT _workerlet_objdump)
            list(APPEND _warnings
                "GNU binutils (readelf/objdump) not found: install 'binutils' so quickjs-turbo can build the native register-frame ASM VM.")
        endif()
    endif()

    foreach(_warn IN LISTS _warnings)
        message(WARNING "workerlet build preflight: ${_warn}")
    endforeach()

    if(_errors)
        set(_msg "workerlet build prerequisites are not met:\n")
        foreach(_err IN LISTS _errors)
            string(APPEND _msg "  - ${_err}\n")
        endforeach()
        string(APPEND _msg
            "\nRemediation options:\n"
            "  1. Prebuilt static Linux binaries (glibc-independent, works on Ubuntu 20.04+): docs/guides/install-packages.md\n"
            "  2. Official Ubuntu 22.04 multi-arch container with CDP debugger enabled: ghcr.io/rowanellis-113/workerlet:latest\n"
            "  3. Older Linux distros (Ubuntu 20.04 / 22.04) native dependency bootstrap: tools/bootstrap-linux-deps.sh\n"
            "  4. Full dependency version matrix: docs/guides/build-from-source.md\n")
        message(FATAL_ERROR "${_msg}")
    endif()
endfunction()
