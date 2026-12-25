#include "workerlet/runtime.h"
#include "egress_test_policy.h"

#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <arpa/inet.h>
#endif
#if !defined(_WIN32)
#include <netinet/in.h>
#endif
#if !defined(_WIN32)
#include <sys/socket.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

void fail(const std::string& message) { throw std::runtime_error(message); }

void require_result(workerlet_result result, const char* operation) {
    if (result != WORKERLET_OK) {
        fail(std::string(operation) + ": " + workerlet_result_string(result));
    }
}

std::string read_file(const char* path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        fail("cannot open fixture");
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

class HangingServer {
  public:
    HangingServer()
        : listener_(-1), client_(-1), port_(0), accepted_(false), closed_(false),
          receive_finished_(false), idle_timeouts_(0), receive_error_(0) {
        listener_ = workerlet::win32::create_tcp_socket_fd();
        if (listener_ < 0) {
            fail("cannot create hanging server");
        }
        workerlet::win32::setsockopt_reuseaddr_fd(listener_);
        struct sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (workerlet::win32::bind_fd(listener_, reinterpret_cast<const struct sockaddr*>(&address),
                                      sizeof(address)) != 0 ||
            workerlet::win32::listen_fd(listener_, 1) != 0) {
            fail("cannot bind hanging server");
        }
        socklen_t size = sizeof(address);
        if (workerlet::win32::getsockname_fd(
                listener_, reinterpret_cast<struct sockaddr*>(&address), &size) != 0) {
            fail("cannot resolve hanging server port");
        }
        port_ = ntohs(address.sin_port);
        thread_ = std::thread(&HangingServer::serve, this);
    }

    ~HangingServer() {
        const int client = client_.load();
        if (client >= 0) {
            workerlet::win32::shutdown_fd(client);
        }
        if (listener_ >= 0) {
            workerlet::win32::shutdown_fd(listener_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (client >= 0) {
            close(client);
        }
        if (listener_ >= 0) {
            close(listener_);
        }
    }

    std::string application_url() const {
        return std::string("https://example.test/cancel-fetch?"
                           "target=http%3A%2F%2F127.0.0.1%3A") +
               std::to_string(port_) + "%2Fhang";
    }

    bool accepted() const { return accepted_.load(); }
    bool closed() const { return closed_.load(); }
    bool receive_finished() const { return receive_finished_.load(); }
    unsigned idle_timeouts() const { return idle_timeouts_.load(); }
    int receive_error() const { return receive_error_.load(); }

  private:
    void serve() {
        struct Completion {
            std::atomic<bool>& finished;
            ~Completion() { finished.store(true); }
        } completion{receive_finished_};
        workerlet_pollfd descriptor = {};
        descriptor.fd = listener_;
        descriptor.events = POLLIN;
        if (workerlet::win32::workerlet_poll(&descriptor, 1, 5000) <= 0) {
            return;
        }
        const int client = workerlet::win32::accept_fd(listener_);
        client_ = client;
        if (client < 0) {
            return;
        }
        accepted_ = true;
        // Blocking recv with a receive timeout: WSAPoll cannot be trusted
        // to report a peer FIN, but a blocking recv returns 0 the moment
        // the close lands.
        if (workerlet::win32::setsockopt_recv_timeout_fd(client, 500) != 0) {
            receive_error_ = errno;
            return;
        }
        char buffer[2048];
        for (;;) {
#if defined(_WIN32)
            // accept_fd returns a CRT fd; Winsock recv takes the raw
            // SOCKET handle.
            const ssize_t count = workerlet::win32::recv_fd(client, buffer, sizeof(buffer), 0);
#else
            const ssize_t count = recv(client, buffer, sizeof(buffer), 0);
#endif
            if (count == 0) {
                closed_ = true;
                return;
            }
            if (count < 0) {
                const int read_error = errno;
                if (read_error == EINTR) {
                    continue;
                }
#if defined(_WIN32)
                // SO_RCVTIMEO reports WSAETIMEDOUT, which the shared shim
                // currently maps to EIO. An idle read is not peer closure
                // and must not permanently stop observing cancellation.
                const bool idle = WSAGetLastError() == WSAETIMEDOUT || read_error == EAGAIN ||
                                  read_error == EWOULDBLOCK;
#else
                const bool idle = read_error == EAGAIN || read_error == EWOULDBLOCK;
#endif
                if (idle) {
                    ++idle_timeouts_;
                    continue;
                }
                receive_error_ = read_error;
                return;
            }
        }
    }

    int listener_;
    std::atomic<int> client_;
    uint16_t port_;
    std::atomic<bool> accepted_;
    std::atomic<bool> closed_;
    std::atomic<bool> receive_finished_;
    std::atomic<unsigned> idle_timeouts_;
    std::atomic<int> receive_error_;
    std::thread thread_;
};

void pump(workerlet_worker* worker) {
    const workerlet_result flush = workerlet_worker_flush(worker);
    if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
        fail("worker flush failed");
    }
    workerlet_pollfd descriptor = {};
    descriptor.fd = workerlet_worker_fd(worker);
    descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
    workerlet::win32::workerlet_poll(&descriptor, 1, 10);
}

bool next_event(workerlet_worker* worker, workerlet_event* event) {
    std::memset(event, 0, sizeof(*event));
    event->struct_size = sizeof(*event);
    const workerlet_result result = workerlet_worker_next_event(worker, event);
    if (result == WORKERLET_OK) {
        return true;
    }
    if (result != WORKERLET_WOULD_BLOCK) {
        fail("worker event failed");
    }
    return false;
}

void wait_ready(workerlet_worker* worker) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_READY) {
                return;
            }
            if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                fail("worker failed before READY");
            }
        }
    }
    fail("READY timeout");
}

} // namespace

void exercise_cancellation(const char* worker_path, const char* fixture_path,
                           bool wait_for_idle_timeout) {
    HangingServer server;
    const std::string bundle = read_file(fixture_path);
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.request_timeout_ms = 5000;
    LoopbackEgressPolicy egress_policy;
    egress_policy.attach(&config);

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "spawn");
    const std::unique_ptr<workerlet_worker, decltype(&workerlet_worker_destroy)> worker_owner(
        worker, workerlet_worker_destroy);
    require_result(workerlet_worker_load_bundle(
                       worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()),
                   "load");
    wait_ready(worker);

    const std::string url = server.application_url();
    require_result(workerlet_worker_begin_request(worker, 61, "GET", url.c_str(), NULL, 0),
                   "begin fetch cancel");
    require_result(workerlet_worker_end_request(worker, 61), "end fetch cancel");

    const std::chrono::steady_clock::time_point accept_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!server.accepted() && std::chrono::steady_clock::now() < accept_deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                fail("fetch failed before cancellation");
            }
        }
    }
    if (!server.accepted()) {
        fail("txiki fetch did not connect to hanging target");
    }

    if (wait_for_idle_timeout) {
        const auto idle_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (server.idle_timeouts() == 0 && !server.receive_finished() &&
               std::chrono::steady_clock::now() < idle_deadline) {
            pump(worker);
            workerlet_event event;
            while (next_event(worker, &event)) {
                if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                    fail("fetch failed before the receive-timeout barrier");
                }
            }
        }
        if (server.idle_timeouts() == 0 || server.receive_finished() || server.closed()) {
            fail("receive monitor did not survive an actual idle timeout: errno=" +
                 std::to_string(server.receive_error()));
        }
    }

    require_result(workerlet_worker_cancel(worker, 61), "cancel fetch");
    require_result(workerlet_worker_cancel(worker, 61), "repeat fetch cancel");
    const std::chrono::steady_clock::time_point close_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!server.closed() && std::chrono::steady_clock::now() < close_deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited while canceling fetch");
            }
        }
    }
    if (!server.closed()) {
        fail("cancel did not close txiki outbound fetch connection: receive_errno=" +
             std::to_string(server.receive_error()) +
             ", receive_finished=" + std::to_string(server.receive_finished()));
    }

    require_result(
        workerlet_worker_begin_request(worker, 61, "GET", "https://example.test/reuse", NULL, 0),
        "reuse fetch-canceled id");
    require_result(workerlet_worker_end_request(worker, 61), "end fetch-canceled reuse");
    bool completed = false;
    const std::chrono::steady_clock::time_point response_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!completed && std::chrono::steady_clock::now() < response_deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY && event.request_id == 61) {
                require_result(workerlet_worker_grant_response_credit(
                                   worker, 61, static_cast<uint32_t>(event.payload.size)),
                               "grant reuse credit");
            } else if (event.type == WORKERLET_EVENT_RESPONSE_END && event.request_id == 61) {
                completed = true;
            } else if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                fail("worker failed after fetch cancellation");
            }
        }
    }
    if (!completed) {
        fail("worker was not reusable after fetch cancellation");
    }
    std::cout << "PASS fetch cancellation "
              << (wait_for_idle_timeout ? "after-receive-timeout" : "immediate") << std::endl;
}

int main(int argc, char** argv) {
    try {
        if (argc != 3) {
            fail("expected worker path and fixture path");
        }
        exercise_cancellation(argv[1], argv[2], false);
        exercise_cancellation(argv[1], argv[2], true);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << std::endl;
        return 1;
    }
    return 0;
}
