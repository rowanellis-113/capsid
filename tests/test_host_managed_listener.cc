// WP-05 PR-09b §9.2: Managed listener data-plane contract. A REAL
// GenerationPool fleet (create_adopted over pre-warmed workers) behind a
// REAL listener bound on loopback, served over raw HTTP/1.1 sockets:
//   - path routing resolves the App through the shared RoutingTable
//     (one atomic snapshot load + pool pin, no re-query);
//   - 404 for a missing /@workerlet/ prefix, 503 for an unrouted App,
//     504 for a worker that never answers;
//   - request-direction body credit (POST echo) and HEAD;
//   - the trusted-header gate: header routing on an untrusted listener
//     fails at bind time, and a trusted listener routes by workerlet-App;
//   - the listener connection ceiling closes excess connections.
//
// The response events travel pool pump → event_sink → listener io thread,
// so every HTTP assert here also pins the pump's event dispatch.

#include "common/win32_compat.h"
#include "host/generation_pool.h"
#include "host/host_config_model.h"
#include "host/managed_listener.h"
#include "host/routing_snapshot.h"
#include "host/worker_event_source.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

#if defined(_WIN32)
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
void close_socket_handle(SocketHandle handle) { closesocket(handle); }
bool is_connection_reset_error() {
    const int err = WSAGetLastError();
    return err == WSAECONNRESET || err == WSAECONNABORTED;
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
void close_socket_handle(SocketHandle handle) { close(handle); }
bool is_connection_reset_error() { return errno == ECONNRESET || errno == EPIPE; }
#endif

using workerlet::host::GenerationPool;
using workerlet::host::GenerationPoolOptions;
using workerlet::host::ListenerConfig;
using workerlet::host::ManagedListener;
using workerlet::host::ManagedListenerOptions;
using workerlet::host::RoutingSnapshot;
using workerlet::host::RoutingTable;
using workerlet::host::WorkerExecutor;
using workerlet::host::WorkerRecoveryPolicy;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "test-host-managed-listener: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

const char* kBundleA = "export default { async fetch(request) {"
                       " return new Response('hello-app-a'); } };\n";
const char* kBundleB = "export default { async fetch(request) {"
                       " return new Response('hello-app-b'); } };\n";
const char* kBundleEcho = "export default { async fetch(request) {"
                          " const text = await request.text();"
                          " return new Response('echo:' + text); } };\n";
const char* kBundleHang = "export default { async fetch(request) {"
                          " await new Promise(() => {}); } };\n";
const char* kBundleBig = "export default { async fetch(request) {"
                         " const body = new Uint8Array(512 * 1024).fill(0x53);"
                         " return new Response(body); } };\n";
const char* kBundleCors = "export default { async fetch(request) {"
                          " return new Response('cors-app', { headers: {"
                          "  'Access-Control-Allow-Origin': 'http://evil.example',"
                          "  'Access-Control-Allow-Credentials': 'true',"
                          "  'Vary': 'Accept-Encoding' } }); } };\n";
const char* kBundleDelayed = "export default { async fetch(request) {"
                             " const url = new URL(request.url);"
                             " const ms = Number(url.searchParams.get('delay') ?? '0');"
                             " if (ms > 0) { await new Promise((r) => setTimeout(r, ms)); }"
                             " return new Response('ok:' + url.searchParams.get('id')); } };\n";
const char* kBundleSse =
    "export default { async fetch(request) {"
    " const url = new URL(request.url);"
    " const hold = Number(url.searchParams.get('hold') ?? '0');"
    " const encoder = new TextEncoder();"
    " const body = new ReadableStream({"
    "  async start(controller) {"
    "   controller.enqueue(encoder.encode('data: open\\n\\n'));"
    "   if (hold > 0) { await new Promise((r) => setTimeout(r, hold)); }"
    "   controller.enqueue(encoder.encode('data: done\\n\\n'));"
    "   controller.close();"
    "  }"
    " });"
    " return new Response(body, { headers: { 'Content-Type': 'text/event-stream' } }); } };\n";

// Spawn/load/flush (NOT yet READY) — the executor factory contract. The
// per-test request timeout lets the 504 gate run fast.
WorkerExecutor::WorkerFactory spawn_factory(const std::string& worker_path,
                                            std::uint32_t request_timeout_ms, const char* bundle) {
    return [worker_path, request_timeout_ms, bundle](workerlet_worker** out,
                                                     std::string* factory_error) -> bool {
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = worker_path.c_str();
        config.request_timeout_ms = request_timeout_ms;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "worker spawn failed";
            return false;
        }
        if (workerlet_worker_load_bundle(worker, reinterpret_cast<const std::uint8_t*>(bundle),
                                         std::char_traits<char>::length(bundle)) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "bundle load failed";
            return false;
        }
        if (workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "bundle flush failed";
            return false;
        }
        *out = worker;
        return true;
    };
}

// The Managed coordinator's warm-up: spawn + load + flush, then consume the
// READY handshake (including the compatibility check) BEFORE adopt.
workerlet_worker* warm_worker(const std::string& worker_path, std::uint32_t request_timeout_ms,
                              const char* bundle) {
    std::string error;
    workerlet_worker* worker = nullptr;
    require(spawn_factory(worker_path, request_timeout_ms, bundle)(&worker, &error),
            "warm worker spawn failed: " + error);
    workerlet::host::WorkerEventSource event_source;
    event_source.set_worker(worker);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    workerlet_event event = {};
    event.struct_size = sizeof(event);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            workerlet_worker_destroy(worker);
            fail("warm worker flush failed before READY");
        }
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_READY) {
                break;
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                const std::string detail(reinterpret_cast<const char*>(event.payload.data),
                                         event.payload.size);
                workerlet_worker_destroy(worker);
                fail("warm worker error before READY: " + (detail.empty() ? "(empty)" : detail));
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                workerlet_worker_destroy(worker);
                fail("warm worker exited before READY");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            workerlet_worker_destroy(worker);
            fail("warm worker event error before READY");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            workerlet_worker_destroy(worker);
            fail("warm worker READY timeout");
        }
        event_source.wait(
            std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(100)));
    }
    const std::string payload(reinterpret_cast<const char*>(event.payload.data),
                              event.payload.size);
    workerlet_build_info info;
    workerlet_build_info_init(&info);
    require(workerlet_runtime_build_info(&info) == WORKERLET_OK &&
                info.compatibility_id != nullptr && payload == info.compatibility_id,
            "warm worker compatibility ID mismatch");
    return worker;
}

WorkerRecoveryPolicy test_policy() {
    WorkerRecoveryPolicy policy;
    policy.max_events = 2;
    policy.window_ms = 60000;
    policy.backoff_initial_ms = 20;
    policy.backoff_maximum_ms = 1000;
    policy.jitter_basis_points = 0;
    policy.stable_reset_ms = 60000;
    policy.replacements_concurrent_per_app = 1;
    return policy;
}

GenerationPoolOptions pool_options(const std::string& worker_path, const std::string& application,
                                   std::uint32_t workers, std::uint32_t request_timeout_ms,
                                   const char* bundle) {
    GenerationPoolOptions options;
    options.application_id = application;
    options.version = "v1";
    options.generation_digest = "sha256:" + std::string(64, application[0]);
    options.workers = workers;
    options.factory = spawn_factory(worker_path, request_timeout_ms, bundle);
    options.recovery = test_policy();
    return options;
}

std::vector<workerlet_worker*> warm_fleet(const std::string& worker_path, std::uint32_t count,
                                          std::uint32_t request_timeout_ms, const char* bundle) {
    std::vector<workerlet_worker*> workers;
    workers.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        workers.push_back(warm_worker(worker_path, request_timeout_ms, bundle));
    }
    return workers;
}

std::shared_ptr<GenerationPool> make_pool(const std::string& worker_path,
                                          const std::string& application, const char* bundle,
                                          std::uint32_t request_timeout_ms) {
    std::string error;
    std::shared_ptr<GenerationPool> pool = GenerationPool::create_adopted(
        pool_options(worker_path, application, 1, request_timeout_ms, bundle),
        warm_fleet(worker_path, 1, request_timeout_ms, bundle), &error);
    require(pool != nullptr, "adopt-create failed: " + error);
    return pool;
}

ListenerConfig path_listener(const std::string& name) {
    ListenerConfig config;
    config.name = name;
    config.tcp = "127.0.0.1:0";
    config.public_scheme = "http";
    config.public_authority = "localhost";
    config.routing.mode = "path";
    return config;
}

// One raw HTTP/1.1 exchange over an existing connection; reads until the
// response body matches Content-Length, until the terminal chunk of a
// chunked body, or until the connection closes.
struct HttpResponse {
    int status = 0;
    std::string body;
    // The raw response head block (for header-level assertions like the
    // CORS stamp).
    std::string head;
    std::int64_t content_length = -1;
    bool chunked = false;
};

void send_raw_request(SocketHandle fd, const std::string& request) {
    std::size_t sent = 0;
    while (sent < request.size()) {
#if defined(_WIN32)
        const int count =
            send(fd, request.data() + sent, static_cast<int>(request.size() - sent), 0);
#else
        const ssize_t count = send(fd, request.data() + sent, request.size() - sent, 0);
#endif
        if (count <= 0) {
            fail("cannot write the HTTP request");
        }
        sent += static_cast<std::size_t>(count);
    }
}

HttpResponse read_http_response(SocketHandle fd) {
    std::string wire;
    char buffer[4096];
    bool done = false;
    bool chunked = false; // the response used Transfer-Encoding: chunked
    std::int64_t content_length = -1;
    std::string chunked_body; // its de-framed body
    while (!done) {
#if defined(_WIN32)
        const int count = recv(fd, buffer, static_cast<int>(sizeof(buffer)), 0);
#else
        const ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
#endif
        if (count < 0) {
            // The connection-ceiling listener closes an excess connection
            // immediately, before reading anything: the client sees an
            // RST with zero bytes received. That is the expected outcome
            // of an over-limit connection, not a response error.
            if (is_connection_reset_error() && wire.empty()) {
                break;
            }
            fail("cannot read the HTTP response");
        }
        if (count == 0) {
            break; // connection closed: everything received is the body
        }
        wire.append(buffer, static_cast<std::size_t>(count));
        const std::string::size_type head_end = wire.find("\r\n\r\n");
        if (head_end == std::string::npos) {
            continue;
        }
        const std::string head = wire.substr(0, head_end);
        std::string::size_type offset = head.find("Content-Length:");
        if (offset == std::string::npos) {
            offset = head.find("content-length:");
        }
        if (offset != std::string::npos) {
            offset += std::string("content-length:").size();
            while (offset < head.size() && head[offset] == ' ') {
                ++offset;
            }
            const std::string::size_type end = head.find("\r\n", offset);
            const std::size_t length = static_cast<std::size_t>(
                std::strtoull(head.substr(offset, end - offset).c_str(), nullptr, 10));
            content_length = static_cast<std::int64_t>(length);
            if (wire.size() >= head_end + 4 + length) {
                wire = wire.substr(0, head_end + 4 + length);
                done = true;
            }
            continue;
        }
        offset = head.find("Transfer-Encoding:");
        if (offset == std::string::npos) {
            offset = head.find("transfer-encoding:");
        }
        if (offset != std::string::npos && head.find("chunked", offset) != std::string::npos) {
            // Walk chunk-size lines and chunk data until the terminal
            // 0-chunk, de-framing the body as we go. The response is
            // complete only once the terminal "0\r\n" and its closing
            // "\r\n" have arrived.
            chunked = true;
            std::string::size_type pos = head_end + 4;
            chunked_body.clear();
            for (;;) {
                const std::string::size_type line_end = wire.find("\r\n", pos);
                if (line_end == std::string::npos) {
                    break; // need more bytes
                }
                const std::string size_field = wire.substr(pos, line_end - pos);
                const std::string::size_type extension = size_field.find(';');
                const std::uint64_t size =
                    std::strtoull(size_field.substr(0, extension).c_str(), nullptr, 16);
                if (size == 0) {
                    if (wire.size() < line_end + 4) {
                        break; // the terminal chunk is not complete yet
                    }
                    done = true;
                    break;
                }
                if (wire.size() < line_end + 2 + size + 2) {
                    break; // need more bytes
                }
                chunked_body.append(wire, line_end + 2, static_cast<std::size_t>(size));
                pos = line_end + 2 + static_cast<std::size_t>(size) + 2;
            }
        }
    }
    HttpResponse response;
    // "HTTP/1.1 200 OK"
    const std::string::size_type code_start = wire.find(' ');
    if (code_start != std::string::npos) {
        response.status = std::atoi(wire.c_str() + code_start + 1);
    }
    const std::string::size_type head_end = wire.find("\r\n\r\n");
    if (head_end != std::string::npos) {
        response.head = wire.substr(0, head_end);
        response.body = chunked ? chunked_body : wire.substr(head_end + 4);
    }
    response.content_length = content_length;
    response.chunked = chunked;
    return response;
}

HttpResponse http_exchange(SocketHandle fd, const std::string& request) {
    send_raw_request(fd, request);
    return read_http_response(fd);
}

void set_socket_recv_timeout(SocketHandle fd, int seconds) {
#if defined(_WIN32)
    const DWORD timeout_ms = static_cast<DWORD>(seconds * 1000);
    require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                       sizeof(timeout_ms)) == 0,
            "cannot set the HTTP receive timeout");
#else
    struct timeval timeout;
    timeout.tv_sec = seconds;
    timeout.tv_usec = 0;
    require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            "cannot set the HTTP receive timeout");
#endif
}

SocketHandle connect_listener(std::uint16_t port) {
    const SocketHandle fd = socket(AF_INET, SOCK_STREAM, 0);
    require(fd != kInvalidSocket, "cannot create the HTTP socket");
    set_socket_recv_timeout(fd, 15);
    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    require(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1,
            "cannot build the loopback address");
    require(connect(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0,
            "cannot connect to the managed listener");
    return fd;
}

SocketHandle connect_listener_v6(std::uint16_t port) {
    const SocketHandle fd = socket(AF_INET6, SOCK_STREAM, 0);
    require(fd != kInvalidSocket, "cannot create the IPv6 HTTP socket");
    set_socket_recv_timeout(fd, 15);
    struct sockaddr_in6 address;
    std::memset(&address, 0, sizeof(address));
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    require(inet_pton(AF_INET6, "::1", &address.sin6_addr) == 1,
            "cannot build the IPv6 loopback address");
    require(connect(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0,
            "cannot connect to the IPv6 managed listener");
    return fd;
}

void test_routes_two_apps(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<GenerationPool> pool_b = make_pool(worker_path, "app-b", kBundleB, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}, {"app-b", pool_b}}));

    ManagedListenerOptions options;
    options.config = path_listener("public");
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "listener start failed: " + error);
    require(listener.bound_port() != 0, "listener bound no port");

    const SocketHandle fd = connect_listener(listener.bound_port());
    const HttpResponse first = http_exchange(fd, "GET /@workerlet/app-a/welcome HTTP/1.1\r\n"
                                                 "Host: localhost\r\n"
                                                 "Connection: keep-alive\r\n\r\n");
    require(first.status == 200 && first.body == "hello-app-a",
            "path routing did not reach app-a (" + std::to_string(first.status) + " '" +
                first.body + "')");
    require(first.content_length == 11 && !first.chunked,
            "managed fixed response was not serialized with Content-Length");
    // Keep-alive: the second request rides the same connection.
    const HttpResponse second = http_exchange(fd, "GET /@workerlet/app-b/ HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Connection: close\r\n\r\n");
    require(second.status == 200 && second.body == "hello-app-b",
            "path routing did not reach app-b (" + std::to_string(second.status) + " '" +
                second.body + "')");
    require(second.content_length == 11 && !second.chunked,
            "managed close response missed fixed serialization");
    close_socket_handle(fd);

    // HEAD consumes the worker body without exposing it.
    const SocketHandle head_fd = connect_listener(listener.bound_port());
    const HttpResponse head = http_exchange(head_fd, "HEAD /@workerlet/app-a/ HTTP/1.1\r\n"
                                                     "Host: localhost\r\n"
                                                     "Connection: close\r\n\r\n");
    require(head.status == 200 && head.body.empty(),
            "HEAD leaked a body (" + std::to_string(head.status) + ")");
    require(head.content_length == 11 && !head.chunked, "managed HEAD missed fixed Content-Length");
    close_socket_handle(head_fd);

    listener.request_stop();
    listener.wait(&error);
    pool_a->stop_and_join();
    pool_b->stop_and_join();
    std::cout << "PASS: listener routes two apps over one path" << std::endl;
}

void test_404_503_504(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<GenerationPool> pool_hang =
        make_pool(worker_path, "app-hang", kBundleHang, 400);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a},
                                             {"app-hang", pool_hang},
                                             // A null pool is a retired
                                             // tombstone (§9.6-6): the App
                                             // name stays routed but no
                                             // pool serves it.
                                             {"app-gone", nullptr}}));

    ManagedListenerOptions options;
    options.config = path_listener("public");
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "listener start failed: " + error);

    // No /@workerlet/ prefix: route-not-found → 404.
    const SocketHandle fd = connect_listener(listener.bound_port());
    const HttpResponse missing_prefix = http_exchange(fd, "GET /welcome HTTP/1.1\r\n"
                                                          "Host: localhost\r\n"
                                                          "Connection: close\r\n\r\n");
    require(missing_prefix.status == 404, "missing /@workerlet/ prefix did not map to 404 (" +
                                              std::to_string(missing_prefix.status) + ")");
    close_socket_handle(fd);

    // App not in the snapshot: the router's 503 point.
    const SocketHandle no_route_fd = connect_listener(listener.bound_port());
    const HttpResponse no_route =
        http_exchange(no_route_fd, "GET /@workerlet/app-absent/ HTTP/1.1\r\n"
                                   "Host: localhost\r\n"
                                   "Connection: close\r\n\r\n");
    require(no_route.status == 503,
            "unrouted App did not map to 503 (" + std::to_string(no_route.status) + ")");
    close_socket_handle(no_route_fd);

    // A retired App keeps its route as a tombstone: 404, never the 503
    // reserved for Apps that were never routed (§9.6-6).
    const SocketHandle retired_fd = connect_listener(listener.bound_port());
    const HttpResponse retired = http_exchange(retired_fd, "GET /@workerlet/app-gone/ HTTP/1.1\r\n"
                                                           "Host: localhost\r\n"
                                                           "Connection: close\r\n\r\n");
    require(retired.status == 404,
            "retired App tombstone did not map to 404 (" + std::to_string(retired.status) + ")");
    close_socket_handle(retired_fd);

    // A worker that never answers: the Runtime request timeout → 504.
    const SocketHandle timeout_fd = connect_listener(listener.bound_port());
    const HttpResponse timeout = http_exchange(timeout_fd, "GET /@workerlet/app-hang/ HTTP/1.1\r\n"
                                                           "Host: localhost\r\n"
                                                           "Connection: close\r\n\r\n");
    require(timeout.status == 504,
            "worker timeout did not map to 504 (" + std::to_string(timeout.status) + ")");
    close_socket_handle(timeout_fd);

    listener.request_stop();
    listener.wait(&error);
    pool_a->stop_and_join();
    pool_hang->stop_and_join();
    std::cout << "PASS: 404/503/504 gates" << std::endl;
}

void test_post_echo_and_ceiling(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_echo =
        make_pool(worker_path, "app-echo", kBundleEcho, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-echo", pool_echo}}));

    ManagedListenerOptions options;
    options.config = path_listener("public");
    options.config.limits.connections = 1;
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "listener start failed: " + error);

    // POST body travels through request credit; the worker echoes it. The
    // first request keeps the connection alive (HTTP/1.1 default), so the
    // ceiling below is deterministic: the session is still counted when the
    // second connection arrives.
    const SocketHandle fd = connect_listener(listener.bound_port());
    const std::string body(64 * 1024, 'x');
    const HttpResponse echo =
        http_exchange(fd, "POST /@workerlet/app-echo/ HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Content-Length: " +
                              std::to_string(body.size()) + "\r\n\r\n" + body);
    require(echo.status == 200 && echo.body == "echo:" + body,
            "POST echo mismatch (status " + std::to_string(echo.status) + ", body " +
                std::to_string(echo.body.size()) + " bytes)");

    // Connection ceiling 1: while the first connection is still open, a
    // second connection is closed without service.
    const SocketHandle ceiling_fd = connect_listener(listener.bound_port());
    const HttpResponse refused = http_exchange(ceiling_fd, "GET /@workerlet/app-echo/ HTTP/1.1\r\n"
                                                           "Host: localhost\r\n"
                                                           "Connection: close\r\n\r\n");
    require(refused.status == 0 && refused.body.empty(),
            "connection ceiling did not close the excess connection");
    close_socket_handle(ceiling_fd);
    close_socket_handle(fd);

    listener.request_stop();
    listener.wait(&error);
    pool_echo->stop_and_join();
    std::cout << "PASS: POST echo + connection ceiling" << std::endl;
}

// WP-09 §13.6: response credit across the managed listener. The worker
// starts each request with a 256 KiB response window (initial_window); a
// body larger than that only arrives if the listener returns credit on
// body frames (early window) and write completions per the FetchRPC
// response-credit contract. Without the return path the
// transfer stalls forever at initial_window bytes — this pins it.
void test_big_response_credit(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool = make_pool(worker_path, "app-big", kBundleBig, 5000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-big", pool}}));

    ManagedListenerOptions options;
    options.config = path_listener("public");
    options.config.limits.connections = 1;
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "listener start failed: " + error);

    const SocketHandle fd = connect_listener(listener.bound_port());
    const HttpResponse big = http_exchange(fd, "GET /@workerlet/app-big/ HTTP/1.1\r\n"
                                               "Host: localhost\r\n"
                                               "Connection: close\r\n\r\n");
    require(big.status == 200 && big.body.size() == 512 * 1024,
            "large response incomplete (status " + std::to_string(big.status) + ", body " +
                std::to_string(big.body.size()) + " bytes, expected 524288)");
    for (std::size_t i = 0; i < big.body.size(); i += 4096) {
        require(big.body[i] == '\x53',
                "large response body content mismatch at " + std::to_string(i));
    }
    close_socket_handle(fd);

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: large response credit" << std::endl;
}

void test_trusted_header_gate(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}}));

    // Untrusted listener configured for header routing: bind must FAIL —
    // the trust boundary is decided at startup, not request time.
    {
        ManagedListenerOptions options;
        options.config = path_listener("edge");
        options.config.routing.mode = "header";
        options.config.trusted = false;
        options.routing = routing;
        ManagedListener listener(options);
        std::string error;
        require(!listener.start(&error), "untrusted header listener started");
        require(!error.empty(), "untrusted header listener gave no error");
    }

    // Trusted listener: header routing resolves the App from workerlet-App.
    {
        ManagedListenerOptions options;
        options.config = path_listener("edge");
        options.config.routing.mode = "header";
        options.config.trusted = true;
        options.routing = routing;
        ManagedListener listener(options);
        std::string error;
        require(listener.start(&error), "trusted listener start failed: " + error);
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse routed = http_exchange(fd, "GET /private/ HTTP/1.1\r\n"
                                                      "Host: localhost\r\n"
                                                      "workerlet-App: app-a\r\n"
                                                      "Connection: close\r\n\r\n");
        require(routed.status == 200 && routed.body == "hello-app-a",
                "header routing did not reach app-a (" + std::to_string(routed.status) + ")");
        close_socket_handle(fd);
        listener.request_stop();
        listener.wait(&error);
    }

    pool_a->stop_and_join();
    std::cout << "PASS: trusted-header gate" << std::endl;
}

// Listener-level CORS: the listener answers browser preflights before
// routing, stamps the matched Origin on every response path, and — when
// configured — owns the Access-Control-* fields on actual responses so the
// App cannot bypass the Host allow-list.
void test_cors_preflight(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<GenerationPool> pool_cors =
        make_pool(worker_path, "app-cors", kBundleCors, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}, {"app-cors", pool_cors}}));

    const auto head_has = [](const std::string& head, const std::string& name) {
        std::string lower;
        lower.reserve(head.size());
        for (const unsigned char c : head) {
            lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
        }
        return lower.find(name) != std::string::npos;
    };

    ManagedListenerOptions options;
    options.config = path_listener("edge");
    options.config.routing.mode = "header";
    options.config.trusted = true;
    options.config.cors.configured = true;
    // Origin scheme/host comparison is ASCII case-insensitive even when an
    // operator preserved mixed-case spelling in host.json.
    options.config.cors.allowed_origins = {"http://LOCALHOST:57694"};
    options.config.cors.allowed_methods = {"GET", "POST"};
    options.config.cors.allowed_headers = {"content-type", "workerlet-app"};
    options.config.cors.max_age_ms = 86400000;
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "cors listener start failed: " + error);

    // Preflight with a matching origin/method/headers: 204 with the
    // full Access-Control-* set, no routing involved.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse preflight =
            http_exchange(fd, "OPTIONS /api/auth/token HTTP/1.1\r\n"
                              "Host: localhost\r\n"
                              "Origin: http://localhost:57694\r\n"
                              "Access-Control-Request-Method: POST\r\n"
                              "Access-Control-Request-Headers: content-type, workerlet-app\r\n"
                              "Connection: close\r\n\r\n");
        require(preflight.status == 204,
                "preflight was not answered with 204 (" + std::to_string(preflight.status) + ")");
        require(head_has(preflight.head, "access-control-allow-origin: http://localhost:57694"),
                "preflight missed the matched Allow-Origin");
        require(head_has(preflight.head, "access-control-allow-methods:"),
                "preflight missed Allow-Methods");
        require(head_has(preflight.head, "access-control-allow-headers:"),
                "preflight missed Allow-Headers");
        require(head_has(preflight.head, "access-control-max-age: 86400"),
                "preflight missed Max-Age");
        close_socket_handle(fd);
    }
    // A disallowed origin: 403 with NO Access-Control-Allow-* field (the
    // browser reports the CORS failure; the listener leaks nothing).
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse denied = http_exchange(fd, "OPTIONS /api/auth/token HTTP/1.1\r\n"
                                                      "Host: localhost\r\n"
                                                      "Origin: http://evil.example\r\n"
                                                      "Access-Control-Request-Method: POST\r\n"
                                                      "Connection: close\r\n\r\n");
        require(denied.status == 403,
                "disallowed preflight was not rejected (" + std::to_string(denied.status) + ")");
        require(!head_has(denied.head, "access-control-allow-origin:"),
                "rejected preflight leaked Allow-Origin");
        require(head_has(denied.head, "vary: origin"), "rejected preflight omitted Vary: Origin");
        close_socket_handle(fd);
    }
    // RFC 9110 §5.3 multi-line Access-Control-Request-Headers: all lines
    // must be inspected, not only the first header field.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse multi_ok =
            http_exchange(fd, "OPTIONS /api/auth/token HTTP/1.1\r\n"
                              "Host: localhost\r\n"
                              "Origin: http://localhost:57694\r\n"
                              "Access-Control-Request-Method: POST\r\n"
                              "Access-Control-Request-Headers: content-type\r\n"
                              "Access-Control-Request-Headers: workerlet-app\r\n"
                              "Connection: close\r\n\r\n");
        require(multi_ok.status == 204, "multi-line allowed preflight headers should succeed (" +
                                            std::to_string(multi_ok.status) + ")");
        close_socket_handle(fd);
    }
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse multi_denied =
            http_exchange(fd, "OPTIONS /api/auth/token HTTP/1.1\r\n"
                              "Host: localhost\r\n"
                              "Origin: http://localhost:57694\r\n"
                              "Access-Control-Request-Method: POST\r\n"
                              "Access-Control-Request-Headers: content-type\r\n"
                              "Access-Control-Request-Headers: x-unauthorized\r\n"
                              "Connection: close\r\n\r\n");
        require(multi_denied.status == 403,
                "multi-line preflight with unauthorized header on second line must be rejected (" +
                    std::to_string(multi_denied.status) + ")");
        require(!head_has(multi_denied.head, "access-control-allow-origin:"),
                "rejected multi-line preflight leaked Allow-Origin");
        close_socket_handle(fd);
    }
    // The actual request is routed normally and the worker response carries
    // the listener-owned Allow-Origin. App-owned CORS headers are replaced,
    // not merged; when allowCredentials is false (default), App-supplied
    // Access-Control-Allow-Credentials is stripped even for an exact allowed
    // origin.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse actual = http_exchange(fd, "GET /private/ HTTP/1.1\r\n"
                                                      "Host: localhost\r\n"
                                                      "Origin: http://localhost:57694\r\n"
                                                      "workerlet-App: app-cors\r\n"
                                                      "Connection: close\r\n\r\n");
        require(actual.status == 200 && actual.body == "cors-app",
                "CORS-stamped request did not reach app-cors (" + std::to_string(actual.status) +
                    ")");
        require(head_has(actual.head, "access-control-allow-origin: http://localhost:57694"),
                "listener-owned Allow-Origin was not stamped");
        require(!head_has(actual.head, "access-control-allow-origin: http://evil.example"),
                "App-owned Allow-Origin bypassed the Host allow-list");
        require(!head_has(actual.head, "access-control-allow-credentials:"),
                "App-owned Allow-Credentials bypassed Host allowCredentials=false");
        require(head_has(actual.head, "vary: accept-encoding, origin"),
                "Vary must merge Origin with the App's tokens");
        close_socket_handle(fd);
    }
    // A disallowed Origin on an actual response: the request still routes,
    // but both App-owned Allow-Origin and credentials are stripped.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse denied = http_exchange(fd, "GET /private/ HTTP/1.1\r\n"
                                                      "Host: localhost\r\n"
                                                      "Origin: http://evil.example\r\n"
                                                      "workerlet-App: app-cors\r\n"
                                                      "Connection: close\r\n\r\n");
        require(denied.status == 200 && denied.body == "cors-app",
                "disallowed-Origin actual request did not route normally");
        require(!head_has(denied.head, "access-control-allow-origin:"),
                "disallowed actual response leaked Allow-Origin");
        require(!head_has(denied.head, "access-control-allow-credentials:"),
                "disallowed actual response leaked Allow-Credentials");
        close_socket_handle(fd);
    }
    // Duplicate Origin is malformed control input and fails 400 before
    // routing.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse duplicate = http_exchange(fd, "GET /private/ HTTP/1.1\r\n"
                                                         "Host: localhost\r\n"
                                                         "Origin: http://localhost:57694\r\n"
                                                         "Origin: http://evil.example\r\n"
                                                         "workerlet-App: app-a\r\n"
                                                         "Connection: close\r\n\r\n");
        require(duplicate.status == 400,
                "duplicate Origin was not rejected (" + std::to_string(duplicate.status) + ")");
        close_socket_handle(fd);
    }

    listener.request_stop();
    listener.wait(&error);
    pool_a->stop_and_join();
    pool_cors->stop_and_join();
    std::cout << "PASS: listener-level CORS preflight and stamping" << std::endl;
}

// Wildcard CORS emits literal "*" without reflecting arbitrary Origin or Vary: Origin,
// and never carries credentials. Exact-origin CORS with allowCredentials: true emits
// Access-Control-Allow-Credentials: true on both preflight and actual responses.
void test_cors_wildcard_credentials(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_cors =
        make_pool(worker_path, "app-cors", kBundleCors, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-cors", pool_cors}}));

    const auto head_has = [](const std::string& head, const std::string& name) {
        std::string lower;
        lower.reserve(head.size());
        for (const unsigned char c : head) {
            lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
        }
        return lower.find(name) != std::string::npos;
    };

    {
        ManagedListenerOptions options;
        options.config = path_listener("wildcard");
        options.config.routing.mode = "header";
        options.config.trusted = true;
        options.config.cors.configured = true;
        options.config.cors.allowed_origins = {"*"};
        options.config.cors.allowed_methods = {"GET"};
        options.config.cors.allowed_headers = {"workerlet-app"};
        options.routing = routing;
        ManagedListener listener(options);
        std::string error;
        require(listener.start(&error), "wildcard cors listener start failed: " + error);

        // 1) Without Origin first, then with Origin: both 200 responses must emit identical
        //    Access-Control-Allow-Origin: * and preserve App Vary without Vary: Origin so a
        //    shared cache never stores two incompatible representations for the same URL.
        for (const char* origin_header : {"", "Origin: not-even-a-url-xyz\r\n"}) {
            const SocketHandle fd = connect_listener(listener.bound_port());
            const HttpResponse actual = http_exchange(fd, std::string("GET /private/ HTTP/1.1\r\n"
                                                                      "Host: localhost\r\n") +
                                                              origin_header +
                                                              "workerlet-App: app-cors\r\n"
                                                              "Connection: close\r\n\r\n");
            close_socket_handle(fd);
            require(actual.status == 200, "wildcard CORS request did not reach the app (" +
                                              std::to_string(actual.status) + ")");
            require(head_has(actual.head, "access-control-allow-origin: *\r\n"),
                    "wildcard CORS 200 did not emit literal '*'");
            require(!head_has(actual.head, "not-even-a-url-xyz"),
                    "wildcard CORS reflected arbitrary unvalidated Origin");
            require(!head_has(actual.head, "access-control-allow-credentials:"),
                    "wildcard CORS leaked Allow-Credentials");
            require(head_has(actual.head, "vary: accept-encoding\r\n"),
                    "wildcard CORS did not preserve App Vary: Accept-Encoding");
            require(!head_has(actual.head, "vary: origin") && !head_has(actual.head, ", origin"),
                    "wildcard CORS unexpectedly partitioned cache on Vary: Origin");
        }

        // 2) Host-synthesized 404 (unrouted path/missing header on path-mode listener) must also
        //    emit consistent literal '*' both without and with Origin.
        ManagedListenerOptions path_opts;
        path_opts.config = path_listener("wildcard-404");
        path_opts.config.cors.configured = true;
        path_opts.config.cors.allowed_origins = {"*"};
        path_opts.config.cors.allowed_methods = {"GET"};
        path_opts.config.cors.allowed_headers = {"x-test"};
        path_opts.routing = routing;
        ManagedListener path_404_listener(path_opts);
        require(path_404_listener.start(&error), "wildcard 404 listener start failed: " + error);
        for (const char* origin_header : {"", "Origin: https://cross.example\r\n"}) {
            const SocketHandle fd = connect_listener(path_404_listener.bound_port());
            const HttpResponse not_found =
                http_exchange(fd, std::string("GET /not-a-workerlet-route HTTP/1.1\r\n"
                                              "Host: localhost\r\n") +
                                      origin_header + "Connection: close\r\n\r\n");
            close_socket_handle(fd);
            require(not_found.status == 404, "wildcard 404 probe did not return 404 (" +
                                                 std::to_string(not_found.status) + ")");
            require(head_has(not_found.head, "access-control-allow-origin: *\r\n"),
                    "wildcard CORS Host-synthesized 404 did not emit literal '*'");
            require(!head_has(not_found.head, "vary: origin"),
                    "wildcard CORS Host-synthesized 404 unexpectedly emitted Vary: Origin");
        }
        path_404_listener.request_stop();
        path_404_listener.wait(&error);

        listener.request_stop();
        listener.wait(&error);
    }

    // Exact-origin credentialed preflight + actual response.
    {
        ManagedListenerOptions options;
        options.config = path_listener("cred");
        options.config.routing.mode = "header";
        options.config.trusted = true;
        options.config.cors.configured = true;
        options.config.cors.allowed_origins = {"https://app.example"};
        options.config.cors.allowed_methods = {"GET"};
        options.config.cors.allowed_headers = {"workerlet-app"};
        options.config.cors.allow_credentials = true;
        options.routing = routing;
        ManagedListener listener(options);
        std::string error;
        require(listener.start(&error), "credentialed cors listener start failed: " + error);

        const SocketHandle fd1 = connect_listener(listener.bound_port());
        const HttpResponse preflight =
            http_exchange(fd1, "OPTIONS /private/ HTTP/1.1\r\n"
                               "Host: localhost\r\n"
                               "Origin: https://app.example\r\n"
                               "Access-Control-Request-Method: GET\r\n"
                               "Access-Control-Request-Headers: workerlet-app\r\n"
                               "Connection: close\r\n\r\n");
        close_socket_handle(fd1);
        require(preflight.status == 204,
                "credentialed preflight failed (" + std::to_string(preflight.status) + ")");
        require(head_has(preflight.head, "access-control-allow-origin: https://app.example\r\n"),
                "credentialed preflight omitted Allow-Origin");
        require(head_has(preflight.head, "access-control-allow-credentials: true\r\n"),
                "credentialed preflight omitted Allow-Credentials: true");
        require(head_has(preflight.head, "vary: origin\r\n"),
                "credentialed preflight omitted Vary: Origin");

        // Actual response when allowCredentials=true: Host emits Allow-Credentials
        // exactly once even when the App also returns Access-Control-Allow-Credentials.
        const SocketHandle fd2 = connect_listener(listener.bound_port());
        const HttpResponse actual_cred = http_exchange(fd2, "GET /private/ HTTP/1.1\r\n"
                                                            "Host: localhost\r\n"
                                                            "Origin: https://app.example\r\n"
                                                            "workerlet-App: app-cors\r\n"
                                                            "Connection: close\r\n\r\n");
        close_socket_handle(fd2);
        require(actual_cred.status == 200 && actual_cred.body == "cors-app",
                "credentialed actual response failed (" + std::to_string(actual_cred.status) + ")");
        require(head_has(actual_cred.head, "access-control-allow-origin: https://app.example\r\n"),
                "credentialed actual response omitted Allow-Origin");
        const std::string lower_cred_head = [&]() {
            std::string s = actual_cred.head;
            for (char& c : s) {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return s;
        }();
        const std::size_t first_cred = lower_cred_head.find("access-control-allow-credentials:");
        require(first_cred != std::string::npos,
                "credentialed actual response omitted Allow-Credentials");
        require(lower_cred_head.find("access-control-allow-credentials:", first_cred + 1) ==
                    std::string::npos,
                "credentialed actual response emitted duplicate Allow-Credentials");

        // Exact-origin allowlist Host-synthesized 404 must always emit Vary: Origin
        // regardless of whether Origin is absent or present (tested in both orderings)
        // so a shared cache never serves a non-CORS 404 to a cross-origin browser fetch.
        ManagedListenerOptions exact_404_opts;
        exact_404_opts.config = path_listener("exact-404");
        exact_404_opts.config.cors.configured = true;
        exact_404_opts.config.cors.allowed_origins = {"https://app.example"};
        exact_404_opts.config.cors.allowed_methods = {"GET"};
        exact_404_opts.config.cors.allowed_headers = {"x-test"};
        exact_404_opts.config.cors.allow_credentials = true;
        exact_404_opts.routing = routing;
        ManagedListener exact_404_listener(exact_404_opts);
        require(exact_404_listener.start(&error),
                "exact-origin 404 listener start failed: " + error);

        const auto check_exact_404 = [&](bool with_origin, const char* order_label) {
            const SocketHandle fd = connect_listener(exact_404_listener.bound_port());
            const HttpResponse not_found =
                http_exchange(fd, std::string("GET /not-a-workerlet-route HTTP/1.1\r\n"
                                              "Host: localhost\r\n") +
                                      (with_origin ? "Origin: https://app.example\r\n" : "") +
                                      "Connection: close\r\n\r\n");
            close_socket_handle(fd);
            require(not_found.status == 404, std::string("exact-origin 404 probe (") + order_label +
                                                 ") did not return 404 (" +
                                                 std::to_string(not_found.status) + ")");
            require(head_has(not_found.head, "vary: origin\r\n"),
                    std::string("exact-origin 404 (") + order_label + ") omitted Vary: Origin");
            if (with_origin) {
                require(head_has(not_found.head,
                                 "access-control-allow-origin: https://app.example\r\n"),
                        std::string("exact-origin 404 (") + order_label + ") omitted Allow-Origin");
                require(head_has(not_found.head, "access-control-allow-credentials: true\r\n"),
                        std::string("exact-origin 404 (") + order_label +
                            ") omitted Allow-Credentials");
            } else {
                require(!head_has(not_found.head, "access-control-allow-origin:"),
                        std::string("exact-origin 404 (") + order_label +
                            ") unexpectedly emitted Allow-Origin without Origin");
                require(!head_has(not_found.head, "access-control-allow-credentials:"),
                        std::string("exact-origin 404 (") + order_label +
                            ") unexpectedly emitted Allow-Credentials without Origin");
            }
        };
        // Ordering A: no Origin first, then allowed Origin.
        check_exact_404(false, "no-origin-first");
        check_exact_404(true, "origin-second");
        // Ordering B: allowed Origin first, then no Origin.
        check_exact_404(true, "origin-first");
        check_exact_404(false, "no-origin-second");

        exact_404_listener.request_stop();
        exact_404_listener.wait(&error);

        listener.request_stop();
        listener.wait(&error);
    }

    pool_cors->stop_and_join();
    std::cout << "PASS: wildcard literal '*' and credentialed preflight CORS" << std::endl;
}

// Audit 2026-12-22 G1: HTTP/1.1 Keep-Alive connection reuse must reset per-request
// CORS state in ListenerSession::read_head() so early 413/431 error responses on
// subsequent requests never inherit the prior request's Allow-Origin/Credentials.
void test_cors_keep_alive_early_error_isolation(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}}));

    const auto head_has = [](const std::string& head, const std::string& needle) {
        std::string lower = head;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        return lower.find(needle) != std::string::npos;
    };

    ManagedListenerOptions options;
    options.config = path_listener("cors-ka-g1");
    options.config.limits.header_bytes = 512;
    options.config.cors.configured = true;
    options.config.cors.allowed_origins = {"https://allowed.example"};
    options.config.cors.allowed_methods = {"GET", "POST"};
    options.config.cors.allowed_headers = {"content-type"};
    options.config.cors.allow_credentials = true;
    options.max_request_body_bytes = 64;
    options.routing = routing;

    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "cors keep-alive listener start failed: " + error);

    // Case 1: Keep-Alive allowed Origin -> subsequent POST exceeding Content-Length (413).
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse r1 = http_exchange(fd, "GET /@workerlet/app-a/ping HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://allowed.example\r\n"
                                                  "Connection: keep-alive\r\n\r\n");
        require(r1.status == 200 && r1.body == "hello-app-a",
                "G1 case1 req1 failed (" + std::to_string(r1.status) + ")");
        require(head_has(r1.head, "access-control-allow-origin: https://allowed.example\r\n") &&
                    head_has(r1.head, "access-control-allow-credentials: true\r\n"),
                "G1 case1 req1 did not emit expected CORS headers: " + r1.head);

        const HttpResponse r2 = http_exchange(fd, "POST /@workerlet/app-a/ping HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://evil.example\r\n"
                                                  "Content-Length: 99999999\r\n"
                                                  "Connection: close\r\n\r\n");
        close_socket_handle(fd);
        require(r2.status == 413, "G1 case1 req2 expected 413, got " + std::to_string(r2.status));
        require(!head_has(r2.head, "access-control-allow-origin:"),
                "G1 case1 req2 leaked prior Access-Control-Allow-Origin: " + r2.head);
        require(!head_has(r2.head, "access-control-allow-credentials:"),
                "G1 case1 req2 leaked prior Access-Control-Allow-Credentials: " + r2.head);
    }

    // Case 2: Keep-Alive allowed Origin -> subsequent chunked POST exceeding body_limit (413).
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse r1 = http_exchange(fd, "GET /@workerlet/app-a/ping HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://allowed.example\r\n"
                                                  "Connection: keep-alive\r\n\r\n");
        require(r1.status == 200 &&
                    head_has(r1.head, "access-control-allow-origin: https://allowed.example\r\n"),
                "G1 case2 req1 failed");

        const std::string big_chunk(128, 'x');
        const HttpResponse r2 = http_exchange(fd, "POST /unrouted-g1 HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://evil.example\r\n"
                                                  "Transfer-Encoding: chunked\r\n"
                                                  "Connection: close\r\n\r\n80\r\n" +
                                                      big_chunk + "\r\n0\r\n\r\n");
        close_socket_handle(fd);
        require(r2.status == 413, "G1 case2 req2 expected 413, got " + std::to_string(r2.status));
        require(!head_has(r2.head, "access-control-allow-origin:"),
                "G1 case2 req2 leaked prior Access-Control-Allow-Origin: " + r2.head);
        require(!head_has(r2.head, "access-control-allow-credentials:"),
                "G1 case2 req2 leaked prior Access-Control-Allow-Credentials: " + r2.head);
    }

    // Case 3: Keep-Alive allowed Origin -> subsequent request exceeding header_bytes (431).
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse r1 = http_exchange(fd, "GET /@workerlet/app-a/ping HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://allowed.example\r\n"
                                                  "Connection: keep-alive\r\n\r\n");
        require(r1.status == 200 &&
                    head_has(r1.head, "access-control-allow-origin: https://allowed.example\r\n"),
                "G1 case3 req1 failed");

        const std::string oversized_header(700, 'a');
        const HttpResponse r2 = http_exchange(fd, "GET /@workerlet/app-a/ping HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Origin: https://evil.example\r\n"
                                                  "X-Big: " +
                                                      oversized_header +
                                                      "\r\n"
                                                      "Connection: close\r\n\r\n");
        close_socket_handle(fd);
        require(r2.status == 431, "G1 case3 req2 expected 431, got " + std::to_string(r2.status));
        require(!head_has(r2.head, "access-control-allow-origin:"),
                "G1 case3 req2 leaked prior Access-Control-Allow-Origin: " + r2.head);
        require(!head_has(r2.head, "access-control-allow-credentials:"),
                "G1 case3 req2 leaked prior Access-Control-Allow-Credentials: " + r2.head);
    }

    listener.request_stop();
    listener.wait(&error);
    pool_a->stop_and_join();
    std::cout << "PASS: CORS keep-alive early 413/431 error isolation (G1)" << std::endl;
}

void test_single_routing(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}}));

    // IPv4 single-app routing mounts at "/" without "/@workerlet/<app>".
    {
        ManagedListenerOptions options;
        options.config.name = "single-v4";
        options.config.tcp = "127.0.0.1:0";
        options.config.routing.mode = "single";
        options.config.routing.single_app = "app-a";
        options.routing = routing;
        ManagedListener listener(options);
        std::string error;
        require(listener.start(&error), "single-mode listener start failed: " + error);
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse reply = http_exchange(fd, "GET /anything/here HTTP/1.1\r\n"
                                                     "Host: localhost\r\n"
                                                     "Connection: close\r\n\r\n");
        require(reply.status == 200 && reply.body == "hello-app-a",
                "single-mode listener did not mount app-a at /");
        close_socket_handle(fd);
        listener.request_stop();
        listener.wait(&error);
    }

    pool_a->stop_and_join();
}

bool ipv6_loopback_available() {
    const SocketHandle fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd != kInvalidSocket) {
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_addr = in6addr_loopback;
        if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
            close_socket_handle(fd);
            return true;
        }
    }
#if defined(_WIN32)
    const int code = WSAGetLastError();
    const bool unavailable =
        code == WSAEAFNOSUPPORT || code == WSAEPROTONOSUPPORT || code == WSAEADDRNOTAVAIL;
#else
    const int code = errno;
    const bool unavailable =
        code == EAFNOSUPPORT || code == EPROTONOSUPPORT || code == EADDRNOTAVAIL;
#endif
    if (fd != kInvalidSocket)
        close_socket_handle(fd);
    if (!unavailable)
        fail("IPv6 loopback probe failed with socket error " + std::to_string(code));
    return false;
}

void test_ipv6_listener(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}}));

    ManagedListenerOptions options;
    options.config.name = "single-v6";
    options.config.tcp = "[::1]:0";
    options.config.routing.mode = "single";
    options.config.routing.single_app = "app-a";
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    if (!listener.start(&error))
        fail("IPv6 listener failed after successful loopback bind: " + error);
    const SocketHandle fd = connect_listener_v6(listener.bound_port());
    const HttpResponse reply = http_exchange(fd, "GET /v6 HTTP/1.1\r\n"
                                                 "Host: [::1]\r\n"
                                                 "Connection: close\r\n\r\n");
    require(reply.status == 200 && reply.body == "hello-app-a",
            "IPv6 single-mode listener failed roundtrip");
    close_socket_handle(fd);
    listener.request_stop();
    listener.wait(&error);
    std::cout << "PASS: IPv6 [::1]:0 and single-app routing" << std::endl;
    pool_a->stop_and_join();
}

void test_custom_routing_header(const std::string& worker_path) {
    std::shared_ptr<GenerationPool> pool_a = make_pool(worker_path, "app-a", kBundleA, 2000);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"app-a", pool_a}}));

    ManagedListenerOptions options;
    options.config = path_listener("custom-header");
    options.config.routing.mode = "header";
    options.config.routing.header = "X-Tenant-App";
    options.config.trusted = true;
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "custom routing header listener failed: " + error);

    const SocketHandle fd = connect_listener(listener.bound_port());
    const HttpResponse routed = http_exchange(fd, "GET /check HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "X-Tenant-App: app-a\r\n"
                                                  "Connection: close\r\n\r\n");
    require(routed.status == 200 && routed.body == "hello-app-a",
            "custom routing header did not route to app-a (" + std::to_string(routed.status) + ")");
    close_socket_handle(fd);

    listener.request_stop();
    listener.wait(&error);
    pool_a->stop_and_join();
    std::cout << "PASS: custom routing header" << std::endl;
}

void test_e1_admission_queue(const std::string& worker_path) {
    // 1) max_queued_requests = 0 returns 429 when inflight limit (1) is full.
    {
        GenerationPoolOptions opts =
            pool_options(worker_path, "q-disabled", 1, 5000, kBundleDelayed);
        opts.max_inflight_per_worker = 1;
        opts.max_queued_requests = 0;
        std::string error;
        auto pool = GenerationPool::create_adopted(
            opts, warm_fleet(worker_path, 1, 5000, kBundleDelayed), &error);
        require(pool != nullptr, "queue-disabled pool failed: " + error);
        auto routing = std::make_shared<RoutingTable>();
        routing->publish(RoutingSnapshot::build({{"q-disabled", pool}}));

        ManagedListenerOptions lopts;
        lopts.config = path_listener("q0");
        lopts.routing = routing;
        ManagedListener listener(lopts);
        require(listener.start(&error), "q0 listener failed: " + error);

        const SocketHandle fd1 = connect_listener(listener.bound_port());
        send_raw_request(
            fd1,
            "GET /@workerlet/q-disabled/?delay=250&id=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const SocketHandle fd2 = connect_listener(listener.bound_port());
        const HttpResponse rejected = http_exchange(
            fd2,
            "GET /@workerlet/q-disabled/?delay=0&id=2 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        require(rejected.status == 429,
                "disabled queue did not return 429 (" + std::to_string(rejected.status) + ")");
        close_socket_handle(fd2);
        const HttpResponse ok = read_http_response(fd1);
        require(ok.status == 200 && ok.body == "ok:1", "inflight request failed");
        close_socket_handle(fd1);

        listener.request_stop();
        listener.wait(&error);
        pool->stop_and_join();
    }

    // 2) max_queued_requests = 1 serves queued request after slot frees, and rejects 3rd with 429.
    {
        GenerationPoolOptions opts = pool_options(worker_path, "q-one", 1, 5000, kBundleDelayed);
        opts.max_inflight_per_worker = 1;
        opts.max_queued_requests = 1;
        opts.queue_timeout_ms = 5000;
        std::string error;
        auto pool = GenerationPool::create_adopted(
            opts, warm_fleet(worker_path, 1, 5000, kBundleDelayed), &error);
        require(pool != nullptr, "q-one pool failed: " + error);
        auto routing = std::make_shared<RoutingTable>();
        routing->publish(RoutingSnapshot::build({{"q-one", pool}}));

        ManagedListenerOptions lopts;
        lopts.config = path_listener("q1");
        lopts.routing = routing;
        ManagedListener listener(lopts);
        require(listener.start(&error), "q1 listener failed: " + error);

        const SocketHandle fd1 = connect_listener(listener.bound_port());
        send_raw_request(
            fd1,
            "GET /@workerlet/q-one/?delay=250&id=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const SocketHandle fd2 = connect_listener(listener.bound_port());
        send_raw_request(
            fd2,
            "GET /@workerlet/q-one/?delay=0&id=2 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const SocketHandle fd3 = connect_listener(listener.bound_port());
        const HttpResponse full = http_exchange(
            fd3,
            "GET /@workerlet/q-one/?delay=0&id=3 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        require(full.status == 429,
                "full queue did not return 429 (" + std::to_string(full.status) + ")");
        close_socket_handle(fd3);

        const HttpResponse r1 = read_http_response(fd1);
        const HttpResponse r2 = read_http_response(fd2);
        require(r1.status == 200 && r1.body == "ok:1", "first request failed");
        require(r2.status == 200 && r2.body == "ok:2",
                "queued request failed (" + std::to_string(r2.status) + ")");
        close_socket_handle(fd1);
        close_socket_handle(fd2);

        listener.request_stop();
        listener.wait(&error);
        pool->stop_and_join();
    }

    // 3) queue_timeout_ms expiry returns 504.
    {
        GenerationPoolOptions opts = pool_options(worker_path, "q-to", 1, 5000, kBundleDelayed);
        opts.max_inflight_per_worker = 1;
        opts.max_queued_requests = 1;
        opts.queue_timeout_ms = 80;
        std::string error;
        auto pool = GenerationPool::create_adopted(
            opts, warm_fleet(worker_path, 1, 5000, kBundleDelayed), &error);
        require(pool != nullptr, "q-to pool failed: " + error);
        auto routing = std::make_shared<RoutingTable>();
        routing->publish(RoutingSnapshot::build({{"q-to", pool}}));

        ManagedListenerOptions lopts;
        lopts.config = path_listener("qto");
        lopts.routing = routing;
        ManagedListener listener(lopts);
        require(listener.start(&error), "qto listener failed: " + error);

        const SocketHandle fd1 = connect_listener(listener.bound_port());
        send_raw_request(
            fd1,
            "GET /@workerlet/q-to/?delay=350&id=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const SocketHandle fd2 = connect_listener(listener.bound_port());
        const HttpResponse timed_out = http_exchange(
            fd2,
            "GET /@workerlet/q-to/?delay=0&id=2 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        require(timed_out.status == 504, "expired queued request did not return 504 (" +
                                             std::to_string(timed_out.status) + ")");
        close_socket_handle(fd2);
        const HttpResponse r1 = read_http_response(fd1);
        require(r1.status == 200 && r1.body == "ok:1",
                "active request failed during queue timeout test");
        close_socket_handle(fd1);

        listener.request_stop();
        listener.wait(&error);
        pool->stop_and_join();
    }
    std::cout << "PASS: E-1 admission queue (429 / FIFO 200 / 504)" << std::endl;
}

void test_e2_sse_permit(const std::string& worker_path) {
    GenerationPoolOptions opts = pool_options(worker_path, "sse-app", 1, 5000, kBundleSse);
    opts.max_inflight_per_worker = 4;
    opts.max_streaming_inflight_per_worker = 1;
    std::string error;
    auto pool =
        GenerationPool::create_adopted(opts, warm_fleet(worker_path, 1, 5000, kBundleSse), &error);
    require(pool != nullptr, "sse pool failed: " + error);
    auto routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"sse-app", pool}}));

    ManagedListenerOptions lopts;
    lopts.config = path_listener("sse");
    lopts.routing = routing;
    ManagedListener listener(lopts);
    require(listener.start(&error), "sse listener failed: " + error);

    const SocketHandle fd1 = connect_listener(listener.bound_port());
    send_raw_request(
        fd1,
        "GET /@workerlet/sse-app/?hold=350 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const SocketHandle fd2 = connect_listener(listener.bound_port());
    const HttpResponse denied = http_exchange(
        fd2,
        "GET /@workerlet/sse-app/?hold=0 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    require(denied.status == 503,
            "excess SSE stream was not rejected with 503 (" + std::to_string(denied.status) + ")");
    close_socket_handle(fd2);

    const HttpResponse first = read_http_response(fd1);
    require(first.status == 200 && first.body.find("data: done") != std::string::npos,
            "first SSE stream did not complete cleanly");
    close_socket_handle(fd1);

    // Permit must have been released after completion.
    const SocketHandle fd3 = connect_listener(listener.bound_port());
    const HttpResponse after = http_exchange(
        fd3,
        "GET /@workerlet/sse-app/?hold=0 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    require(after.status == 200 && after.body.find("data: done") != std::string::npos,
            "SSE permit leaked after stream completion");
    close_socket_handle(fd3);

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: E-2 SSE streaming permit" << std::endl;
}

void test_fixed_wire_cache_cap_on_keep_alive(const std::string& worker_path) {
    static const char kBundleFixedWireCap[] = R"JS(
export default {
  fetch(request) {
    const mode = new URL(request.url).searchParams.get('mode') || 'small';
    if (mode === 'large') {
      return new Response('x', { headers: { 'x-pad': 'a'.repeat(20 * 1024) } });
    }
    if (mode === 'large-stream') {
      const headers = new Headers();
      const val = 'a'.repeat(500);
      for (let i = 0; i < 40; i++) headers.set('x-pad-' + i, val);
      const enc = new TextEncoder();
      const body = new ReadableStream({
        start(c) {
          c.enqueue(enc.encode('chunk-1-'));
          c.enqueue(enc.encode('chunk-2'));
          c.close();
        },
      });
      return new Response(body, { headers });
    }
    if (mode === 'large-stream-body') {
      const chunk = new Uint8Array(48 * 1024);
      for (let i = 0; i < chunk.length; i++) chunk[i] = 65 + (i % 26);
      const body = new ReadableStream({
        start(c) {
          c.enqueue(chunk);
          c.close();
        },
      });
      return new Response(body, { headers: { 'x-tag': 'small' } });
    }
    if (mode === 'fixed-4k') {
      return new Response('B'.repeat(4096), { headers: { 'x-tag': 'fixed4k' } });
    }
    return new Response('x', { headers: { 'x-pad': 'small' } });
  },
};
)JS";
    std::shared_ptr<GenerationPool> pool =
        make_pool(worker_path, "wire-cap", kBundleFixedWireCap, 5000);
    auto routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"wire-cap", pool}}));

    ManagedListenerOptions lopts;
    lopts.config = path_listener("wire-cap");
    lopts.routing = routing;
    ManagedListener listener(lopts);
    std::string error;
    require(listener.start(&error), "wire-cap listener failed: " + error);

    // 1) Warm Keep-Alive connection: small fixed response is cached (<= 16 KiB),
    // then an oversized 20 KiB fixed response on the SAME connection detaches
    // the oversized buffer so the idle Keep-Alive connection retains 0 B.
    const SocketHandle fd1 = connect_listener(listener.bound_port());
    const HttpResponse small_resp = http_exchange(
        fd1, "GET /@workerlet/wire-cap/?mode=small HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(small_resp.status == 200 && small_resp.body == "x", "small fixed response failed");
    const std::size_t warm_cap = listener.max_session_fixed_wire_capacity_for_test();
    require(warm_cap > 0 && warm_cap <= 16384u,
            "expected warm Keep-Alive session to cache <=16 KiB fixed wire buffer, got " +
                std::to_string(warm_cap));

    const HttpResponse large_resp1 = http_exchange(
        fd1, "GET /@workerlet/wire-cap/?mode=large HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(large_resp1.status == 200 && large_resp1.body == "x" &&
                large_resp1.head.size() >= 20u * 1024u,
            "oversized fixed response on warm Keep-Alive connection failed");
    const std::size_t after_large_warm = listener.max_session_fixed_wire_capacity_for_test();
    require(after_large_warm == 0,
            "idle Keep-Alive session retained oversized fixed wire buffer after growth: " +
                std::to_string(after_large_warm));
    close_socket_handle(fd1);

    // 2) Fresh Keep-Alive connection whose first fixed response exceeds 16 KiB
    // must not cache the oversized buffer on the session.
    const SocketHandle fd2 = connect_listener(listener.bound_port());
    const HttpResponse large_resp2 = http_exchange(
        fd2, "GET /@workerlet/wire-cap/?mode=large HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(large_resp2.status == 200 && large_resp2.body == "x" &&
                large_resp2.head.size() >= 20u * 1024u,
            "oversized fixed response on fresh Keep-Alive connection failed");
    const std::size_t after_large_fresh = listener.max_session_fixed_wire_capacity_for_test();
    require(after_large_fresh == 0,
            "fresh Keep-Alive session cached oversized fixed wire buffer: " +
                std::to_string(after_large_fresh));
    close_socket_handle(fd2);

    // 3) Streaming chunked response with >16 KiB headers must also avoid caching
    // an oversized head_wire buffer on Keep-Alive connections.
    const SocketHandle fd3 = connect_listener(listener.bound_port());
    const HttpResponse large_stream = http_exchange(
        fd3, "GET /@workerlet/wire-cap/?mode=large-stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(large_stream.status == 200 && large_stream.body == "chunk-1-chunk-2" &&
                large_stream.head.size() >= 20u * 1024u,
            "oversized streaming response on Keep-Alive connection failed");
    const std::size_t after_large_stream = listener.max_session_fixed_wire_capacity_for_test();
    require(after_large_stream == 0,
            "Keep-Alive session cached oversized stream head wire buffer: " +
                std::to_string(after_large_stream));
    close_socket_handle(fd3);

    // 4) Small-header + 49,152-byte streaming body on a Keep-Alive connection:
    // the full payload must be delivered, idle outgoing capacity must drop to 0,
    // total retained scratch capacity must stay <= 16 KiB, and the same
    // Keep-Alive connection must stay reusable for a subsequent request.
    const SocketHandle fd4 = connect_listener(listener.bound_port());
    const HttpResponse large_body_stream = http_exchange(
        fd4,
        "GET /@workerlet/wire-cap/?mode=large-stream-body HTTP/1.1\r\nHost: localhost\r\n\r\n");
    std::string expected_48k(48u * 1024u, '\0');
    for (std::size_t i = 0; i < expected_48k.size(); ++i) {
        expected_48k[i] = static_cast<char>('A' + (i % 26));
    }
    require(large_body_stream.status == 200 && large_body_stream.body == expected_48k,
            "48 KiB streaming body on Keep-Alive connection failed (size=" +
                std::to_string(large_body_stream.body.size()) + ")");
    std::size_t after_large_body_out = listener.max_session_stream_outgoing_capacity_for_test();
    for (int attempt = 0; attempt < 200 && after_large_body_out != 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        after_large_body_out = listener.max_session_stream_outgoing_capacity_for_test();
    }
    require(after_large_body_out == 0,
            "idle Keep-Alive session retained streaming outgoing body capacity: " +
                std::to_string(after_large_body_out));
    const std::size_t after_large_body_wire = listener.max_session_fixed_wire_capacity_for_test();
    require(after_large_body_wire > 0 && after_large_body_wire <= 16384u,
            "idle Keep-Alive session retained unexpected scratch capacity after 48 KiB stream: " +
                std::to_string(after_large_body_wire));
    const HttpResponse reused_resp = http_exchange(
        fd4, "GET /@workerlet/wire-cap/?mode=small HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(reused_resp.status == 200 && reused_resp.body == "x",
            "Keep-Alive connection reuse after 48 KiB stream failed");
    close_socket_handle(fd4);

    // 5) Legal max fixed-body response (4,096 B == kMaxFixedBodyBytes) over
    // Keep-Alive: must use fixed-length wire framing (Content-Length: 4096,
    // not chunked), deliver exact 4,096 B body, release/recycle
    // fixed_response_scratch_->body to 0 capacity while keeping small wire
    // headers cached, and keep the connection reusable.
    const SocketHandle fd5 = connect_listener(listener.bound_port());
    const HttpResponse fixed_4k = http_exchange(
        fd5, "GET /@workerlet/wire-cap/?mode=fixed-4k HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(fixed_4k.status == 200 && !fixed_4k.chunked && fixed_4k.content_length == 4096 &&
                fixed_4k.body == std::string(4096u, 'B'),
            "4,096 B fixed-body response on Keep-Alive connection failed (chunked=" +
                std::to_string(fixed_4k.chunked ? 1 : 0) +
                " cl=" + std::to_string(fixed_4k.content_length) +
                " size=" + std::to_string(fixed_4k.body.size()) + ")");
    std::size_t after_fixed_4k_body = listener.max_session_fixed_body_capacity_for_test();
    for (int attempt = 0; attempt < 200 && after_fixed_4k_body != 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        after_fixed_4k_body = listener.max_session_fixed_body_capacity_for_test();
    }
    require(after_fixed_4k_body == 0,
            "idle Keep-Alive session retained fixed-body capacity after 4,096 B response: " +
                std::to_string(after_fixed_4k_body));
    const std::size_t after_fixed_4k_wire = listener.max_session_fixed_wire_capacity_for_test();
    require(after_fixed_4k_wire > 0 && after_fixed_4k_wire <= 16384u,
            "idle Keep-Alive session retained unexpected wire capacity after 4,096 B fixed "
            "response: " +
                std::to_string(after_fixed_4k_wire));
    const HttpResponse reused_fixed = http_exchange(
        fd5, "GET /@workerlet/wire-cap/?mode=small HTTP/1.1\r\nHost: localhost\r\n\r\n");
    require(reused_fixed.status == 200 && reused_fixed.body == "x",
            "Keep-Alive connection reuse after 4,096 B fixed response failed");
    close_socket_handle(fd5);

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: fixed wire cache cap on Keep-Alive sessions" << std::endl;
}

std::string read_raw_wire_until_eof(SocketHandle fd) {
    std::string wire;
    char buffer[4096];
    for (;;) {
#if defined(_WIN32)
        const int count = recv(fd, buffer, static_cast<int>(sizeof(buffer)), 0);
#else
        const ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
#endif
        if (count < 0) {
            if (is_connection_reset_error() && !wire.empty()) {
                break;
            }
            fail("cannot read raw HTTP wire bytes");
        }
        if (count == 0) {
            break;
        }
        wire.append(buffer, static_cast<std::size_t>(count));
    }
    return wire;
}

std::string ascii_lower_str(const std::string& text) {
    std::string lower;
    lower.reserve(text.size());
    for (const unsigned char c : text) {
        lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
    }
    return lower;
}

void test_http_framing_wire_contract(const std::string& worker_path) {
    static const char kBundleFraming[] = R"JS(
export default {
  fetch(request) {
    const k = new URL(request.url).pathname.split('/').pop();
    if (k === '204') return new Response(null, { status: 204 });
    if (k === '304') return new Response(null, { status: 304, headers: { etag: '"v1"' } });
    if (k === 'ok') return new Response('ok');
    const body = new ReadableStream({
      start(c) {
        c.enqueue(new Uint8Array([65, 66]));
        c.close();
      },
    });
    return new Response(body, k === 'length' ? { headers: { 'content-length': '2' } } : {});
  },
};
)JS";
    std::shared_ptr<GenerationPool> pool = make_pool(worker_path, "frame", kBundleFraming, 5000);
    auto routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"frame", pool}}));

    ManagedListenerOptions lopts;
    lopts.config = path_listener("frame");
    lopts.routing = routing;
    ManagedListener listener(lopts);
    std::string error;
    require(listener.start(&error), "framing listener failed: " + error);

    auto exchange_raw = [&](const std::string& raw_req) {
        const SocketHandle fd = connect_listener(listener.bound_port());
        send_raw_request(fd, raw_req);
        const std::string wire = read_raw_wire_until_eof(fd);
        close_socket_handle(fd);
        const std::string::size_type sep = wire.find("\r\n\r\n");
        require(sep != std::string::npos, "missing header/body separator in wire response");
        return std::make_pair(wire.substr(0, sep), wire.substr(sep + 4));
    };

    // 1) HTTP/1.1 GET 204: no Transfer-Encoding, no Content-Length, 0 trailing bytes.
    {
        const auto [head, body] =
            exchange_raw("GET /@workerlet/frame/204 HTTP/1.1\r\nHost: localhost\r\n"
                         "Connection: close\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.1 204 No Content\r\n", 0) == 0, "unexpected 204 head: " + head);
        require(lower.find("transfer-encoding:") == std::string::npos,
                "204 response must not emit Transfer-Encoding: " + head);
        require(lower.find("content-length:") == std::string::npos,
                "204 response must not emit Content-Length: " + head);
        require(body.empty(), "204 response emitted trailing bytes: " + body);
    }

    // 2) HTTP/1.1 GET 304: no Transfer-Encoding, 0 trailing bytes.
    {
        const auto [head, body] =
            exchange_raw("GET /@workerlet/frame/304 HTTP/1.1\r\nHost: localhost\r\n"
                         "Connection: close\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.1 304 Not Modified\r\n", 0) == 0,
                "unexpected 304 head: " + head);
        require(lower.find("transfer-encoding:") == std::string::npos,
                "304 response must not synthesize Transfer-Encoding: " + head);
        require(body.empty(), "304 response emitted trailing bytes: " + body);
    }

    // 3) Keep-Alive reuse after 204 and 304: 0 trailing bytes between responses.
    for (const char* code : {"204", "304"}) {
        const SocketHandle fd = connect_listener(listener.bound_port());
        send_raw_request(fd, std::string("GET /@workerlet/frame/") + code +
                                 " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        std::string first_wire;
        char buf[1024];
        while (first_wire.find("\r\n\r\n") == std::string::npos) {
#if defined(_WIN32)
            const int n = recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
#else
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
#endif
            require(n > 0, std::string("Keep-Alive ") + code + " closed unexpectedly");
            first_wire.append(buf, static_cast<std::size_t>(n));
        }
        send_raw_request(fd, "GET /@workerlet/frame/ok HTTP/1.1\r\nHost: localhost\r\n"
                             "Connection: close\r\n\r\n");
        const std::string combined = first_wire + read_raw_wire_until_eof(fd);
        close_socket_handle(fd);
        const std::string::size_type sep1 = combined.find("\r\n\r\n");
        require(sep1 != std::string::npos, "missing first header terminator");
        const std::string after_first = combined.substr(sep1 + 4);
        require(after_first.rfind("HTTP/1.1 200 OK\r\n", 0) == 0,
                std::string("Keep-Alive ") + code +
                    " emitted unexpected bytes before next response: " + after_first);
        const std::string::size_type sep2 = after_first.find("\r\n\r\n");
        require(sep2 != std::string::npos && after_first.substr(sep2 + 4) == "ok",
                std::string("Keep-Alive follow-up after ") + code + " failed: " + after_first);
    }

    // 4) HTTP/1.0 GET unknown-length stream: no Transfer-Encoding, raw body,
    // close-delimited even when the client asked for Connection: keep-alive.
    {
        const auto [head, body] =
            exchange_raw("GET /@workerlet/frame/stream HTTP/1.0\r\nHost: localhost\r\n"
                         "Connection: keep-alive\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.0 200 OK", 0) == 0, "unexpected HTTP/1.0 head: " + head);
        require(lower.find("transfer-encoding:") == std::string::npos,
                "HTTP/1.0 response must not emit Transfer-Encoding: " + head);
        require(lower.find("connection: keep-alive") == std::string::npos,
                "HTTP/1.0 close-delimited response must not advertise keep-alive: " + head);
        require(body == "AB", "HTTP/1.0 unknown-length body must be raw bytes, got: " + body);
    }

    // 5) HTTP/1.1 GET unknown-length stream: Transfer-Encoding: chunked + framed bytes.
    {
        const auto [head, body] =
            exchange_raw("GET /@workerlet/frame/stream HTTP/1.1\r\nHost: localhost\r\n"
                         "Connection: close\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.1 200 OK\r\n", 0) == 0,
                "unexpected HTTP/1.1 stream head: " + head);
        require(lower.find("transfer-encoding: chunked") != std::string::npos,
                "HTTP/1.1 unknown-length stream must emit Transfer-Encoding: chunked: " + head);
        require(body == "2\r\nAB\r\n0\r\n\r\n", "unexpected HTTP/1.1 chunked stream body: " + body);
    }

    // 6) HTTP/1.1 HEAD unknown-length stream: 0 bytes after headers.
    {
        const auto [head, body] =
            exchange_raw("HEAD /@workerlet/frame/stream HTTP/1.1\r\nHost: localhost\r\n"
                         "Connection: close\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.1 200 OK\r\n", 0) == 0, "unexpected HEAD head: " + head);
        require(lower.find("transfer-encoding: chunked") != std::string::npos,
                "HTTP/1.1 HEAD unknown-length stream missing TE metadata: " + head);
        require(body.empty(), "HEAD stream emitted trailing bytes: " + body);
    }

    // 7) HTTP/1.1 GET with explicit Content-Length: no TE, exact raw body.
    {
        const auto [head, body] =
            exchange_raw("GET /@workerlet/frame/length HTTP/1.1\r\nHost: localhost\r\n"
                         "Connection: close\r\n\r\n");
        const std::string lower = ascii_lower_str(head);
        require(head.rfind("HTTP/1.1 200 OK\r\n", 0) == 0, "unexpected CL head: " + head);
        require(lower.find("transfer-encoding:") == std::string::npos,
                "Content-Length stream must not emit Transfer-Encoding: " + head);
        require(lower.find("content-length: 2") != std::string::npos,
                "Content-Length stream missing Content-Length: 2: " + head);
        require(body == "AB", "unexpected Content-Length stream body: " + body);
    }

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: HTTP framing wire contract (204/304/HTTP/1.0/chunked/CL)" << std::endl;
}

void test_lazy_rearm_deadline_shortening_and_keep_alive(const std::string& worker_path) {
    static const char kBundleLazyEcho[] = R"JS(
export default {
  async fetch(request) {
    const body = await request.text();
    return new Response(body || 'ok');
  },
};
)JS";
    std::shared_ptr<GenerationPool> pool = make_pool(worker_path, "lazy", kBundleLazyEcho, 5000);
    auto routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"lazy", pool}}));

    ManagedListenerOptions lopts;
    lopts.config = path_listener("lazy");
    lopts.config.limits.header_timeout_ms = 5000;
    lopts.config.limits.body_idle_timeout_ms = 200;
    lopts.routing = routing;
    ManagedListener listener(lopts);
    std::string error;
    require(listener.start(&error), "lazy-timer listener failed: " + error);

    // 1) Rapid Keep-Alive reuse where the lazy read/write timers remain armed
    // across multiple requests without spuriously firing.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        for (int i = 0; i < 6; ++i) {
            const HttpResponse resp =
                http_exchange(fd, "GET /@workerlet/lazy/ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
            require(resp.status == 200 && resp.body == "ok",
                    "Keep-Alive lazy timer burst failed at iter " + std::to_string(i));
        }
        close_socket_handle(fd);
    }

    // 2) Shortening an already-armed lazy read deadline: request #1 arms the
    // 5000 ms header timer and disarms lazily; request #2 on the same socket
    // sends POST headers with Content-Length: 64 and stalls on the body, which
    // must shorten the active timer down to body_idle_timeout_ms (200 ms) and
    // terminate well before 5000 ms.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse first =
            http_exchange(fd, "GET /@workerlet/lazy/first HTTP/1.1\r\nHost: localhost\r\n\r\n");
        require(first.status == 200 && first.body == "ok", "initial Keep-Alive request failed");
        const auto started = std::chrono::steady_clock::now();
        send_raw_request(fd, "POST /@workerlet/lazy/stall HTTP/1.1\r\nHost: localhost\r\n"
                             "Content-Length: 64\r\n\r\n");
        const std::string wire = read_raw_wire_until_eof(fd);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        close_socket_handle(fd);
        require(elapsed_ms >= 100 && elapsed_ms <= 1000,
                "lazy read timer body_idle_timeout_ms (200 ms) fired outside [100, 1000] ms "
                "window (elapsed_ms=" +
                    std::to_string(elapsed_ms) + ")");
        require(wire.empty() || wire.find(" 408 ") != std::string::npos,
                "unexpected response on stalled body timeout: " + wire);
    }

    // 3) Extending an already-armed shorter lazy read deadline across its
    // original expiry: request #1 is a POST that arms the 200 ms body timer
    // and completes immediately (leaving the kernel timer armed at ~now+200 ms).
    // Request #2 transitions to read_head() with a 5000 ms deadline; sleeping
    // 350 ms forces the earlier 200 ms timer callback to fire and lazily re-arm
    // to the longer deadline without spuriously closing the connection.
    {
        const SocketHandle fd = connect_listener(listener.bound_port());
        const HttpResponse post_resp =
            http_exchange(fd, "POST /@workerlet/lazy/extend HTTP/1.1\r\nHost: localhost\r\n"
                              "Content-Length: 4\r\n\r\nping");
        require(post_resp.status == 200 && post_resp.body == "ping",
                "initial POST before lazy timer extension failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        const HttpResponse after_rearm = http_exchange(
            fd, "GET /@workerlet/lazy/after-rearm HTTP/1.1\r\nHost: localhost\r\n\r\n");
        require(after_rearm.status == 200 && after_rearm.body == "ok",
                "Keep-Alive session closed spuriously when shorter lazy read timer expired "
                "during longer header timeout");
        close_socket_handle(fd);
    }

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: lazy-rearm deadline shortening and Keep-Alive reuse" << std::endl;
}

void test_worker_request_errors_return_500_without_hanging(const std::string& worker_path) {
    const std::string bundle =
        "export default {\n"
        "  async fetch(req) {\n"
        "    const p = new URL(req.url).pathname;\n"
        "    if (p === '/throw') throw new Error('boom');\n"
        "    if (p === '/forge-terminated') throw 'execution terminated';\n"
        "    if (p === '/reject') return Promise.reject(new Error('async_boom'));\n"
        "    if (p === '/badret') return { not: 'a response' };\n"
        "    return new Response('ok');\n"
        "  }\n"
        "};\n";
    std::shared_ptr<GenerationPool> pool = make_pool(worker_path, "err-app", bundle.c_str(), 1500);
    std::shared_ptr<RoutingTable> routing = std::make_shared<RoutingTable>();
    routing->publish(RoutingSnapshot::build({{"err-app", pool}}));

    ManagedListenerOptions options;
    options.config = path_listener("err");
    options.routing = routing;
    ManagedListener listener(options);
    std::string error;
    require(listener.start(&error), "error-handling listener start failed: " + error);

    const SocketHandle fd = connect_listener(listener.bound_port());
    for (const char* path : {"/throw", "/forge-terminated", "/reject", "/badret"}) {
        const auto started = std::chrono::steady_clock::now();
        const HttpResponse resp = http_exchange(fd, std::string("GET /@workerlet/err-app") + path +
                                                        " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        require(resp.status == 500, std::string("worker error on ") + path +
                                        " did not return 500 (got " + std::to_string(resp.status) +
                                        ")");
        require(elapsed_ms < 1200,
                std::string("worker error on ") + path + " stalled instead of completing promptly");
        require(resp.body.find("boom") == std::string::npos,
                "worker error leaked internal exception text to HTTP client");
    }
    const HttpResponse ok = http_exchange(
        fd, "GET /@workerlet/err-app/ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    close_socket_handle(fd);
    require(ok.status == 200 && ok.body == "ok",
            "worker or Keep-Alive session became unusable after handled worker error");

    listener.request_stop();
    listener.wait(&error);
    pool->stop_and_join();
    std::cout << "PASS: worker request errors return 500 without hanging" << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2 && (argc != 3 || std::string(argv[2]) != "ipv6")) {
        fail("expected workerlet-core path");
    }
#if defined(_WIN32)
    require(workerlet::win32::ensure_winsock(), "cannot initialize Winsock");
#endif
    const std::string worker_path = argv[1];
    if (argc == 3) {
        if (!ipv6_loopback_available()) {
            std::cout << "SKIP: IPv6 loopback unavailable" << std::endl;
            return 77;
        }
        test_ipv6_listener(worker_path);
        return 0;
    }
    test_routes_two_apps(worker_path);
    test_404_503_504(worker_path);
    test_post_echo_and_ceiling(worker_path);
    test_big_response_credit(worker_path);
    test_trusted_header_gate(worker_path);
    test_cors_preflight(worker_path);
    test_cors_wildcard_credentials(worker_path);
    test_cors_keep_alive_early_error_isolation(worker_path);
    test_single_routing(worker_path);
    test_custom_routing_header(worker_path);
    test_e1_admission_queue(worker_path);
    test_e2_sse_permit(worker_path);
    test_fixed_wire_cache_cap_on_keep_alive(worker_path);
    test_http_framing_wire_contract(worker_path);
    test_lazy_rearm_deadline_shortening_and_keep_alive(worker_path);
    test_worker_request_errors_return_500_without_hanging(worker_path);
    std::cout << "PASS: Managed listener data plane (WP-05 §9.2)" << std::endl;
    return 0;
}
