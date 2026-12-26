#include "workerlet/runtime.h"
#include "worker_exit_assertions.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include <cerrno>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Worker {
    workerlet_worker* value = nullptr;
    ~Worker() { workerlet_worker_destroy(value); }
    workerlet::WorkerExitStatus destroy() {
        auto* owned = value;
        value = nullptr;
        return workerlet::destroy_worker_with_status(owned);
    }
};

void await_event(workerlet_worker* worker, workerlet_event_type type) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline) {
        const auto flushed = workerlet_worker_flush(worker);
        require(flushed == WORKERLET_OK || flushed == WORKERLET_WOULD_BLOCK, "flush");
        workerlet_event event{};
        event.struct_size = sizeof(event);
        const auto next = workerlet_worker_next_event(worker, &event);
        if (next == WORKERLET_OK && event.type == type) {
            if (type == WORKERLET_EVENT_EXIT)
                require(event.status == 0, "IPC EXIT status is unused, including abnormal exits");
            return;
        }
        require(next == WORKERLET_WOULD_BLOCK ||
                    (next == WORKERLET_OK && event.type == WORKERLET_EVENT_LOG),
                "unexpected event while waiting for READY/EXIT");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    throw std::runtime_error("bounded READY/EXIT deadline");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 3, "expected mode and actual Worker path");
    const std::string mode(argv[1]);
    Worker worker;
    if (mode != "null") {
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = argv[2];
        config.strict_sandbox = 0;
        require(workerlet_worker_spawn_ex(&config, NULL, &worker.value) == WORKERLET_OK, "spawn");
        const std::string source = "export default {fetch() { return new Response('ok'); }};";
        require(workerlet_worker_load_bundle(worker.value,
                                             reinterpret_cast<const std::uint8_t*>(source.data()),
                                             source.size()) == WORKERLET_OK,
                "load actual Worker");
        await_event(worker.value, WORKERLET_EVENT_READY);
        require((mode == "terminated" ? workerlet_worker_terminate(worker.value)
                                      : workerlet_worker_shutdown(worker.value)) == WORKERLET_OK,
                "request exit");
        await_event(worker.value, WORKERLET_EVENT_EXIT);
    }
#if !defined(_WIN32)
    if (mode == "reaped") {
        const auto pid = static_cast<pid_t>(workerlet_worker_pid(worker.value));
        int status = 0;
        pid_t waited = 0;
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        do {
            waited = waitpid(pid, &status, WNOHANG);
            require(waited >= 0 || errno == EINTR, "external reap failed");
            if (waited == pid)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (Clock::now() < deadline);
        require(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "external waiter must independently observe exit zero");
    }
#endif
    const auto status = worker.destroy();
    std::cout << "WORKER_DESTROY_STATUS ";
    workerlet_test::print_worker_exit(status);
    std::cout << std::endl;
    if (mode == "clean") {
        require(status.clean(), "real shutdown must retain OS exit zero");
    } else if (mode == "terminated") {
        require(status.observed && !status.clean() && !status.destroy_forced &&
                    status.wait_error == 0,
                "external termination must retain a non-clean OS result");
#if defined(_WIN32)
        require(status.exit_code == 1 && status.signal == 0, "TerminateProcess exit code");
#else
        require(status.signal == SIGKILL, "SIGKILL exit signal");
#endif
    } else if (mode == "null") {
        require(!status.observed && !status.clean() && !status.destroy_forced &&
                    status.wait_error == 0,
                "null worker must not invent exit zero");
#if !defined(_WIN32)
    } else if (mode == "reaped") {
        require(!status.observed && !status.clean() && !status.destroy_forced &&
                    status.wait_error == ECHILD,
                "already reaped child must remain unknown without signaling its PID");
#endif
    } else {
        throw std::runtime_error("unknown destroy-status mode");
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << std::endl;
    return 1;
}
