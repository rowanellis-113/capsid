/*
 * WP-06, spec §10.4: a pure C caller compiles and links against the
 * Runtime without any C++ exception crossing the boundary. Exercises the
 * new ABI surface (WORKERLET_OUT_OF_MEMORY / WORKERLET_INTERNAL_ERROR /
 * workerlet_last_error) plus a complete spawn→request→destroy cycle.
 *
 * Usage: test-abi-guard-c [worker_path]
 * (without a worker path the failure-semantics checks still run)
 */
#include "workerlet/runtime.h"

#include <stdio.h>
#include <string.h>

static int g_checks = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                   \
            return 1;                                                                              \
        }                                                                                          \
        ++g_checks;                                                                                \
    } while (0)

int main(int argc, char** argv) {
    const char* worker_path = argc > 1 ? argv[1] : NULL;

    /* Result strings cover the WP-06 enumerators and unknown values. */
    CHECK(workerlet_result_string(WORKERLET_OK) != NULL);
    CHECK(strcmp(workerlet_result_string(WORKERLET_OUT_OF_MEMORY), "out of memory") == 0);
    CHECK(strcmp(workerlet_result_string(WORKERLET_INTERNAL_ERROR), "internal error") == 0);
    CHECK(strcmp(workerlet_result_string((workerlet_result)99), "unknown result") == 0);

    /* Fresh thread: no error recorded. */
    CHECK(workerlet_last_error() == NULL);

    /* Invalid argument is a return code; the guard clears the error slot. */
    {
        workerlet_worker* null_worker = (workerlet_worker*)1;
        CHECK(workerlet_worker_spawn_ex(NULL, NULL, &null_worker) == WORKERLET_INVALID_ARGUMENT);
        CHECK(workerlet_last_error() == NULL);
    }

    /* A complete spawn→request→destroy cycle from C, no exceptions. */
    if (worker_path != NULL) {
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = worker_path;
        workerlet_worker* worker = NULL;
        CHECK(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_OK);
        CHECK(worker != NULL);
        CHECK(workerlet_worker_pid(worker) > 0);
        CHECK(workerlet_worker_fd(worker) >= 0);
        CHECK(workerlet_last_error() == NULL);

        CHECK(workerlet_worker_begin_request(worker, 1, "GET", "http://example.test/", NULL, 0) ==
              WORKERLET_OK);
        CHECK(workerlet_worker_end_request(worker, 1) == WORKERLET_OK);
        CHECK(workerlet_last_error() == NULL);

        /* Availability helpers are callable from C with sane values.
         * CPU topology is only reported on Linux; other platforms
         * legitimately return 0. */
#if defined(__linux__)
        CHECK(workerlet_recommended_worker_count() >= 1);
        CHECK(workerlet_available_cpu_count() >= 1);
        CHECK(workerlet_available_cpu_at(0, &(uint32_t){0}) == WORKERLET_OK);
#endif

        workerlet_worker_destroy(worker);
        CHECK(workerlet_last_error() == NULL);
    }

    /* Repeated destroy of a null handle is a no-op. */
    workerlet_worker_destroy(NULL);
    workerlet_worker_destroy(NULL);

    printf("PASS: abi_guard_c (%d checks)\n", g_checks);
    return 0;
}
