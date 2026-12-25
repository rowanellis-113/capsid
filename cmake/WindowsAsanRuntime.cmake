# MSVC /MT still imports the ASan DLL in current toolchains. An instrumented
# archive must carry that exact dependency; normal packages remain static.
set(WORKERLET_ASAN_RUNTIME_NAME "")
set(WORKERLET_ASAN_RUNTIME_SHA256 "")
if(MSVC AND WORKERLET_ENABLE_ASAN)
    set(WORKERLET_MSVC_ASAN_RUNTIME "" CACHE FILEPATH
        "ASan runtime from the selected MSVC toolchain (auto-detected beside cl)")
    if(NOT WORKERLET_MSVC_ASAN_RUNTIME)
        get_filename_component(WORKERLET_ASAN_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
        file(GLOB WORKERLET_ASAN_RUNTIME_CANDIDATES
            "${WORKERLET_ASAN_COMPILER_DIR}/clang_rt.asan_dynamic-*.dll")
        list(LENGTH WORKERLET_ASAN_RUNTIME_CANDIDATES WORKERLET_ASAN_RUNTIME_COUNT)
        if(NOT WORKERLET_ASAN_RUNTIME_COUNT EQUAL 1)
            message(FATAL_ERROR "Cannot select one ASan DLL beside ${CMAKE_CXX_COMPILER}; "
                "set WORKERLET_MSVC_ASAN_RUNTIME to the matching toolchain runtime")
        endif()
        list(GET WORKERLET_ASAN_RUNTIME_CANDIDATES 0 WORKERLET_MSVC_ASAN_RUNTIME)
    endif()
    if(NOT EXISTS "${WORKERLET_MSVC_ASAN_RUNTIME}" OR IS_DIRECTORY "${WORKERLET_MSVC_ASAN_RUNTIME}")
        message(FATAL_ERROR "WORKERLET_MSVC_ASAN_RUNTIME must name an existing DLL")
    endif()
    get_filename_component(WORKERLET_ASAN_RUNTIME_NAME "${WORKERLET_MSVC_ASAN_RUNTIME}" NAME)
    if(NOT WORKERLET_ASAN_RUNTIME_NAME MATCHES "^clang_rt[.]asan_dynamic-(x86_64|i386|aarch64)[.]dll$")
        message(FATAL_ERROR "Unexpected MSVC ASan runtime name: ${WORKERLET_ASAN_RUNTIME_NAME}")
    endif()
    file(SHA256 "${WORKERLET_MSVC_ASAN_RUNTIME}" WORKERLET_ASAN_RUNTIME_SHA256)
    get_filename_component(WORKERLET_ASAN_RUNTIME_DIR "${WORKERLET_MSVC_ASAN_RUNTIME}" DIRECTORY)
    foreach(WORKERLET_CRT_RUNTIME IN ITEMS vcruntime140 vcruntime140_1)
        if(NOT EXISTS "${WORKERLET_ASAN_RUNTIME_DIR}/${WORKERLET_CRT_RUNTIME}.dll")
            message(FATAL_ERROR "Missing ${WORKERLET_CRT_RUNTIME}.dll beside the selected ASan runtime")
        endif()
        file(SHA256 "${WORKERLET_ASAN_RUNTIME_DIR}/${WORKERLET_CRT_RUNTIME}.dll"
            WORKERLET_${WORKERLET_CRT_RUNTIME}_SHA256)
        install(FILES "${WORKERLET_ASAN_RUNTIME_DIR}/${WORKERLET_CRT_RUNTIME}.dll" DESTINATION bin)
    endforeach()
    file(WRITE "${WORKERLET_GENERATED_DIR}/asan-runtime.json"
        "{\n  \"schema\": \"workerlet-msvc-asan-runtime-v1\",\n"
        "  \"file\": \"${WORKERLET_ASAN_RUNTIME_NAME}\",\n"
        "  \"sha256\": \"${WORKERLET_ASAN_RUNTIME_SHA256}\",\n"
        "  \"compilerId\": \"${CMAKE_CXX_COMPILER_ID}\",\n"
        "  \"compilerVersion\": \"${CMAKE_CXX_COMPILER_VERSION}\",\n"
        "  \"crtFiles\": [\n"
        "    {\"file\": \"vcruntime140.dll\", \"sha256\": \"${WORKERLET_vcruntime140_SHA256}\"},\n"
        "    {\"file\": \"vcruntime140_1.dll\", \"sha256\": \"${WORKERLET_vcruntime140_1_SHA256}\"}\n"
        "  ]\n}\n")
    install(FILES "${WORKERLET_MSVC_ASAN_RUNTIME}" DESTINATION bin)
    install(FILES "${WORKERLET_GENERATED_DIR}/asan-runtime.json" DESTINATION share/workerlet)
endif()
