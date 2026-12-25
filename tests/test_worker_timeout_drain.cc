// RED test for the host hard-timeout terminal reason (§13.2).
//
// When the Host's hard timeout fires, the worker is SIGKILLed because it
// stopped answering: every request still inflight is gone with it and must
// receive a stable terminal reason — not just the first id in the request
// map. The client polls one event per call, so the remaining inflight ids
// must drain as successive WORKERLET_EVENT_REQUEST_TIMEOUT events before the
// channel reports WORKERLET_CLOSED.
//
// This test uses the stubborn native worker: it never reads the IPC socket
// and never answers, so every request reaches its host-side deadline and
// the client's hard-timeout path fires.

#include "workerlet/runtime.h"

#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>

namespace {

void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require_result(workerlet_result result, const char* operation) {
    if (result != WORKERLET_OK) {
        fail(std::string(operation) + ": " + workerlet_result_string(result));
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        fail("expected stubborn worker path");
    }
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = argv[1];
    config.strict_sandbox = 0;
    // Small so the deadline (timeout + 250 ms grace) fires within the
    // test budget; the stubborn worker never answers either way.
    config.request_timeout_ms = 200;

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "spawn worker");
    require_result(workerlet_worker_begin_bodyless_request(worker, 1, "GET",
                                                           "https://example.test/hang", NULL, 0),
                   "begin request 1");
    require_result(workerlet_worker_begin_bodyless_request(worker, 2, "GET",
                                                           "https://example.test/hang", NULL, 0),
                   "begin request 2");
    require_result(workerlet_worker_flush(worker), "flush requests");

    std::set<uint64_t> timed_out;
    std::set<uint64_t> seen;
    for (;;) {
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_REQUEST_TIMEOUT) {
                if (!seen.insert(event.request_id).second) {
                    fail("duplicate terminal event for request " +
                         std::to_string(event.request_id));
                }
                timed_out.insert(event.request_id);
                continue;
            }
            if (event.type == WORKERLET_EVENT_EXIT || event.type == WORKERLET_EVENT_ERROR) {
                fail("unexpected event before the timeout drain");
            }
            continue;
        }
        if (result == WORKERLET_WOULD_BLOCK) {
            workerlet_pollfd descriptor = {};
            descriptor.fd = workerlet_worker_fd(worker);
            descriptor.events = POLLIN;
            if (descriptor.fd >= 0) {
                workerlet::win32::workerlet_poll(&descriptor, 1, 50);
            } else {
                workerlet::win32::usleep(50u * 1000u);
            }
            continue;
        }
        if (result == WORKERLET_CLOSED) {
            break;
        }
        fail(std::string("unexpected event result: ") + workerlet_result_string(result));
    }

    if (timed_out != std::set<uint64_t>({1, 2})) {
        std::string actual;
        for (const uint64_t id : timed_out) {
            actual += std::to_string(id) + " ";
        }
        fail("hard timeout did not drain every inflight request; got: " + actual);
    }

    workerlet_worker_destroy(worker);
    std::cout << "PASS" << std::endl;
    return 0;
}
