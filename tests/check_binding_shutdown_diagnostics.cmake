cmake_minimum_required(VERSION 3.20)

# Binding callback exceptions are reported on the worker's inherited stderr.
# The C++ driver checks IPC logs and the individual worker exit statuses.
execute_process(COMMAND "${DRIVER}" "${WORKER}" RESULT_VARIABLE status
    OUTPUT_VARIABLE output ERROR_VARIABLE diagnostics)
if(diagnostics MATCHES "SECRET_SHUTDOWN_TOKEN_99" OR output MATCHES "SECRET_SHUTDOWN_TOKEN_99")
    message(FATAL_ERROR "onShutdown exposed the test secret in process output")
endif()
if(NOT status STREQUAL "0")
    message(FATAL_ERROR "Binding RPC driver exited with ${status}\n${output}\n${diagnostics}")
endif()

string(REGEX MATCHALL "BINDING SHUTDOWN [^\r\n]+" observed "${diagnostics}")
set(expected
    "BINDING SHUTDOWN ERROR (second): Error: async-boom:[REDACTED]"
    "BINDING SHUTDOWN ERROR (second): Error: sync-boom:[REDACTED]"
    "BINDING SHUTDOWN TIMEOUT: 1000 ms exceeded"
    "BINDING SHUTDOWN TIMEOUT: 1000 ms exceeded"
    "BINDING SHUTDOWN TIMEOUT: 1000 ms exceeded (1 pending)")
list(SORT observed)
list(SORT expected)
if(NOT observed STREQUAL expected)
    message(FATAL_ERROR "Unexpected onShutdown diagnostics\nExpected: ${expected}\nObserved: ${observed}")
endif()
message("${output}${diagnostics}")

execute_process(COMMAND "${DRIVER}" "${WORKER}" --shutdown-short-jobs RESULT_VARIABLE status
    OUTPUT_VARIABLE output ERROR_VARIABLE diagnostics)
string(REGEX MATCHALL "BINDING SHUTDOWN [^\r\n]+" observed "${diagnostics}")
# The interrupt hook and the libuv timer can reach the same absolute deadline.
if(NOT status STREQUAL "0" OR
   NOT (observed STREQUAL "BINDING SHUTDOWN TIMEOUT: 1000 ms exceeded" OR
        observed STREQUAL "BINDING SHUTDOWN TIMEOUT: 1000 ms exceeded (1 pending)"))
    message(FATAL_ERROR "Unexpected short-job shutdown (${status}): ${output}\n${diagnostics}")
endif()
