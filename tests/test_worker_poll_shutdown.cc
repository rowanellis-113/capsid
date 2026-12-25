#include "workerlet/runtime.h"
#include "graceful_worker_exit.h"
#include "common/win32_compat.h"
#include "common/worker_exit_status.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}
void ok(workerlet_result result, const char* message) { check(result == WORKERLET_OK, message); }
struct Worker {
    workerlet_worker* value = nullptr;
    ~Worker() { workerlet_worker_destroy(value); }
};
}

int main(int argc, char** argv) {
    try {
        check(argc == 4, "worker fixture before|after");
        const std::string order = argv[3];
        check(order == "before" || order == "after", "known shutdown ordering");
        std::ifstream input(argv[2], std::ios::binary);
        check(input.is_open(), "fixture opened");
        const std::string bundle((std::istreambuf_iterator<char>(input)),
                                 std::istreambuf_iterator<char>());
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = argv[1];
        workerlet_build_info info;
        workerlet_build_info_init(&info);
        ok(workerlet_runtime_build_info(&info), "linked build identity");
        Worker worker;
        ok(workerlet_worker_spawn_ex(&config, NULL, &worker.value), "spawn worker");
        ok(workerlet_worker_load_bundle(
               worker.value, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()),
           "load real bundle");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;) {
            const auto flushed = workerlet_worker_flush(worker.value);
            check(flushed == WORKERLET_OK || flushed == WORKERLET_WOULD_BLOCK, "startup flush");
            workerlet_event event{};
            event.struct_size = sizeof(event);
            const auto result = workerlet_worker_next_event(worker.value, &event);
            if (result == WORKERLET_OK) {
                check(event.type == WORKERLET_EVENT_READY && info.compatibility_id &&
                          std::string(reinterpret_cast<const char*>(event.payload.data),
                                      event.payload.size) == info.compatibility_id,
                      "actual READY identity");
                break;
            }
            check(result == WORKERLET_WOULD_BLOCK && std::chrono::steady_clock::now() < deadline,
                  "READY deadline");
            workerlet_pollfd descriptor{};
            descriptor.fd = workerlet_worker_fd(worker.value);
            descriptor.events = POLLIN | (flushed == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
            workerlet::win32::workerlet_poll(&descriptor, 1, 10);
        }
        // Queue all three frames before the one flush in shutdown_and_wait.
        // The post-shutdown metrics frame reaches queue_output/update_poll
        // without any JS promise or pending response, isolating poll closure.
        if (order == "after")
            ok(workerlet_worker_shutdown(worker.value), "queue initial shutdown");
        ok(workerlet_worker_request_memory_metrics(worker.value), "queue actual metrics request");
        const auto exit = workerlet_test::shutdown_and_wait(worker.value, 2500);
        const auto cleanup = workerlet::destroy_worker_with_status(worker.value);
        worker.value = nullptr;
        std::printf(
            "POLL_SHUTDOWN order=%s compatibility=%s clean=%d shutdown=%d flush=%d event=%d closed=%d reaped=%d status=%d wait=%d forced=%d errors=%u\n",
            order.c_str(), info.compatibility_id, exit.clean() ? 1 : 0, int(exit.shutdown_result),
            int(exit.flush_result), int(exit.event_result), exit.channel_closed ? 1 : 0,
            exit.reaped ? 1 : 0, exit.status, exit.wait_error, cleanup.destroy_forced ? 1 : 0,
            exit.error_events);
        check(exit.clean() && !cleanup.destroy_forced,
              "natural exit without restarting a closing poll");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
