#include "workerlet/runtime.h"
#include "egress_test_policy.h"
#include "graceful_worker_exit.h"
#include "wpt_report.h"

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
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>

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

void require_clean_exit(workerlet_worker* worker) {
    const auto result = workerlet_test::shutdown_and_wait(worker, 2500);
    workerlet_worker_destroy(worker);
    std::cout << "WORKER_EXIT {\"clean\":" << (result.clean() ? "true" : "false")
              << ",\"observed\":" << (result.reaped ? "true" : "false")
              << ",\"channelClosed\":" << (result.channel_closed ? "true" : "false")
              << ",\"status\":" << result.status << ",\"waitError\":" << result.wait_error
              << ",\"eventResult\":" << result.event_result
              << ",\"errorEvents\":" << result.error_events << "}" << std::endl;
    if (!result.clean())
        fail("Worker did not complete a clean graceful exit");
}

void require_retained_timer_exit(workerlet_worker* worker, bool shutdown) {
    const auto result = workerlet_test::wait_for_worker_exit(worker, 2500, shutdown);
    workerlet_worker_destroy(worker);
    std::cout << "WORKER_EXIT_RETAINED {\"shutdownRequested\":" << (shutdown ? "true" : "false")
              << ",\"observed\":" << (result.reaped ? "true" : "false")
              << ",\"channelClosed\":" << (result.channel_closed ? "true" : "false")
              << ",\"status\":" << result.status << ",\"waitError\":" << result.wait_error
              << ",\"clean\":" << (result.clean() ? "true" : "false") << "}" << std::endl;
    if (result.shutdown_result != WORKERLET_OK || result.flush_result != WORKERLET_OK ||
        result.event_result != WORKERLET_OK || !result.channel_closed || !result.reaped ||
        result.wait_error != 0 || !WIFEXITED(result.status) || WEXITSTATUS(result.status) != 1 ||
        result.clean()) {
        fail("retained timer Worker did not report a failed process exit");
    }
}

std::string read_file(const char* path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        fail(std::string("cannot open fixture: ") + path);
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

bool contains(const std::string& text, const char* fragment) {
    return text.find(fragment) != std::string::npos;
}

class LocalHttpServer {
  public:
    LocalHttpServer() : fd_(-1), port_(0), served_(false) {
        fd_ = workerlet::win32::create_tcp_socket_fd();
        if (fd_ < 0) {
            fail("cannot create local HTTP server socket");
        }
        const int reuse = 1;
        workerlet::win32::setsockopt_reuseaddr_fd(fd_);

        struct sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (workerlet::win32::bind_fd(fd_, reinterpret_cast<const struct sockaddr*>(&address),
                                      sizeof(address)) != 0) {
            fail(std::string("cannot bind local HTTP server: ") + std::strerror(errno));
        }
        if (workerlet::win32::listen_fd(fd_, 1) != 0) {
            fail(std::string("cannot listen on local HTTP server: ") + std::strerror(errno));
        }

        socklen_t address_size = sizeof(address);
        if (workerlet::win32::getsockname_fd(fd_, reinterpret_cast<struct sockaddr*>(&address),
                                             &address_size) != 0) {
            fail("cannot resolve local HTTP server port");
        }
        port_ = ntohs(address.sin_port);
        thread_ = std::thread(&LocalHttpServer::serve, this);
    }

    ~LocalHttpServer() {
        if (thread_.joinable()) {
            workerlet::win32::shutdown_fd(fd_);
            thread_.join();
        }
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    uint16_t port() const { return port_; }

    std::string application_url(const char* target_host = "127.0.0.1") const {
        return std::string("https://example.test/fetch?"
                           "target=http%3A%2F%2F") +
               target_host + "%3A" + std::to_string(port_) + "%2Fdata";
    }

    void wait() {
        if (thread_.joinable()) {
            thread_.join();
        }
        if (!served_) {
            fail("local HTTP server did not complete a request");
        }
    }

  private:
    void serve() {
        workerlet_pollfd descriptor = {};
        descriptor.fd = fd_;
        descriptor.events = POLLIN;
        if (workerlet::win32::workerlet_poll(&descriptor, 1, 15000) <= 0) {
            return;
        }

        const int client = workerlet::win32::accept_fd(fd_);
        if (client < 0) {
            return;
        }
#ifdef SO_NOSIGPIPE
        const int no_sigpipe = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif

        std::string request;
        char buffer[2048];
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 64u * 1024u) {
#if defined(_WIN32)
            // accept_fd returns a CRT fd; Winsock recv takes the raw
            // SOCKET handle.
            const ssize_t count = workerlet::win32::recv_fd(client, buffer, sizeof(buffer), 0);
#else
            const ssize_t count = recv(client, buffer, sizeof(buffer), 0);
#endif
            if (count <= 0) {
                close(client);
                return;
            }
            request.append(buffer, static_cast<size_t>(count));
        }

        static const char response[] = "HTTP/1.1 200 OK\r\n"
                                       "Content-Type: text/plain\r\n"
                                       "X-workerlet-Upstream: direct-egress\r\n"
                                       "Content-Length: 18\r\n"
                                       "Connection: close\r\n"
                                       "\r\n"
                                       "workerlet-fetch-ok";
        size_t offset = 0;
        while (offset < sizeof(response) - 1) {
#if defined(_WIN32)
            const ssize_t count = workerlet::win32::send_fd(client, response + offset,
                                                            sizeof(response) - 1 - offset, 0);
#elif defined(MSG_NOSIGNAL)
            const ssize_t count =
                send(client, response + offset, sizeof(response) - 1 - offset, MSG_NOSIGNAL);
#else
            const ssize_t count = send(client, response + offset, sizeof(response) - 1 - offset, 0);
#endif
            if (count <= 0) {
                close(client);
                return;
            }
            offset += static_cast<size_t>(count);
        }
        served_ = true;
        close(client);
    }

    int fd_;
    uint16_t port_;
    std::atomic<bool> served_;
    std::thread thread_;
};

void wait_for_ready(workerlet_worker* worker) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("startup flush: ") + workerlet_result_string(flush));
        }

        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_READY) {
                return;
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                fail(std::string("worker startup error: ") +
                     std::string(reinterpret_cast<const char*>(event.payload.data),
                                 event.payload.size));
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited before READY");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("startup event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("timed out waiting for READY");
        }

        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

// Frozen RED (bodyless request-end fail-closed): the fused path calls the
// request_end bridge synchronously inside begin. A throwing bridge must
// propagate exactly like the standalone request-end frame path — the worker
// must surface an error event; swallowing the exception leaves the request
// hanging with no error (the pre-fix fused path returned the begin result
// and dropped the end-bridge failure).
void bodyless_request_end_failure_fails_closed(workerlet_worker* worker) {
    require_result(workerlet_worker_begin_bodyless_request(
                       worker, 1, "GET", "https://example.test/bodyless", NULL, 0),
                   "begin bodyless request");
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("bodyless flush: ") + workerlet_result_string(flush));
        }

        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_ERROR) {
                return; // fail closed: the bridge failure surfaced
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited without reporting the "
                     "request-end failure");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("bodyless event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("request-end bridge failure was swallowed: "
                 "no error event surfaced");
        }

        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

void invalid_request_header_fails_closed(workerlet_worker* worker, const uint8_t* name,
                                         size_t name_size, const uint8_t* value,
                                         size_t value_size) {
    workerlet_header header = {};
    header.name.data = name;
    header.name.size = name_size;
    header.value.data = value;
    header.value.size = value_size;
    require_result(workerlet_worker_begin_request(
                       worker, 1, "GET", "https://example.test/invalid-header", &header, 1),
                   "begin invalid-header request");
    require_result(workerlet_worker_end_request(worker, 1), "end invalid-header request");

    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("invalid-header flush: ") + workerlet_result_string(flush));
        }
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_ERROR) {
                return;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_HEAD ||
                event.type == WORKERLET_EVENT_RESPONSE_BODY ||
                event.type == WORKERLET_EVENT_RESPONSE_END) {
                fail("invalid incoming header reached the application");
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited without invalid-header error");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("invalid-header event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("invalid incoming header did not fail closed");
        }
        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

std::string run_request(workerlet_worker* worker, const char* url,
                        const workerlet_header* headers = NULL, size_t header_count = 0,
                        uint64_t request_id = 1, const char* method = "GET",
                        uint32_t* head_flags_out = NULL,
                        const workerlet_header* expected_header = nullptr) {
    require_result(
        workerlet_worker_begin_request(worker, request_id, method, url, headers, header_count),
        "begin request");
    require_result(workerlet_worker_end_request(worker, request_id), "end request");

    bool received_head = false;
    std::string body;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("request flush: ") + workerlet_result_string(flush));
        }

        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_REQUEST_CREDIT) {
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                if (event.request_id != request_id || event.status != 200) {
                    fail("unexpected response head");
                }
                if (head_flags_out != NULL) {
                    *head_flags_out = event.flags;
                }
                if (expected_header != nullptr) {
                    size_t count = 0;
                    require_result(workerlet_response_header_count(&event, &count), "header count");
                    size_t matches = 0;
                    for (size_t i = 0; i < count; ++i) {
                        workerlet_header header{};
                        require_result(workerlet_response_header_at(&event, i, &header),
                                       "header at");
                        if (header.name.size == expected_header->name.size &&
                            std::memcmp(header.name.data, expected_header->name.data,
                                        header.name.size) == 0) {
                            if (header.value.size != expected_header->value.size ||
                                (header.value.size != 0 &&
                                 std::memcmp(header.value.data, expected_header->value.data,
                                             header.value.size) != 0))
                                fail("unexpected response marker value");
                            ++matches;
                        }
                    }
                    if (matches != 1)
                        fail("expected exactly one response marker header");
                }
                received_head = true;
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
                if (!received_head || event.request_id != request_id) {
                    fail("response body arrived before its head");
                }
                body.append(reinterpret_cast<const char*>(event.payload.data), event.payload.size);
                require_result(
                    workerlet_worker_grant_response_credit(
                        worker, event.request_id, static_cast<uint32_t>(event.payload.size)),
                    "replenish response credit");
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_END) {
                if (!received_head || event.request_id != request_id) {
                    fail("unexpected response end");
                }
                return body;
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                fail(std::string("worker request error: ") +
                     std::string(reinterpret_cast<const char*>(event.payload.data),
                                 event.payload.size));
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited during request");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("request event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("timed out waiting for response");
        }

        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

std::string run_request_expect_error(workerlet_worker* worker, uint64_t request_id, const char* url,
                                     const char* method = "GET") {
    require_result(workerlet_worker_begin_request(worker, request_id, method, url, NULL, 0),
                   "begin error-expected request");
    require_result(workerlet_worker_end_request(worker, request_id), "end error-expected request");

    bool received_head = false;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("error-expected request flush: ") + workerlet_result_string(flush));
        }

        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_REQUEST_CREDIT) {
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                if (event.request_id != request_id || received_head) {
                    fail("unexpected response head during error-expected request");
                }
                received_head = true;
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
                if (!received_head || event.request_id != request_id) {
                    fail("unexpected response body during error-expected request");
                }
                require_result(
                    workerlet_worker_grant_response_credit(
                        worker, event.request_id, static_cast<uint32_t>(event.payload.size)),
                    "replenish response credit");
                continue;
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                if (event.request_id != request_id) {
                    fail("unexpected request id on worker error event");
                }
                return std::string(reinterpret_cast<const char*>(event.payload.data),
                                   event.payload.size);
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_END) {
                fail("error-expected request completed with RESPONSE_END");
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited instead of emitting WORKERLET_EVENT_ERROR");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("error-expected request event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("timed out waiting for expected request error");
        }

        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

void run_request_credit_stall_probe(workerlet_worker* worker, uint64_t request_id,
                                    const char* url) {
    static const size_t kWindow = 4096;
    static const size_t kChunk = 6000;
    static const size_t kTotal = 24000;
    static const size_t kExpectedStalls = 5;

    require_result(workerlet_worker_begin_request(worker, request_id, "GET", url, NULL, 0),
                   "begin credit-stall probe");
    require_result(workerlet_worker_end_request(worker, request_id), "end credit-stall probe");

    bool received_head = false;
    size_t received_bytes = 0;
    size_t allowed_bytes = kWindow;
    size_t stalls = 0;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);

    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string("credit-stall probe flush: ") + workerlet_result_string(flush));
        }

        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_REQUEST_CREDIT) {
                continue;
            }
            if (event.request_id != request_id) {
                fail("unexpected request id on credit-stall probe");
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                if (received_head || event.status != 200) {
                    fail("unexpected response head on credit-stall probe");
                }
                received_head = true;
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
                if (!received_head || event.payload.size == 0 ||
                    received_bytes + event.payload.size > allowed_bytes) {
                    fail("credit window overrun or body before head in credit-stall probe");
                }
                for (size_t i = 0; i < event.payload.size; ++i) {
                    const size_t offset = received_bytes + i;
                    const uint8_t expected =
                        static_cast<uint8_t>(((offset / kChunk) * 37 + (offset % kChunk)) & 0xff);
                    if (event.payload.data[i] != expected) {
                        fail("payload mismatch in credit-stall probe");
                    }
                }
                received_bytes += event.payload.size;
                if (received_bytes == allowed_bytes && received_bytes < kTotal) {
                    const std::chrono::steady_clock::time_point hold_until =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                    while (std::chrono::steady_clock::now() < hold_until) {
                        const workerlet_result hold_flush = workerlet_worker_flush(worker);
                        if (hold_flush != WORKERLET_OK && hold_flush != WORKERLET_WOULD_BLOCK) {
                            fail("credit-stall hold flush failed");
                        }
                        workerlet_event hold_event = {};
                        hold_event.struct_size = sizeof(hold_event);
                        const workerlet_result hold_res =
                            workerlet_worker_next_event(worker, &hold_event);
                        if (hold_res == WORKERLET_OK) {
                            if (hold_event.type != WORKERLET_EVENT_REQUEST_CREDIT) {
                                fail("worker sent response event while stream credit held at zero");
                            }
                            continue;
                        }
                        if (hold_res != WORKERLET_WOULD_BLOCK) {
                            fail("credit-stall hold next_event failed");
                        }
                        workerlet_pollfd hold_fd = {};
                        hold_fd.fd = workerlet_worker_fd(worker);
                        hold_fd.events =
                            POLLIN | (hold_flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
                        workerlet::win32::workerlet_poll(&hold_fd, 1, 10);
                    }
                    ++stalls;
                    require_result(workerlet_worker_grant_response_credit(
                                       worker, request_id, static_cast<uint32_t>(kWindow)),
                                   "restore credit window");
                    allowed_bytes += kWindow;
                }
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_END) {
                if (!received_head || received_bytes != kTotal || stalls != kExpectedStalls) {
                    fail("unexpected RESPONSE_END count or stall count in credit-stall probe");
                }
                return;
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                fail(std::string("worker error in credit-stall probe: ") +
                     std::string(reinterpret_cast<const char*>(event.payload.data),
                                 event.payload.size));
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited during credit-stall probe");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string("credit-stall probe event: ") + workerlet_result_string(result));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("timed out waiting for credit-stall probe completion");
        }

        workerlet_pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 50);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 5) {
        fail("expected worker path, JavaScript fixture path, optional mode and source name");
    }
    const std::string mode = argc >= 4 ? argv[3] : "surface";
    const bool hostname_egress = mode == "fetch-hostname-egress";
    const bool address_explicit_deny = mode == "fetch-address-explicit-deny";
    const bool exit_fixture = mode == "exit-cleared-timer" || mode == "exit-retained-timer" ||
                              mode == "exit-poisoned-timer" || mode == "exit-gc-cycle" ||
                              mode == "exit-denied-empty" || mode == "exit-denied-known" ||
                              mode == "exit-denied-stream";
    LocalHttpServer* server =
        mode == "fetch" || hostname_egress || address_explicit_deny ? new LocalHttpServer() : NULL;
    std::string request_url =
        server ? server->application_url(hostname_egress || address_explicit_deny ? "localhost"
                                                                                  : "127.0.0.1")
               : "https://example.test/integration";
    if (exit_fixture)
        request_url = "https://example.test/" + mode;
    if (mode == "fetch-host-denied") {
        request_url = "https://example.test/fetch?"
                      "target=http%3A%2F%2Fnot-authorized.invalid%3A80%2Fdata";
    } else if (mode == "fetch-protected-denied") {
        request_url = "https://example.test/fetch?"
                      "target=http%3A%2F%2F127.0.0.1%3A80%2Fdata";
    }
    const std::string bundle = read_file(argv[2]);

    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = argv[1];
    if (mode == "stream-response-adversarial") {
        config.initial_stream_window = 4096;
    }

    // Frozen RED: the app layer cannot make the fused request-end bridge
    // fail (tjs:internal/* is capability-forbidden for apps and the
    // bootstrap requestEnd early-returns for bodyless requests), so the
    // failure is injected through the host-provided capability-policy
    // environment snapshot. The test asserts the fused begin propagates it
    // (fail closed) — reverting the propagation in the fused path must fail
    // this test.
    workerlet_env_entry fail_end_entry;
    workerlet_permission_rule fail_end_rule;
    workerlet_capability_policy fail_end_policy;
    const char* const fail_end_modules[] = {"workerlet:env"};
    if (mode == "bodyless-end-failure") {
        workerlet_env_entry_init(&fail_end_entry);
        fail_end_entry.name = "WORKERLET_TEST_FAIL_REQUEST_END_BRIDGE";
        fail_end_entry.value = "1";

        workerlet_permission_rule_init(&fail_end_rule);
        fail_end_rule.permission = WORKERLET_PERMISSION_ENV;
        fail_end_rule.action = WORKERLET_PERMISSION_ALLOW;
        fail_end_rule.resource = "WORKERLET_TEST_FAIL_REQUEST_END_BRIDGE";
        fail_end_rule.rule_id = 1;

        workerlet_capability_policy_init(&fail_end_policy);
        fail_end_policy.allowed_modules = fail_end_modules;
        fail_end_policy.allowed_module_count = 1;
        fail_end_policy.rules = &fail_end_rule;
        fail_end_policy.rule_count = 1;
        fail_end_policy.env_entries = &fail_end_entry;
        fail_end_policy.env_entry_count = 1;
        config.capability_policy = &fail_end_policy;
    }
    LoopbackEgressPolicy egress_policy;
    workerlet_egress_rule hostname_rules[3];
    workerlet_egress_policy hostname_policy;
    if (mode == "fetch") {
        egress_policy.attach(&config);
    } else if (hostname_egress || address_explicit_deny) {
        workerlet_egress_policy_init(&hostname_policy);
        hostname_policy.default_action = WORKERLET_EGRESS_DENY;

        workerlet_egress_rule_init(&hostname_rules[0]);
        hostname_rules[0].action = WORKERLET_EGRESS_ALLOW;
        hostname_rules[0].target = "localhost";
        hostname_rules[0].port_start = server->port();
        hostname_rules[0].port_end = server->port();

        hostname_policy.rules = hostname_rules;
        hostname_policy.rule_count = 1;
        if (address_explicit_deny) {
            workerlet_egress_rule_init(&hostname_rules[1]);
            hostname_rules[1].action = WORKERLET_EGRESS_DENY;
            hostname_rules[1].target = "127.0.0.0/8";
            hostname_rules[1].port_start = server->port();
            hostname_rules[1].port_end = server->port();

            workerlet_egress_rule_init(&hostname_rules[2]);
            hostname_rules[2].action = WORKERLET_EGRESS_DENY;
            hostname_rules[2].target = "::1/128";
            hostname_rules[2].port_start = server->port();
            hostname_rules[2].port_end = server->port();
            hostname_policy.rule_count = 3;
        }
        config.egress_policy = &hostname_policy;
    } else if (mode == "fetch-protected-denied") {
        workerlet_egress_policy_init(&hostname_policy);
        hostname_policy.default_action = WORKERLET_EGRESS_ALLOW;
        config.egress_policy = &hostname_policy;
    }

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "spawn worker");
    const workerlet_result load_result =
        argc == 5
            ? workerlet_worker_load_bundle_named(
                  worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size(), argv[4])
            : workerlet_worker_load_bundle(worker, reinterpret_cast<const uint8_t*>(bundle.data()),
                                           bundle.size());
    require_result(load_result, "load bundle");

    wait_for_ready(worker);

    if (mode == "bodyless-end-failure") {
        bodyless_request_end_failure_fails_closed(worker);
        workerlet_worker_destroy(worker);
        return 0;
    }

    if (mode == "incoming-request-fast-path") {
        static const uint8_t probe_name[] = "X-workerlet-Probe";
        static const uint8_t probe_value[] = " \ttrusted-input\t ";
        static const uint8_t duplicate_name_a[] = "X-Duplicate";
        static const uint8_t duplicate_name_b[] = "x-duplicate";
        static const uint8_t duplicate_value_a[] = "one";
        static const uint8_t duplicate_value_b[] = "two";
        workerlet_header headers[3] = {};
        headers[0].name.data = probe_name;
        headers[0].name.size = sizeof(probe_name) - 1;
        headers[0].value.data = probe_value;
        headers[0].value.size = sizeof(probe_value) - 1;
        headers[1].name.data = duplicate_name_a;
        headers[1].name.size = sizeof(duplicate_name_a) - 1;
        headers[1].value.data = duplicate_value_a;
        headers[1].value.size = sizeof(duplicate_value_a) - 1;
        headers[2].name.data = duplicate_name_b;
        headers[2].name.size = sizeof(duplicate_name_b) - 1;
        headers[2].value.data = duplicate_value_b;
        headers[2].value.size = sizeof(duplicate_value_b) - 1;
        const std::string body = run_request(worker, request_url.c_str(), headers, 3, 1);
        if (body != "{\"probe\":\"trusted-input\","
                    "\"duplicate\":\"one, two\","
                    "\"cloneProbe\":\"trusted-input\"}") {
            fail("incoming Request lost its normalized header");
        }
        if (run_request(worker, "https://example.test/retain", NULL, 0, 2) != "retained") {
            fail("failed to retain incoming Request on fast path");
        }
        const std::string settled_sig =
            run_request(worker, "https://example.test/check-settled-signal", NULL, 0, 3);
        if (settled_sig != "{\"isSignal\":true,\"aborted\":false,\"stable\":true}") {
            fail(std::string("unexpected post-settlement signal behavior: ") + settled_sig);
        }
        const std::string get_thenable =
            run_request(worker, "https://example.test/thenable-plain", NULL, 0, 4, "GET");
        if (get_thenable != "2") {
            fail(std::string("GET plain thenable .then getter read count mismatch: ") +
                 get_thenable);
        }
        const std::string post_thenable =
            run_request(worker, "https://example.test/thenable-plain", NULL, 0, 5, "POST");
        if (post_thenable != "2") {
            fail(std::string("POST plain thenable .then getter read count mismatch: ") +
                 post_thenable);
        }
        const std::string fn_thenable =
            run_request(worker, "https://example.test/thenable-fn", NULL, 0, 6, "GET");
        if (fn_thenable != "2") {
            fail(std::string("GET function thenable .then getter read count mismatch: ") +
                 fn_thenable);
        }
        const std::string post_fn_thenable =
            run_request(worker, "https://example.test/thenable-fn", NULL, 0, 7, "POST");
        if (post_fn_thenable != "2") {
            fail(std::string("POST function thenable .then getter read count mismatch: ") +
                 post_fn_thenable);
        }
        const std::string get_res_thenable =
            run_request(worker, "https://example.test/thenable-response", NULL, 0, 8, "GET");
        if (get_res_thenable != "resolved:2") {
            fail(std::string("GET Response thenable .then getter read count mismatch: ") +
                 get_res_thenable);
        }
        const std::string post_res_thenable =
            run_request(worker, "https://example.test/thenable-response", NULL, 0, 9, "POST");
        if (post_res_thenable != "resolved:2") {
            fail(std::string("POST Response thenable .then getter read count mismatch: ") +
                 post_res_thenable);
        }
        const std::string get_sub_thenable =
            run_request(worker, "https://example.test/thenable-subclass", NULL, 0, 10, "GET");
        if (get_sub_thenable != "subclass:2") {
            fail(std::string("GET Response subclass thenable .then read count mismatch: ") +
                 get_sub_thenable);
        }
        const std::string post_sub_thenable =
            run_request(worker, "https://example.test/thenable-subclass", NULL, 0, 11, "POST");
        if (post_sub_thenable != "subclass:2") {
            fail(std::string("POST Response subclass thenable .then read count mismatch: ") +
                 post_sub_thenable);
        }
        if (run_request(worker, "https://example.test/nonfn-then-response", NULL, 0, 12, "GET") !=
            "kept") {
            fail("GET Response with non-function then getter failed");
        }
        const std::string nonfn_after_get =
            run_request(worker, "https://example.test/nonfn-then-count", NULL, 0, 13, "GET");
        if (nonfn_after_get != "1") {
            fail(std::string("GET Response non-function .then read count mismatch: ") +
                 nonfn_after_get);
        }
        if (run_request(worker, "https://example.test/nonfn-then-response", NULL, 0, 14, "POST") !=
            "kept") {
            fail("POST Response with non-function then getter failed");
        }
        const std::string nonfn_after_post =
            run_request(worker, "https://example.test/nonfn-then-count", NULL, 0, 15, "GET");
        if (nonfn_after_post != "2") {
            fail(std::string("POST Response non-function .then read count mismatch: ") +
                 nonfn_after_post);
        }
        const std::string get_plain_err =
            run_request_expect_error(worker, 16, "https://example.test/then-throws-plain", "GET");
        const std::string post_plain_err =
            run_request_expect_error(worker, 17, "https://example.test/then-throws-plain", "POST");
        if (!contains(get_plain_err, "plain-then-boom") ||
            !contains(post_plain_err, "plain-then-boom")) {
            fail("plain thenable getter throw mismatch: GET=" + get_plain_err +
                 " POST=" + post_plain_err);
        }
        const std::string get_res_err = run_request_expect_error(
            worker, 18, "https://example.test/then-throws-response", "GET");
        const std::string post_res_err = run_request_expect_error(
            worker, 19, "https://example.test/then-throws-response", "POST");
        if (!contains(get_res_err, "response-then-boom") ||
            !contains(post_res_err, "response-then-boom")) {
            fail("Response thenable getter throw mismatch: GET=" + get_res_err +
                 " POST=" + post_res_err);
        }
        const std::string get_sub_err = run_request_expect_error(
            worker, 20, "https://example.test/then-throws-subclass", "GET");
        const std::string post_sub_err = run_request_expect_error(
            worker, 21, "https://example.test/then-throws-subclass", "POST");
        if (!contains(get_sub_err, "subclass-then-boom") ||
            !contains(post_sub_err, "subclass-then-boom")) {
            fail("Response subclass thenable getter throw mismatch: GET=" + get_sub_err +
                 " POST=" + post_sub_err);
        }
        if (run_request(worker, "https://example.test/health", NULL, 0, 22, "GET") != "healthy") {
            fail("worker unhealthy after throwing .then getters");
        }
        // Fulfilled & pending Promise subclass Symbol.species parity (GET vs POST)
        if (run_request(worker, "https://example.test/promise-subclass-fulfilled", NULL, 0, 23,
                        "GET") != "sub-fulfilled" ||
            run_request(worker, "https://example.test/promise-subclass-reads", NULL, 0, 24,
                        "GET") != "1") {
            fail("GET fulfilled Promise subclass Symbol.species getter count mismatch");
        }
        if (run_request(worker, "https://example.test/promise-subclass-fulfilled", NULL, 0, 25,
                        "POST") != "sub-fulfilled" ||
            run_request(worker, "https://example.test/promise-subclass-reads", NULL, 0, 26,
                        "GET") != "1") {
            fail("POST fulfilled Promise subclass Symbol.species getter count mismatch");
        }
        if (run_request(worker, "https://example.test/promise-subclass-pending", NULL, 0, 27,
                        "GET") != "sub-pending" ||
            run_request(worker, "https://example.test/promise-subclass-reads", NULL, 0, 28,
                        "GET") != "1") {
            fail("GET pending Promise subclass Symbol.species getter count mismatch");
        }
        if (run_request(worker, "https://example.test/promise-subclass-pending", NULL, 0, 29,
                        "POST") != "sub-pending" ||
            run_request(worker, "https://example.test/promise-subclass-reads", NULL, 0, 30,
                        "GET") != "1") {
            fail("POST pending Promise subclass Symbol.species getter count mismatch");
        }
        const std::string get_sub_sp_err = run_request_expect_error(
            worker, 31, "https://example.test/promise-subclass-fulfilled-throws", "GET");
        const std::string post_sub_sp_err = run_request_expect_error(
            worker, 32, "https://example.test/promise-subclass-fulfilled-throws", "POST");
        if (!contains(get_sub_sp_err, "sub-species-boom") ||
            !contains(post_sub_sp_err, "sub-species-boom")) {
            fail("fulfilled Promise subclass throwing Symbol.species mismatch: GET=" +
                 get_sub_sp_err + " POST=" + post_sub_sp_err);
        }
        const std::string get_sub_sp_pend_err = run_request_expect_error(
            worker, 33, "https://example.test/promise-subclass-pending-throws", "GET");
        const std::string post_sub_sp_pend_err = run_request_expect_error(
            worker, 34, "https://example.test/promise-subclass-pending-throws", "POST");
        if (!contains(get_sub_sp_pend_err, "sub-species-boom") ||
            !contains(post_sub_sp_pend_err, "sub-species-boom")) {
            fail("pending Promise subclass throwing Symbol.species mismatch: GET=" +
                 get_sub_sp_pend_err + " POST=" + post_sub_sp_pend_err);
        }
        // Ordinary fulfilled Promise with own constructor getter (counting & throwing)
        if (run_request(worker, "https://example.test/promise-own-ctor-fulfilled", NULL, 0, 35,
                        "GET") != "own-ctor-ok" ||
            run_request(worker, "https://example.test/promise-own-ctor-reads", NULL, 0, 36,
                        "GET") != "1") {
            fail("GET ordinary fulfilled Promise own constructor getter count mismatch");
        }
        if (run_request(worker, "https://example.test/promise-own-ctor-fulfilled", NULL, 0, 37,
                        "POST") != "own-ctor-ok" ||
            run_request(worker, "https://example.test/promise-own-ctor-reads", NULL, 0, 38,
                        "GET") != "1") {
            fail("POST ordinary fulfilled Promise own constructor getter count mismatch");
        }
        const std::string get_own_ctor_err = run_request_expect_error(
            worker, 39, "https://example.test/promise-own-ctor-throws", "GET");
        const std::string post_own_ctor_err = run_request_expect_error(
            worker, 40, "https://example.test/promise-own-ctor-throws", "POST");
        if (!contains(get_own_ctor_err, "own-ctor-boom") ||
            !contains(post_own_ctor_err, "own-ctor-boom")) {
            fail("ordinary fulfilled Promise throwing own constructor mismatch: GET=" +
                 get_own_ctor_err + " POST=" + post_own_ctor_err);
        }
        // Ordinary fulfilled Promise with modified Promise[Symbol.species] (counting & throwing)
        if (run_request(worker, "https://example.test/promise-global-species-fulfilled", NULL, 0,
                        41, "GET") != "global-species-ok") {
            fail("GET modified Promise[Symbol.species] request failed");
        }
        const std::string get_glob_reads = run_request(
            worker, "https://example.test/promise-global-species-restore", NULL, 0, 42, "GET");
        if (get_glob_reads != "1") {
            fail("GET modified Promise[Symbol.species] getter read count mismatch: " +
                 get_glob_reads);
        }
        if (run_request(worker, "https://example.test/promise-global-species-fulfilled", NULL, 0,
                        43, "POST") != "global-species-ok") {
            fail("POST modified Promise[Symbol.species] request failed");
        }
        const std::string post_glob_reads = run_request(
            worker, "https://example.test/promise-global-species-restore", NULL, 0, 44, "GET");
        if (post_glob_reads != "1") {
            fail("POST modified Promise[Symbol.species] getter read count mismatch: " +
                 post_glob_reads);
        }
        const std::string get_glob_sp_err = run_request_expect_error(
            worker, 45, "https://example.test/promise-global-species-throws", "GET");
        const std::string get_glob_throw_reads = run_request(
            worker, "https://example.test/promise-global-species-restore", NULL, 0, 46, "GET");
        if (get_glob_throw_reads != "1" || !contains(get_glob_sp_err, "global-species-boom")) {
            fail("GET throwing Promise[Symbol.species] mismatch: reads=" + get_glob_throw_reads +
                 " err=" + get_glob_sp_err);
        }
        const std::string post_glob_sp_err = run_request_expect_error(
            worker, 47, "https://example.test/promise-global-species-throws", "POST");
        const std::string post_glob_throw_reads = run_request(
            worker, "https://example.test/promise-global-species-restore", NULL, 0, 48, "GET");
        if (post_glob_throw_reads != "1" || !contains(post_glob_sp_err, "global-species-boom")) {
            fail("POST throwing Promise[Symbol.species] mismatch: reads=" + post_glob_throw_reads +
                 " err=" + post_glob_sp_err);
        }
        // Detached-prototype Promise (fulfilled & pending) must follow public `then`
        // identically on GET and POST (delivering "public", never "inner").
        const std::string get_det_ful = run_request(
            worker, "https://example.test/promise-detached-proto-fulfilled", NULL, 0, 49, "GET");
        const std::string post_det_ful = run_request(
            worker, "https://example.test/promise-detached-proto-fulfilled", NULL, 0, 50, "POST");
        if (get_det_ful != "public" || post_det_ful != "public") {
            fail("detached-prototype fulfilled Promise body mismatch: GET=" + get_det_ful +
                 " POST=" + post_det_ful);
        }
        const std::string get_det_pend = run_request(
            worker, "https://example.test/promise-detached-proto-pending", NULL, 0, 51, "GET");
        const std::string post_det_pend = run_request(
            worker, "https://example.test/promise-detached-proto-pending", NULL, 0, 52, "POST");
        if (get_det_pend != "public" || post_det_pend != "public") {
            fail("detached-prototype pending Promise body mismatch: GET=" + get_det_pend +
                 " POST=" + post_det_pend);
        }
        const std::string get_det_err = run_request_expect_error(
            worker, 53, "https://example.test/promise-detached-proto-throws", "GET");
        const std::string post_det_err = run_request_expect_error(
            worker, 54, "https://example.test/promise-detached-proto-throws", "POST");
        if (!contains(get_det_err, "detached-then-boom") ||
            !contains(post_det_err, "detached-then-boom")) {
            fail("detached-prototype throwing then mismatch: GET=" + get_det_err +
                 " POST=" + post_det_err);
        }
        const std::string get_null_proto_err =
            run_request_expect_error(worker, 55, "https://example.test/promise-null-proto", "GET");
        const std::string post_null_proto_err =
            run_request_expect_error(worker, 56, "https://example.test/promise-null-proto", "POST");
        if (!contains(get_null_proto_err, "must return a Response") ||
            !contains(post_null_proto_err, "must return a Response")) {
            fail("null-prototype Promise error mismatch: GET=" + get_null_proto_err +
                 " POST=" + post_null_proto_err);
        }
        const std::string get_hi = run_request(
            worker, "https://example.test/promise-custom-has-instance", NULL, 0, 57, "GET");
        const std::string get_hi_calls = run_request(
            worker, "https://example.test/promise-custom-has-instance-restore", NULL, 0, 58, "GET");
        const std::string post_hi = run_request(
            worker, "https://example.test/promise-custom-has-instance", NULL, 0, 59, "POST");
        const std::string post_hi_calls = run_request(
            worker, "https://example.test/promise-custom-has-instance-restore", NULL, 0, 60, "GET");
        if (get_hi != "custom-hasinstance" || post_hi != "custom-hasinstance" ||
            get_hi_calls != "1" || post_hi_calls != "1") {
            fail("custom Promise[Symbol.hasInstance] mismatch: GET=" + get_hi + "(" + get_hi_calls +
                 ") POST=" + post_hi + "(" + post_hi_calls + ")");
        }
        uint64_t classification_id = 61;
        for (const char* route : {"response-promise-parent", "response-promise-instance"}) {
            for (const char* method : {"GET", "POST"}) {
                const std::string url = std::string("https://example.test/") + route;
                const auto error =
                    run_request_expect_error(worker, classification_id++, url.c_str(), method);
                if (!contains(error, "TypeError: Promise object expected")) {
                    fail(std::string(method) + " " + route +
                         " returned unexpected error: " + error);
                }
                if (run_request(worker, "https://example.test/restore-response-classification",
                                NULL, 0, classification_id++, "GET") != "restored") {
                    fail("Response classification was not restored");
                }
            }
        }
        require_clean_exit(worker);
        return 0;
    }

    if (mode == "invalid-request-header-name") {
        static const uint8_t name[] = "bad name";
        static const uint8_t value[] = "value";
        invalid_request_header_fails_closed(worker, name, sizeof(name) - 1, value,
                                            sizeof(value) - 1);
        workerlet_worker_destroy(worker);
        return 0;
    }

    if (mode == "invalid-request-header-value") {
        static const uint8_t name[] = "x-value";
        static const uint8_t value[] = "one\r\ntwo";
        invalid_request_header_fails_closed(worker, name, sizeof(name) - 1, value,
                                            sizeof(value) - 1);
        workerlet_worker_destroy(worker);
        return 0;
    }

    if (mode == "stream-response-adversarial") {
        const std::string body1 =
            run_request(worker, "https://example.test/case-default-getter-detach", NULL, 0, 1);
        if (body1 != "alpha-bravo-charlie") {
            fail(std::string("unexpected default-getter-detach body: ") + body1);
        }
        const std::string body2 =
            run_request(worker, "https://example.test/case-byte-getter-detach", NULL, 0, 2);
        if (body2 != "delta-echo") {
            fail(std::string("unexpected byte-getter-detach body: ") + body2);
        }
        run_request_expect_error(worker, 3, "https://example.test/case-status-text-detach");
        const std::string triggers =
            run_request(worker, "https://example.test/case-verify-triggers", NULL, 0, 4);
        if (triggers != "{\"defaultInstalled\":true,\"defaultCalls\":1,\"defaultDetached\":true,"
                        "\"byteInstalled\":true,\"byteCalls\":1,\"byteDetached\":true,"
                        "\"statusTextCalls\":1,\"statusTextDetached\":true,"
                        "\"thenAccessorReads\":0}") {
            fail(std::string("adversarial stream triggers did not fire: ") + triggers);
        }
        const std::string body5 =
            run_request(worker, "https://example.test/case-empty-closed", NULL, 0, 5);
        if (!body5.empty()) {
            fail(std::string("unexpected empty-closed body: ") + body5);
        }
        const std::string body6 =
            run_request(worker, "https://example.test/case-empty-byte-closed", NULL, 0, 6);
        if (!body6.empty()) {
            fail(std::string("unexpected empty-byte-closed body: ") + body6);
        }
        run_request_credit_stall_probe(worker, 7, "https://example.test/case-multi-chunk-credit");
        // R3-1 regression: transparent Promise.prototype.then accessor must
        // preserve synchronous unwrap ordering (first-before) and single getter
        // observation across both GET and POST, and throwing accessors must
        // fail cleanly with the application error.
        const std::string get_then_data =
            run_request(worker, "https://example.test/case-then-data-timing", NULL, 0, 8, "GET");
        const std::string post_then_data =
            run_request(worker, "https://example.test/case-then-data-timing", NULL, 0, 9, "POST");
        const std::string get_then_acc = run_request(
            worker, "https://example.test/case-then-accessor-timing", NULL, 0, 10, "GET");
        const std::string get_then_reads =
            run_request(worker, "https://example.test/case-last-then-reads", NULL, 0, 11, "GET");
        const std::string post_then_acc = run_request(
            worker, "https://example.test/case-then-accessor-timing", NULL, 0, 12, "POST");
        const std::string post_then_reads =
            run_request(worker, "https://example.test/case-last-then-reads", NULL, 0, 13, "GET");
        if (get_then_data != "first-before" || post_then_data != "first-before" ||
            get_then_acc != "first-before" || post_then_acc != "first-before") {
            fail("stream Promise.prototype.then timing mismatch: data(GET=" + get_then_data +
                 ",POST=" + post_then_data + ") accessor(GET=" + get_then_acc +
                 ",POST=" + post_then_acc + ")");
        }
        if (get_then_reads != "1" || post_then_reads != "1") {
            fail("expected exact per-method Promise.prototype.then accessor read count 1: GET=" +
                 get_then_reads + " POST=" + post_then_reads);
        }
        const std::string triggers_after =
            run_request(worker, "https://example.test/case-verify-triggers", NULL, 0, 14);
        if (triggers_after !=
            "{\"defaultInstalled\":true,\"defaultCalls\":1,\"defaultDetached\":true,"
            "\"byteInstalled\":true,\"byteCalls\":1,\"byteDetached\":true,"
            "\"statusTextCalls\":1,\"statusTextDetached\":true,"
            "\"thenAccessorReads\":2}") {
            fail(std::string("unexpected triggers_after JSON: ") + triggers_after);
        }
        const std::string get_then_err = run_request_expect_error(
            worker, 15, "https://example.test/case-then-accessor-throws", "GET");
        const std::string post_then_err = run_request_expect_error(
            worker, 16, "https://example.test/case-then-accessor-throws", "POST");
        if (!contains(get_then_err, "boom-stream-then-getter") ||
            !contains(post_then_err, "boom-stream-then-getter")) {
            fail("throwing Promise.prototype.then accessor mismatch: GET=" + get_then_err +
                 " POST=" + post_then_err);
        }
        // R4-4 regression: ReadableStreamDefaultReader.prototype.read accessors
        // must preserve exact JS evaluation order, single getter observation,
        // and full body bytes ("AB") across GET and POST; throwing accessors
        // on getReader / read must propagate the application error cleanly.
        uint64_t next_id = 17;
        for (const char* method : {"GET", "POST"}) {
            const std::string plain_body = run_request(
                worker, "https://example.test/case-reader-read-plain", NULL, 0, next_id++, method);
            const std::string plain_obs =
                run_request(worker, "https://example.test/case-reader-read-observed", NULL, 0,
                            next_id++, "GET");
            if (plain_body != "AB" || plain_obs != "0") {
                fail(std::string("reader.read plain mismatch (") + method +
                     "): body=" + plain_body + " hits=" + plain_obs);
            }
            const std::string transp_body =
                run_request(worker, "https://example.test/case-reader-read-transparent", NULL, 0,
                            next_id++, method);
            const std::string transp_obs =
                run_request(worker, "https://example.test/case-reader-read-observed", NULL, 0,
                            next_id++, "GET");
            if (transp_body != "AB" || transp_obs != "1") {
                fail(std::string("reader.read transparent accessor mismatch (") + method +
                     "): body=" + transp_body + " hits=" + transp_obs);
            }
            const std::string deco_body =
                run_request(worker, "https://example.test/case-reader-read-decorated", NULL, 0,
                            next_id++, method);
            const std::string deco_obs =
                run_request(worker, "https://example.test/case-reader-read-observed", NULL, 0,
                            next_id++, "GET");
            if (deco_body != "AB" || deco_obs != "1") {
                fail(std::string("reader.read decorated accessor mismatch (") + method +
                     "): body=" + deco_body + " hits=" + deco_obs);
            }
            const std::string read_err = run_request_expect_error(
                worker, next_id++, "https://example.test/case-reader-read-throws", method);
            if (!contains(read_err, "boom-reader-read-getter")) {
                fail(std::string("throwing reader.read accessor mismatch (") + method +
                     "): " + read_err);
            }
            const std::string reader_error = run_request_expect_error(
                worker, next_id++, "https://example.test/case-null-reader", method);
            if (!contains(reader_error, "TypeError") || contains(reader_error, "[uninitialized]")) {
                fail(std::string("null stream reader (") + method + "): " + reader_error);
            }
            const std::string gr_err = run_request_expect_error(
                worker, next_id++, "https://example.test/case-get-reader-throws", method);
            const std::string gr_obs =
                run_request(worker, "https://example.test/case-reader-read-observed", NULL, 0,
                            next_id++, "GET");
            if (!contains(gr_err, "boom-get-reader-getter") || gr_obs != "0") {
                fail(std::string("throwing getReader accessor mismatch (") + method +
                     "): err=" + gr_err + " readHits=" + gr_obs);
            }
            // Callable non-Promise returned from reader.read() must throw
            // TypeError without observing Promise.prototype.then (typeof fn !== 'object').
            const std::string call_plain_err = run_request_expect_error(
                worker, next_id++, "https://example.test/case-callable-read-plain", method);
            const std::string call_plain_obs =
                run_request(worker, "https://example.test/case-callable-then-observed", NULL, 0,
                            next_id++, "GET");
            if (!contains(call_plain_err, "TypeError: Promise object expected") ||
                call_plain_obs != "0") {
                fail(std::string("callable read plain mismatch (") + method +
                     "): err=" + call_plain_err + " thenHits=" + call_plain_obs);
            }
            const std::string call_acc_err = run_request_expect_error(
                worker, next_id++, "https://example.test/case-callable-read-then-accessor", method);
            const std::string call_acc_obs =
                run_request(worker, "https://example.test/case-callable-then-observed", NULL, 0,
                            next_id++, "GET");
            if (!contains(call_acc_err, "TypeError: Promise object expected") ||
                call_acc_obs != "0") {
                fail(std::string("callable read accessor mismatch (") + method +
                     "): err=" + call_acc_err + " thenHits=" + call_acc_obs);
            }
        }
        // R5 Cut 4 regressions: native fast default ReadableStream contracts,
        // Promise.prototype.then accessor observance, and non-Uint8Array error fallback.
        const std::string fs_contracts = run_request(
            worker, "https://example.test/case-fast-stream-contracts", NULL, 0, next_id++, "GET");
        if (fs_contracts != "fast-stream-contracts-ok") {
            fail(std::string("fast-stream contracts failed: ") + fs_contracts);
        }
        for (const char* method : {"GET", "POST"}) {
            const std::string ft_body =
                run_request(worker, "https://example.test/case-fast-stream-then-accessor", NULL, 0,
                            next_id++, method);
            const std::string ft_hits =
                run_request(worker, "https://example.test/case-fast-stream-then-observed", NULL, 0,
                            next_id++, "GET");
            if (ft_body != "fast-then" || ft_hits == "0") {
                fail(std::string("fast-stream then accessor mismatch (") + method +
                     "): body=" + ft_body + " hits=" + ft_hits);
            }
            const std::string bad_chunk_err = run_request_expect_error(
                worker, next_id++, "https://example.test/case-fast-stream-bad-chunk", method);
            if (!contains(bad_chunk_err, "TypeError")) {
                fail(std::string("fast-stream non-Uint8Array chunk did not fail with TypeError (") +
                     method + "): " + bad_chunk_err);
            }
            // FastStream seal / non-extensible contracts (GET & POST):
            // sealing stream or controller (or preventing extensions on controller)
            // must still yield full body "AB" and EOF=true via public reader, and
            // streaming IPC framing (flags == 0) when returned as a Response body.
            const std::string seal_stream =
                run_request(worker, "https://example.test/case-fast-stream-seal-stream", NULL, 0,
                            next_id++, method);
            if (seal_stream != "{\"body\":\"AB\",\"eof\":true}") {
                fail(std::string("Object.seal(stream) read mismatch (") + method +
                     "): " + seal_stream);
            }
            const std::string seal_ctrl =
                run_request(worker, "https://example.test/case-fast-stream-seal-controller", NULL,
                            0, next_id++, method);
            if (seal_ctrl != "{\"body\":\"AB\",\"eof\":true}") {
                fail(std::string("Object.seal(controller) read mismatch (") + method +
                     "): " + seal_ctrl);
            }
            const std::string prevent_ext_ctrl =
                run_request(worker, "https://example.test/case-fast-stream-prevent-ext-controller",
                            NULL, 0, next_id++, method);
            if (prevent_ext_ctrl != "{\"body\":\"AB\",\"eof\":true}") {
                fail(std::string("Object.preventExtensions(controller) read mismatch (") + method +
                     "): " + prevent_ext_ctrl);
            }
            uint32_t seal_resp_flags = 0xffffffffu;
            const std::string seal_resp =
                run_request(worker, "https://example.test/case-fast-stream-seal-response", NULL, 0,
                            next_id++, method, &seal_resp_flags);
            if (seal_resp != "AB" || seal_resp_flags != 0u) {
                fail(std::string("sealed FastStream Response mismatch (") + method +
                     "): body=" + seal_resp + " flags=" + std::to_string(seal_resp_flags));
            }
            uint32_t closed_stream_flags = 0xffffffffu;
            const std::string closed_stream =
                run_request(worker, "https://example.test/case-fast-stream-closed-ab", NULL, 0,
                            next_id++, method, &closed_stream_flags);
            if (closed_stream != "AB" || closed_stream_flags != 0u) {
                fail(std::string("closed FastStream IPC framing mismatch (") + method +
                     "): body=" + closed_stream + " flags=" + std::to_string(closed_stream_flags));
            }
            uint32_t fixed_body_flags = 0xffffffffu;
            const std::string fixed_body =
                run_request(worker, "https://example.test/case-fast-stream-fixed-ab", NULL, 0,
                            next_id++, method, &fixed_body_flags);
            if (fixed_body != "AB" || fixed_body_flags != WORKERLET_RESPONSE_HEAD_FLAG_FIXED_BODY) {
                fail(std::string("fixed Response IPC framing mismatch (") + method +
                     "): body=" + fixed_body + " flags=" + std::to_string(fixed_body_flags));
            }
            // FastStream default dictionary prototype lookup regressions (GET & POST):
            // omitted/undefined strategy and underlyingSource default to `{}` inheriting
            // from Object.prototype (highWaterMark, size, start).
            const std::string proto_hwm =
                run_request(worker, "https://example.test/case-fast-stream-proto-hwm", NULL, 0,
                            next_id++, method);
            if (proto_hwm != "{\"plainOmit\":7,\"plainUndef\":7,\"nullOmit\":7,\"nullUndef\":7,"
                             "\"sizePlainDesired\":-2,\"sizeNullDesired\":-2}") {
                fail(std::string("Object.prototype strategy lookup mismatch (") + method +
                     "): " + proto_hwm);
            }
            const std::string proto_start =
                run_request(worker, "https://example.test/case-fast-stream-proto-start", NULL, 0,
                            next_id++, method);
            if (proto_start != "{\"omitStarts\":1,\"undefStarts\":1,\"nullStarts\":0}") {
                fail(std::string("Object.prototype.start lookup mismatch (") + method +
                     "): " + proto_start);
            }
            // Frozen controller read-only desiredSize queries after start() must
            // never mutate/materialize or throw TypeError across GET and POST.
            const std::string frozen_queued =
                run_request(worker, "https://example.test/case-fast-stream-frozen-ctrl-queued",
                            NULL, 0, next_id++, method);
            if (frozen_queued != "[-1,-1,false]") {
                fail(std::string("frozen controller queued desiredSize mismatch (") + method +
                     "): " + frozen_queued);
            }
            const std::string frozen_empty =
                run_request(worker, "https://example.test/case-fast-stream-frozen-ctrl-empty", NULL,
                            0, next_id++, method);
            if (frozen_empty != "[0,0,false,true,\"eof\"]") {
                fail(std::string("frozen controller empty desiredSize mismatch (") + method +
                     "): " + frozen_empty);
            }
            const std::string frozen_open =
                run_request(worker, "https://example.test/case-fast-stream-frozen-ctrl-open", NULL,
                            0, next_id++, method);
            if (frozen_open != "[1,1,false]") {
                fail(std::string("frozen controller open desiredSize mismatch (") + method +
                     "): " + frozen_open);
            }
            const std::string frozen_errored =
                run_request(worker, "https://example.test/case-fast-stream-frozen-ctrl-errored",
                            NULL, 0, next_id++, method);
            if (frozen_errored != "[null,null,false,true,\"original-error\"]") {
                fail(std::string("frozen controller errored desiredSize mismatch (") + method +
                     "): " + frozen_errored);
            }

            // Round 7: real Worker GET & POST check for Object.create(null) response
            // headers, native HeadersIterator, and native URL/URLSearchParamsIterator
            // (both empty query and populated query).
            const uint8_t request_name[] = "x-round7-request";
            const uint8_t response_name[] = "x-round7";
            const uint8_t response_value[] = "ok";
            const workerlet_header marker = {
                {request_name, sizeof(request_name) - 1},
                {reinterpret_cast<const uint8_t*>(method), std::strlen(method)}};
            const workerlet_header expected_header = {{response_name, sizeof(response_name) - 1},
                                                      {response_value, sizeof(response_value) - 1}};
            const std::string markers =
                std::string(",\"requestMarkers\":[[\"x-round7-request\",\"") + method + "\"]]";
            const std::string r7_empty =
                run_request(worker, "https://example.test/case-round7-null-headers-and-iterators",
                            &marker, 1, next_id++, method, nullptr, &expected_header);
            const std::string expected_empty = std::string("{\"method\":\"") + method +
                                               "\",\"query\":[]" + markers + ",\"spSize\":0}";
            if (r7_empty != expected_empty) {
                fail(std::string("round7 empty query mismatch (") + method + "): " + r7_empty);
            }
            const std::string r7_query = run_request(
                worker, "https://example.test/case-round7-null-headers-and-iterators?a=1&b=2",
                &marker, 1, next_id++, method, nullptr, &expected_header);
            const std::string expected_query = std::string("{\"method\":\"") + method +
                                               "\",\"query\":[\"a=1\",\"b=2\"]" + markers +
                                               ",\"spSize\":2}";
            if (r7_query != expected_query) {
                fail(std::string("round7 populated query mismatch (") + method + "): " + r7_query);
            }
            const std::string r7_sp_edge =
                run_request(worker, "https://example.test/case-round7-urlsp-copy-and-live-iter",
                            NULL, 0, next_id++, method);
            const std::string expected_sp_edge =
                std::string("{\"method\":\"") + method +
                "\",\"copyGetter\":[\"call=1\",1],\"copyChanging\":[\"x=1\",1],"
                "\"customNext\":[\"custom=1\",2],\"afterDone\":["
                "{\"value\":[\"a\",\"1\"],\"done\":false},"
                "{\"done\":true},"
                "{\"value\":[\"b\",\"2\"],\"done\":false}],"
                "\"shadowedCall\":[\"x=1\",[\"iter\",\"next\",\"next\"]],"
                "\"innerOrder\":[\"k=after\",[\"key\",\"stringify-key\",\"value\",\"end\"]],"
                "\"wrongArity\":[\"TypeError\",[\"next1\",\"next2\"]],"
                "\"arityThenThrow\":[\"RangeError:next-failed\",[\"next1\",\"next2\"]],"
                "\"elemConv\":[\"pair-fail\",[\"next1\"]],"
                "\"arrayLike\":\"TypeError\","
                "\"valueThrow\":[\"val-boom\",0],"
                "\"pushForward\":[\"x=1\",0],"
                "\"pushThrow\":[\"x=1\",0]}";
            if (r7_sp_edge != expected_sp_edge) {
                fail(std::string("round7 URLSearchParams copy/live-iter mismatch (") + method +
                     "): " + r7_sp_edge);
            }
        }
        require_clean_exit(worker);
        return 0;
    }

    const std::string body = run_request(worker, request_url.c_str());

    if (exit_fixture) {
        if (body != mode)
            fail("exit fixture did not complete the actual response");
        if (mode == "exit-retained-timer" || mode == "exit-poisoned-timer")
            require_retained_timer_exit(worker, mode == "exit-retained-timer");
        else
            require_clean_exit(worker);
        return 0;
    }

    if (mode == "wasm") {
        if (!contains(body, "\"profile\":\"WORKERLET-MIN-2025-subset-v1\"") ||
            !contains(body, "\"passed\":true") || !contains(body, "\"failures\":[]")) {
            fail(std::string("unexpected WebAssembly report: ") + body);
        }
    } else if (mode == "platform") {
        if (!contains(body, "\"profile\":\"WORKERLET-MIN-2025-subset-v1\"") ||
            !contains(body, "\"passed\":true") || !contains(body, "\"failures\":[]")) {
            fail(std::string("unexpected platform contract report: ") + body);
        }
    } else if (mode == "wpt") {
        /*
         * Independently reject a realm that executed no subtests. app.js also
         * guards this via `ranNothing`, but that guard lives in the artifact
         * under test; asserting it here as well means a regression in the
         * fixture cannot turn an empty run into a green test.
         */
        std::string report_error;
        if (!workerlet_test::validate_wpt_success_report(body, &report_error)) {
            fail(std::string("invalid WPT execution evidence: ") + report_error + ": " + body);
        }
        // Retain accepted deviations and their full diagnostics in LastTest.log
        // as well as failures. A green CTest status alone is not the WPT report.
        std::cout << "WPT_REPORT " << body << std::endl;
    } else if (mode == "fetch" || hostname_egress) {
        if (!contains(body, "\"passed\":true") || !contains(body, "\"status\":200") ||
            !contains(body, "\"upstreamHeader\":\"direct-egress\"") ||
            !contains(body, "\"body\":\"workerlet-fetch-ok\"")) {
            fail(std::string("unexpected direct fetch report: ") + body);
        }
    } else if (mode == "fetch-host-denied") {
        if (!contains(body, "not-authorized.invalid:80") || !contains(body, "is not authorized")) {
            fail(std::string("missing host-deny diagnostic: ") + body);
        }
    } else if (mode == "fetch-protected-denied") {
        if (!contains(body, "127.0.0.1:80") || !contains(body, "protected range") ||
            !contains(body, "not explicitly authorized")) {
            fail(std::string("missing protected-address diagnostic: ") + body);
        }
    } else if (address_explicit_deny) {
        if (!contains(body, "denied by an explicit egress rule")) {
            fail(std::string("missing explicit-deny diagnostic: ") + body);
        }
    } else if (mode == "surface") {
        if (!contains(body, "\"profile\":\"WORKERLET-MIN-2025-subset-v1\"") ||
            !contains(body, "\"matches\":true") || !contains(body, "\"missing\":[]") ||
            !contains(body, "\"unexpected\":[]") ||
            !contains(body, "\"userAgent\":\"workerlet-runtime\"") ||
            !contains(body, "\"fetch\":\"function\"") ||
            !contains(body, "\"Request\":\"function\"") ||
            !contains(body, "\"Response\":\"function\"") ||
            !contains(body, "\"ReadableStream\":\"function\"") ||
            !contains(body, "\"crypto\":\"object\"") ||
            !contains(body, "\"Crypto\":\"function\"") ||
            !contains(body, "\"CryptoKey\":\"function\"") ||
            !contains(body, "\"SubtleCrypto\":\"function\"") ||
            !contains(body, "\"performance\":\"object\"") ||
            !contains(body, "\"Performance\":\"function\"") ||
            !contains(body, "\"reportError\":\"function\"") ||
            !contains(body, "\"WebAssembly\":\"object\"")) {
            fail(std::string("unexpected global surface report: ") + body);
        }
    } else {
        fail(std::string("unknown integration test mode: ") + mode);
    }

    if (server && !address_explicit_deny) {
        server->wait();
    }
    delete server;
    require_clean_exit(worker);
    return 0;
}
