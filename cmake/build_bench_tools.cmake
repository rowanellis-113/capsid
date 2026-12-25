# Linux benchmark helper binaries (`cold-start`, and `loadgen` when Go is
# installed on PATH). Kept outside `if(BUILD_TESTING)` so standard Linux
# Release builds (`-DBUILD_TESTING=OFF`) can immediately run all three lanes
# of `python3 bench/bench.py --build-dir <build> --lanes all` without altering
# the CPack SDK archive contents (`workerlet-package.cmake`).

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WORKERLET_BUILD_WORKER AND WORKERLET_BUILD_BENCH_TOOLS)
    add_executable(benchmark-cold-start bench/cold-start.cc)
    target_link_libraries(benchmark-cold-start PRIVATE workerlet_runtime)
    set_target_properties(benchmark-cold-start PROPERTIES
        OUTPUT_NAME cold-start
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF)
    target_link_libraries(benchmark-cold-start PRIVATE workerlet_warnings)

    find_program(WORKERLET_GO_EXECUTABLE NAMES go)
    if(WORKERLET_GO_EXECUTABLE)
        set(WORKERLET_BENCH_LOADGEN "${CMAKE_CURRENT_BINARY_DIR}/benchmark-tools/loadgen")
        add_custom_command(OUTPUT "${WORKERLET_BENCH_LOADGEN}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                "${CMAKE_CURRENT_BINARY_DIR}/benchmark-tools"
            COMMAND "${CMAKE_COMMAND}" -E env
                "GOWORK=off" "GOPROXY=off" "GOFLAGS=" "GOTOOLCHAIN=local"
                "${WORKERLET_GO_EXECUTABLE}" build -trimpath -buildvcs=false
                -o "${WORKERLET_BENCH_LOADGEN}" .
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bench/loadgen"
            DEPENDS bench/loadgen/main.go bench/loadgen/go.mod
            COMMENT "Building the repository benchmark load generator"
            VERBATIM)
        add_custom_target(benchmark-loadgen ALL DEPENDS "${WORKERLET_BENCH_LOADGEN}")
    endif()
endif()
