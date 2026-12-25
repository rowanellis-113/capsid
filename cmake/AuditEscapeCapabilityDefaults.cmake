if(NOT DEFINED WORKERLET_CACHE OR NOT EXISTS "${WORKERLET_CACHE}")
    message(FATAL_ERROR "WORKERLET_CACHE must name an existing CMakeCache.txt")
endif()

file(READ "${WORKERLET_CACHE}" WORKERLET_CACHE_CONTENT)
foreach(WORKERLET_OPTION
        WORKERLET_ENABLE_FFI_CAPABILITY
        WORKERLET_ENABLE_RAW_SOCKET_CAPABILITY)
    if(NOT WORKERLET_CACHE_CONTENT MATCHES
            "(^|\n)${WORKERLET_OPTION}:BOOL=OFF(\n|$)")
        message(FATAL_ERROR
            "${WORKERLET_OPTION} is absent or not fail-closed OFF")
    endif()
endforeach()

if(WORKERLET_CACHE_CONTENT MATCHES
        "(^|\n)BUILD_WITH_FFI:BOOL=ON(\n|$)")
    message(FATAL_ERROR
        "txiki FFI was enabled behind the workerlet capability gate")
endif()

message(STATUS "escape capability defaults are fail-closed")
