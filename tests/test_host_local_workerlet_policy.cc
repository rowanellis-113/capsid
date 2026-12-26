// Local workerlet.json permissions on LocalDevHost: env grants reach the worker,
// absent default keeps deny-all defaults, worker.memoryMax sets request body
// limits cleanly, valueFrom resolves against --secrets-dir, and bindings
// require an explicit binding registry or --bindings-dir.

#include "host/local_dev_host.h"
#include "host/binding_registry.h"
#include "host/generation_identity.h"

#include "common/win32_compat.h"
#if defined(_WIN32)
#else
#include <arpa/inet.h>
#endif
#if defined(_WIN32)
#else
#include <sys/socket.h>
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#if defined(_WIN32)
#else
#include <unistd.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2U
#endif
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

std::string read_ready_line(int fd) {
    std::string line;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (line.find('\n') == std::string::npos) {
        require(std::chrono::steady_clock::now() < deadline,
                "server did not publish READY after start returned");
        workerlet_pollfd descriptor = {};
        descriptor.fd = fd;
        descriptor.events = POLLIN;
        const int polled = workerlet::win32::workerlet_poll(&descriptor, 1, 50);
        require(polled >= 0, "cannot poll READY pipe");
        if (polled == 0) {
            continue;
        }
        char bytes[512];
#if defined(_WIN32)
        const ssize_t count = workerlet::win32::read_fd(fd, bytes, sizeof(bytes));
#else
        const ssize_t count = read(fd, bytes, sizeof(bytes));
#endif
        require(count > 0, "READY pipe closed without a record");
        line.append(bytes, static_cast<std::size_t>(count));
    }
    return line.substr(0, line.find('\n'));
}

std::uint16_t ready_port(const std::string& line) {
    const std::string marker = "\"port\":";
    const std::string::size_type begin = line.find(marker);
    require(begin != std::string::npos, "READY record has no port");
    const char* digits = line.c_str() + begin + marker.size();
    char* end = nullptr;
    const unsigned long port = std::strtoul(digits, &end, 10);
    require(end != digits && port > 0 && port <= 65535, "READY record has an invalid port");
    return static_cast<std::uint16_t>(port);
}

// Issues one GET against the started server and returns the response body
// (everything after the header block), matching the lifecycle harness.
std::string get_body(std::uint16_t port, const std::string& path) {
    const int fd = workerlet::win32::create_tcp_socket_fd();
    require(fd >= 0, "cannot create local-policy HTTP socket");
    require(workerlet::win32::setsockopt_recv_timeout_fd(fd, 3000) == 0,
            "cannot set local-policy HTTP timeout");
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    require(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1,
            "cannot encode loopback address");
    require(workerlet::win32::connect_fd(fd, reinterpret_cast<struct sockaddr*>(&address),
                                         sizeof(address)) == 0,
            "cannot connect after server start");
    const std::string request = "GET " + path +
                                " HTTP/1.1\r\n"
                                "Host: public.example\r\n"
                                "Connection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < request.size()) {
        const ssize_t count =
            workerlet::win32::send_fd(fd, request.data() + sent, request.size() - sent, 0);
        require(count > 0, "cannot write local-policy HTTP request");
        sent += static_cast<std::size_t>(count);
    }
    std::string response;
    char bytes[2048];
    for (;;) {
        const ssize_t count = workerlet::win32::recv_fd(fd, bytes, sizeof(bytes), 0);
        if (count == 0) {
            break;
        }
        require(count > 0, "cannot read local-policy HTTP response");
        response.append(bytes, static_cast<std::size_t>(count));
    }
    close(fd);
    require(response.find(" 200 ") != std::string::npos,
            "local-policy worker did not answer 200: " + response);
    const std::string::size_type body_begin = response.find("\r\n\r\n");
    if (body_begin == std::string::npos) {
        return "";
    }
    return response.substr(body_begin + 4);
}

void write_json_file(const std::string& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(output), "cannot write workerlet.json fixture");
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    require(static_cast<bool>(output), "cannot flush workerlet.json fixture");
}

workerlet::host::LocalDevHostOptions make_options(const char* worker_path, int ready_fd) {
    workerlet::host::LocalDevHostOptions options;
    options.worker_path = worker_path;
    options.source_name = "file://orders/v1/bundle.mjs";
    options.application = "orders";
    workerlet::host::ListenerConfig listener;
    listener.name = "public";
    listener.tcp = "127.0.0.1:0";
    listener.public_scheme = "http";
    listener.public_authority = "public.example";
    listener.routing.mode = "path";
    options.listener_override = std::move(listener);
    options.initial_stream_window = 64U * 1024U;
    options.strict_sandbox = false;
    options.ready_fd = ready_fd;
    return options;
}

std::shared_ptr<const workerlet::host::BindingRegistrySnapshot>
make_binding_registry(std::string manifest, std::string source) {
    auto registry = std::make_shared<workerlet::host::BindingRegistrySnapshot>();
    workerlet::host::BindingPackageSnapshot package;
    package.id = "echo";
    package.manifest_json = std::move(manifest);
    package.source = std::move(source);
    package.manifest_digest =
        workerlet::host::compute_binding_manifest_digest(package.manifest_json);
    package.source_digest = workerlet::host::sha256_hex(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(package.source.data()), package.source.size()));
    registry->packages.push_back(std::move(package));
    return registry;
}

// The data plane routes requests under the /@workerlet/{app} prefix; the
// worker branches on the path suffix so one inline bundle covers every
// scenario: /env echoes the granted variable (or the no-var sentinel),
// /fetch proxies the loopback target granted by workerlet.json. The loopback
// port is only known at runtime; the fetch scenario splices it into the
// bundle text before spawn, every other scenario leaves the marker out.
// The env snapshot is only readable through the workerlet:env module; a plain
// process.env does not exist in the restricted core. Reading an ungranted
// variable throws "environment access denied" instead of yielding
// undefined, so the denial scenario surfaces the throw.
const std::string kEnvWorkerSource =
    "import { env } from 'workerlet:env';"
    "export default {"
    "  async fetch(request) {"
    "    const url = new URL(request.url);"
    "    if (url.pathname.endsWith('/fetch')) {"
    "      const response = await fetch('http://127.0.0.1:__WORKERLET_LOOPBACK_PORT__/data');"
    "      return new Response(await response.text());"
    "    }"
    "    if (url.pathname.endsWith('/env')) {"
    "      let value = null;"
    "      try { value = env.get('WORKERLET_TEST_VAR'); }"
    "      catch (error) { value = 'denied'; }"
    "      return new Response(value ?? 'no-var');"
    "    }"
    "    return new Response('unexpected-path');"
    "  }"
    "};";

// A worker with no imports runs with the minimal manifest and no grants.
const std::string kPlainWorkerSource = "export default { fetch: () => new Response('plain-ok') };";

// Binds a loopback listener on a kernel-assigned port, then answers the
// first connection with a fixed body. One-shot: the accept happens on the
// given thread and the listener is closed by it.
struct LoopbackFixture {
    std::uint16_t port = 0;
    std::thread thread;
};

LoopbackFixture start_loopback_fixture(const std::string& body) {
    LoopbackFixture fixture;
    const int listener = workerlet::win32::create_tcp_socket_fd();
    require(listener >= 0, "cannot create loopback fixture socket");
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    require(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1,
            "cannot encode loopback fixture address");
    require(workerlet::win32::bind_fd(listener, reinterpret_cast<struct sockaddr*>(&address),
                                      sizeof(address)) == 0,
            "cannot bind loopback fixture");
    require(workerlet::win32::listen_fd(listener, 1) == 0, "cannot listen on loopback fixture");
    socklen_t length = sizeof(address);
    require(workerlet::win32::getsockname_fd(listener, reinterpret_cast<struct sockaddr*>(&address),
                                             &length) == 0,
            "cannot inspect loopback fixture port");
    fixture.port = ntohs(address.sin_port);
    fixture.thread = std::thread([listener, body]() {
        const int client = workerlet::win32::accept_fd(listener);
        if (client < 0) {
            close(listener);
            return;
        }
        char bytes[1024];
        const ssize_t count = workerlet::win32::recv_fd(client, bytes, sizeof(bytes), 0);
        if (count > 0) {
            const std::string response = "HTTP/1.1 200 OK\r\n"
                                         "Content-Length: " +
                                         std::to_string(body.size()) +
                                         "\r\n"
                                         "Connection: close\r\n\r\n" +
                                         body;
            std::size_t sent = 0;
            while (sent < response.size()) {
                const ssize_t written = workerlet::win32::send_fd(client, response.data() + sent,
                                                                  response.size() - sent, 0);
                if (written <= 0) {
                    break;
                }
                sent += static_cast<std::size_t>(written);
            }
        }
        close(client);
        close(listener);
    });
    return fixture;
}

// Success scenario: writes the local document (when non-empty), starts the
// server with it, issues one request and expects the body fragment.
// loopback_port != 0 splices the /fetch target into the env worker source.
void run_success_scenario(
    const char* worker_path, const std::string& name, const std::string& workerlet_json,
    const std::string& worker_source, std::uint16_t loopback_port, const std::string& request_path,
    const std::string& expected_body,
    std::shared_ptr<const workerlet::host::BindingRegistrySnapshot> binding_registry = {}) {
    const std::string json_path = "workerlet-test-" + name + ".json";
    write_json_file(json_path, workerlet_json);
    std::string source = worker_source;
    if (loopback_port != 0) {
        const std::string marker = "__WORKERLET_LOOPBACK_PORT__";
        const std::string::size_type marker_at = source.find(marker);
        require(marker_at != std::string::npos, "fetch scenario lost its port marker");
        source.replace(marker_at, marker.size(), std::to_string(loopback_port));
    }
    const std::vector<std::uint8_t> bundle(source.begin(), source.end());

    int ready[2];
    require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
    workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
    options.workerlet_json_path = json_path;

    options.binding_registry = std::move(binding_registry);
    workerlet::host::LocalDevHost server(std::move(options));
    std::string error;
    const bool started = server.start(bundle, &error);
    require(started, name + ": start failed: " + error);
    close(ready[1]);
    const std::uint16_t port = ready_port(read_ready_line(ready[0]));
    close(ready[0]);
    const std::string body = get_body(port, request_path);
    require(body.find(expected_body) != std::string::npos,
            name + ": expected \"" + expected_body + "\" in \"" + body + "\"");
    server.request_stop();
    require(server.wait(&error), name + ": wait failed: " + error);
    remove(json_path.c_str());
    std::cout << "ok " << name << std::endl;
}

// Failure scenario: startup must fail closed with the expected error
// fragment. An empty workerlet_json leaves the required manifest absent.
void run_failure_scenario(
    const char* worker_path, const std::string& name, const std::string& workerlet_json,
    const std::string& expected_error,
    std::shared_ptr<const workerlet::host::BindingRegistrySnapshot> binding_registry = {}) {
    const std::string json_path = "workerlet-test-" + name + ".json";
    if (!workerlet_json.empty()) {
        write_json_file(json_path, workerlet_json);
    }
    int ready[2];
    require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
    const std::string source = "export default { fetch: () => new Response('unused') };";
    const std::vector<std::uint8_t> bundle(source.begin(), source.end());

    workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
    options.workerlet_json_path = json_path;

    options.binding_registry = std::move(binding_registry);
    workerlet::host::LocalDevHost server(std::move(options));
    std::string error;
    require(!server.start(bundle, &error), name + ": startup did not fail closed");
    require(error.find(expected_error) != std::string::npos,
            name + ": error \"" + error + "\" misses \"" + expected_error + "\"");
    server.request_stop();
    require(server.wait(&error), name + ": wait failed: " + error);
    close(ready[0]);
    close(ready[1]);
    if (!workerlet_json.empty()) {
        remove(json_path.c_str());
    }
    std::cout << "ok " << name << std::endl;
}

void run_reparse_app_dir_rejected(const char* worker_path) {
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    const std::filesystem::path real_dir =
        base / ("workerlet-local-real-" + std::to_string(workerlet::win32::getpid()));
    const std::filesystem::path link_dir =
        base / ("workerlet-local-link-" + std::to_string(workerlet::win32::getpid()));
    std::error_code ec;
    std::filesystem::remove(link_dir, ec);
    std::filesystem::remove_all(real_dir, ec);
    require(std::filesystem::create_directories(real_dir, ec), "cannot create real app_dir");
    write_json_file(
        (real_dir / "workerlet.json").string(),
        R"json({"apiVersion":"workerlet/app-v4","permissions":{},"pool":{"workers":1}})json");
    write_json_file((real_dir / "bundle.mjs").string(), kPlainWorkerSource);

#if defined(_WIN32)
    std::filesystem::path native_link = link_dir;
    std::filesystem::path native_real = real_dir;
    native_link.make_preferred();
    native_real.make_preferred();
    const std::string cmd = "cmd /c mklink /J \"" + native_link.string() + "\" \"" +
                            native_real.string() + "\" >NUL 2>&1";
    require(std::system(cmd.c_str()) == 0, "cannot create app_dir directory junction");
#else
    require(symlink(real_dir.string().c_str(), link_dir.string().c_str()) == 0,
            "cannot create app_dir symlink");
#endif

    const auto expect_rejected = [&](const std::filesystem::path& dir, const std::string& reason) {
        int ready[2];
        require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
        workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
        options.app_dir = dir.string();
        options.workerlet_json_path.clear();
        workerlet::host::LocalDevHost server(std::move(options));
        std::string error;
        const bool started = server.start(&error);
        server.request_stop();
        std::string wait_error;
        require(server.wait(&wait_error), "reparse-rejected: wait failed: " + wait_error);
        close(ready[0]);
        close(ready[1]);
        require(!started, "linked application input unexpectedly accepted");
        require(error.find(reason) != std::string::npos, "unexpected reparse error: " + error);
    };
#if defined(_WIN32)
    expect_rejected(link_dir, "reparse point");
#else
    expect_rejected(link_dir, "symbolic link");
    for (const char* name : {"workerlet.json", "bundle.mjs"}) {
        const auto path = real_dir / name;
        const auto target = real_dir / "original";
        std::filesystem::rename(path, target);
        std::filesystem::create_symlink(target, path);
        expect_rejected(real_dir, std::string(name) + " is a symbolic link");
        std::filesystem::remove(path);
        std::filesystem::rename(target, path);
    }
    expect_rejected(real_dir / "bundle.mjs", "is not a directory");
#endif
    std::filesystem::remove(link_dir, ec);
    std::filesystem::remove_all(real_dir, ec);
    std::cout << "ok app-dir-reparse-rejected" << std::endl;
}

void run_concurrent_dir_swap_atomic(const char* worker_path) {
#if defined(_WIN32)
    const std::filesystem::path swap_root =
        std::filesystem::temp_directory_path() /
        ("workerlet-local-swap-" + std::to_string(workerlet::win32::getpid()));
#else
    const std::filesystem::path swap_root =
        std::filesystem::path("/tmp") /
        ("workerlet-local-swap-" + std::to_string(workerlet::win32::getpid()));
#endif
    std::error_code ec;
    std::filesystem::remove_all(swap_root, ec);
    const std::filesystem::path dir_a = swap_root / "dir_a";
    const std::filesystem::path dir_b = swap_root / "dir_b";
    require(std::filesystem::create_directories(dir_a, ec) &&
                std::filesystem::create_directories(dir_b, ec),
            "cannot create swap test directories");

    write_json_file(
        (dir_a / "workerlet.json").string(),
        R"json({"apiVersion":"workerlet/app-v4","permissions":{"modules":["workerlet:env"],"env":{"WORKERLET_PAIR":{"value":"A"}}},"pool":{"workers":1}})json");
    write_json_file((dir_a / "bundle.mjs").string(),
                    "import { env } from 'workerlet:env';"
                    "export default { fetch() {"
                    "  const v = env.get('WORKERLET_PAIR');"
                    "  return new Response(v === 'A' ? 'pair-ok' : ('SPLIT-A:' + v));"
                    "} };");
    write_json_file(
        (dir_b / "workerlet.json").string(),
        R"json({"apiVersion":"workerlet/app-v4","permissions":{"modules":["workerlet:env"],"env":{"WORKERLET_PAIR":{"value":"B"}}},"pool":{"workers":1}})json");
    write_json_file((dir_b / "bundle.mjs").string(),
                    "import { env } from 'workerlet:env';"
                    "export default { fetch() {"
                    "  const v = env.get('WORKERLET_PAIR');"
                    "  return new Response(v === 'B' ? 'pair-ok' : ('SPLIT-B:' + v));"
                    "} };");

#if defined(__linux__)
    const std::string dir_a_str = dir_a.string();
    const std::string dir_b_str = dir_b.string();
    const long probe = syscall(SYS_renameat2, AT_FDCWD, dir_a_str.c_str(), AT_FDCWD,
                               dir_b_str.c_str(), RENAME_EXCHANGE);
    require(probe == 0, "RENAME_EXCHANGE unsupported on /tmp test directory");

    std::atomic<bool> stop_swapping{false};
    std::thread swapper([&] {
        while (!stop_swapping.load(std::memory_order_relaxed)) {
            (void)syscall(SYS_renameat2, AT_FDCWD, dir_a_str.c_str(), AT_FDCWD, dir_b_str.c_str(),
                          RENAME_EXCHANGE);
        }
    });

    for (int i = 0; i < 6; ++i) {
        int ready[2];
        require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
        workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
        options.app_dir = dir_a_str;
        options.workerlet_json_path.clear();

        workerlet::host::LocalDevHost server(std::move(options));
        std::string error;
        const bool started = server.start(&error);
        require(started,
                "concurrent-dir-swap iteration " + std::to_string(i) + " failed: " + error);
        close(ready[1]);
        const std::uint16_t port = ready_port(read_ready_line(ready[0]));
        close(ready[0]);
        const std::string body = get_body(port, "/@workerlet/orders/pair");
        server.request_stop();
        require(server.wait(&error), "concurrent-dir-swap wait failed: " + error);
        require(body == "pair-ok", "split-brain workerlet.json vs bundle.mjs detected: " + body);
    }
    stop_swapping.store(true, std::memory_order_relaxed);
    swapper.join();
#else
    const std::filesystem::path dir_swap = swap_root / "dir_swap";
    std::atomic<bool> stop_swapping{false};
    unsigned completed_moves = 0;
    std::thread mover([&] {
        while (!stop_swapping.load(std::memory_order_relaxed)) {
            std::error_code rename_ec;
            std::filesystem::rename(dir_a, dir_swap, rename_ec);
            if (!rename_ec) {
                std::filesystem::rename(dir_swap, dir_a, rename_ec);
                if (!rename_ec)
                    ++completed_moves;
            }
        }
    });
    unsigned successful_reads = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (int i = 0; i < 6 || (successful_reads == 0 && std::chrono::steady_clock::now() < deadline);
         ++i) {
        int ready[2];
        require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
        workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
        options.app_dir = dir_a.string();
        options.workerlet_json_path.clear();

        workerlet::host::LocalDevHost server(std::move(options));
        std::string error;
        const bool started = server.start(&error);
        if (started) {
            ++successful_reads;
            close(ready[1]);
            const std::uint16_t port = ready_port(read_ready_line(ready[0]));
            close(ready[0]);
            const std::string body = get_body(port, "/@workerlet/orders/pair");
            server.request_stop();
            require(server.wait(&error), "concurrent-dir-swap wait failed: " + error);
            require(body == "pair-ok",
                    "split-brain workerlet.json vs bundle.mjs detected: " + body);
        } else {
            server.request_stop();
            std::string wait_error;
            require(server.wait(&wait_error), "concurrent-dir-swap wait failed: " + wait_error);
            close(ready[0]);
            close(ready[1]);
            require(error == "cannot open " + dir_a.string() ||
                        error == "cannot find " + (dir_a / "workerlet.json").string(),
                    "unexpected concurrent swap failure: " + error);
        }
    }
    stop_swapping.store(true, std::memory_order_relaxed);
    mover.join();
    require(completed_moves > 0, "mover completed no rename cycles");
    require(successful_reads > 0, "no successful reads while the mover was active");
    if (!std::filesystem::exists(dir_a, ec) && std::filesystem::exists(dir_swap, ec)) {
        std::filesystem::rename(dir_swap, dir_a, ec);
    }
    {
        int ready[2];
        require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
        workerlet::host::LocalDevHostOptions options = make_options(worker_path, ready[1]);
        options.app_dir = dir_a.string();
        options.workerlet_json_path.clear();

        workerlet::host::LocalDevHost server(std::move(options));
        std::string error;
        require(server.start(&error), "post-swap start failed: " + error);
        close(ready[1]);
        const std::uint16_t port = ready_port(read_ready_line(ready[0]));
        close(ready[0]);
        const std::string body = get_body(port, "/@workerlet/orders/pair");
        server.request_stop();
        require(server.wait(&error), "post-swap wait failed: " + error);
        require(body == "pair-ok", "post-swap mismatch: " + body);
    }
#endif

    std::filesystem::remove_all(swap_root, ec);
    std::cout << "ok app-dir-concurrent-swap-atomic" << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    require(argc == 2, "expected workerlet-core path");

    const std::string pool = "\"pool\":{\"workers\":1}";

    // 1. An env grant in the local document reaches the worker: the module
    //    and the exact env name are both authorized through the permissive
    //    host mirror, and the literal value arrives through workerlet:env.
    run_success_scenario(argv[1], "env-grant",
                         "{\"apiVersion\":\"workerlet/app-v4\","
                         "\"permissions\":{\"modules\":[\"workerlet:env\"],"
                         "\"env\":{\"WORKERLET_TEST_VAR\":{\"value\":\"granted-value\"}}}," +
                             pool + "}",
                         kEnvWorkerSource, 0, "/@workerlet/orders/env", "granted-value");

    // 2. A document that grants no env entries keeps the deny-all default:
    //    the module is usable, but reading the variable is denied (the
    //    runtime throws "environment access denied").
    run_success_scenario(argv[1], "env-denied",
                         "{\"apiVersion\":\"workerlet/app-v4\","
                         "\"permissions\":{\"modules\":[\"workerlet:env\"]}," +
                             pool + "}",
                         kEnvWorkerSource, 0, "/@workerlet/orders/env", "denied");

    // A minimal v2 manifest uses the deny-all baseline.
    run_success_scenario(argv[1], "minimal-manifest", R"({"apiVersion":"workerlet/app-v4"})",
                         kPlainWorkerSource, 0, "/@workerlet/orders/env", "plain-ok");

    // 4. A fetch egress grant is honored end-to-end against a loopback
    //    listener (permissive host mirror -> egress descriptors -> worker).
    {
        LoopbackFixture fixture = start_loopback_fixture("fetch-ok");
        const std::string workerlet_json = "{\"apiVersion\":\"workerlet/app-v4\","
                                           "\"permissions\":{\"modules\":[\"workerlet:env\"],"
                                           "\"fetch\":{\"allow\":[\"127.0.0.1:" +
                                           std::to_string(fixture.port) + "\"]}}," + pool + "}";
        run_success_scenario(argv[1], "fetch-egress-grant", workerlet_json, kEnvWorkerSource,
                             fixture.port, "/@workerlet/orders/fetch", "fetch-ok");
        fixture.thread.join();
    }

    // 5. worker.memoryMax is accepted locally and configures
    //    effective_max_request_body_bytes without setting RLIMIT_AS.
    run_success_scenario(
        argv[1], "worker-memory-max-accepted",
        R"json({"apiVersion":"workerlet/app-v4","permissions":{},"worker":{"memoryMax":"64MiB"},"pool":{"workers":1}})json",
        kPlainWorkerSource, 0, "/@workerlet/orders/env", "plain-ok");

    // 6. env valueFrom without --secrets-dir fails closed instead of
    //    degrading to an empty value.
    run_failure_scenario(
        argv[1], "value-from-rejected",
        "{\"apiVersion\":\"workerlet/app-v4\","
        "\"permissions\":{\"modules\":[\"workerlet:env\"],"
        "\"env\":{\"WORKERLET_TEST_VAR\":{\"valueFrom\":\"workerlet-test-secret\"}}}," +
            pool + "}",
        "valueFrom is unavailable in local mode");

    // Startup requires an application manifest.
    run_failure_scenario(argv[1], "missing-required", "", "cannot find");

    // 8. The schema still runs first: an unknown field fails closed.
    run_failure_scenario(argv[1], "unknown-field-rejected",
                         "{\"apiVersion\":\"workerlet/app-v4\",\"permissions\":{},"
                         "\"notAField\":true," +
                             pool + "}",
                         "rejected at");

    // 9. `entry` is honored locally when the bundle is supplied inline.
    run_success_scenario(argv[1], "entry-overridden-by-explicit-bundle",
                         "{\"apiVersion\":\"workerlet/app-v4\",\"entry\":\"bundle.mjs\","
                         "\"permissions\":{}," +
                             pool + "}",
                         kPlainWorkerSource, 0, "/@workerlet/orders/env", "plain-ok");

    // 10. pool.queue* arms the bounded admission queue locally.
    run_success_scenario(argv[1], "pool-queue-armed",
                         "{\"apiVersion\":\"workerlet/app-v4\",\"permissions\":{},"
                         "\"pool\":{\"workers\":1,"
                         "\"queueRequests\":8}}",
                         kPlainWorkerSource, 0, "/@workerlet/orders/env", "plain-ok");

    // 11. Binding development uses the same app-v2 declaration and
    //     workerlet:binding/<id> facade as managed mode.
    const auto echo_registry = make_binding_registry(
        R"({"apiVersion":"workerlet/binding-v2","permissions":{"modules":[]}})",
        "export default ({config}) => ({echo(input) {return config.prefix + input;}});");
    run_success_scenario(
        argv[1], "binding-call",
        R"json({"apiVersion":"workerlet/app-v4","permissions":{},"bindings":{"echo":{"config":{"prefix":"binding:"}}}})json",
        "import echo from 'workerlet:binding/echo';"
        "export default { async fetch() {"
        "  return new Response(await echo.echo('ok'));"
        "} };",
        0, "/@workerlet/orders/binding", "binding:ok", echo_registry);

    run_failure_scenario(
        argv[1], "binding-memory-budget",
        R"json({"apiVersion":"workerlet/app-v4","worker":{"memoryMax":"73MiB","jsHeap":"64MiB"},"bindings":{"echo":{}},"pool":{"workers":1}})json",
        "insufficient worker memory for Binding heaps", echo_registry);

    // At exactly 2 MiB, bootstrap may fit on some builds. Otherwise the Host
    // must get a setup error, never EOF from a failed native assertion.
    {
        const std::string manifest = "workerlet-test-binding-bootstrap.json";
        write_json_file(
            manifest,
            R"json({"apiVersion":"workerlet/app-v4","worker":{"memoryMax":"74MiB","jsHeap":"64MiB"},"bindings":{"echo":{}},"pool":{"workers":1}})json");
        int ready[2];
        require(workerlet::win32::create_socket_pair(ready), "cannot create READY pipe");
        auto options = make_options(argv[1], ready[1]);
        options.workerlet_json_path = manifest;
        options.binding_registry = echo_registry;
        workerlet::host::LocalDevHost server(std::move(options));
        std::string error;
        const std::vector<std::uint8_t> bundle(kPlainWorkerSource.begin(),
                                               kPlainWorkerSource.end());
        const bool started = server.start(bundle, &error);
        require(started ||
                    error.find("binding runtime creation failed for echo") != std::string::npos,
                "unexpected Binding bootstrap outcome: " + error);
        server.request_stop();
        require(server.wait(&error), "bootstrap boundary shutdown failed: " + error);
        close(ready[0]);
        close(ready[1]);
        remove(manifest.c_str());
    }

    // One app port list must reach both endpoints authorized by separate manifest rules.
    {
        auto first = start_loopback_fixture("first");
        auto second = start_loopback_fixture("second");
        const std::string first_port = std::to_string(first.port);
        const std::string second_port = std::to_string(second.port);
        const auto registry = make_binding_registry(
            R"({"apiVersion":"workerlet/binding-v2","sandbox":{"requires":["network-client"]},)"
            R"("permissions":{"modules":[],"net":{"allow":["127.0.0.1:)" +
                first_port + R"(","127.0.0.1:)" + second_port + R"("]}}})",
            R"(export default () => ({async read(port) {
                   const response = await fetch('http://127.0.0.1:' + port);
                   return await response.text();
               }});)");
        const std::string manifest =
            R"({"apiVersion":"workerlet/app-v4","bindings":{"echo":{"permissions":{"net":{"allow":["127.0.0.1:)" +
            first_port + "," + second_port + R"("]}}}}})";
        const std::string source =
            "import echo from 'workerlet:binding/echo'; export default {async fetch() {"
            "return new Response(await echo.read(" +
            first_port + ") + await echo.read(" + second_port + "));}};";
        run_success_scenario(argv[1], "binding-port-list", manifest, source, 0,
                             "/@workerlet/orders/binding", "firstsecond", registry);
        first.thread.join();
        second.thread.join();
    }

    // 12. A Binding declaration without a Host Registry / --bindings-dir fails
    //     closed instead of using a global search path.
    run_failure_scenario(
        argv[1], "binding-registry-required",
        R"json({"apiVersion":"workerlet/app-v4","permissions":{},"bindings":{"echo":{"config":{"prefix":"binding:"}}}})json",
        "bindings require --bindings-dir", {});

    // 13. Binding secret references without --secrets-dir fail closed.
    run_failure_scenario(
        argv[1], "binding-secret-rejected",
        R"json({"apiVersion":"workerlet/app-v4","permissions":{},"bindings":{"echo":{"secrets":{"password":{"valueFrom":"echo-password"}}}}})json",
        "binding secrets are unavailable in local mode", echo_registry);

    // 14. Symlink / NTFS directory junction app_dir is rejected (P2 #12).
    run_reparse_app_dir_rejected(argv[1]);

    // 15. Concurrent app_dir swap/rename between workerlet.json and entry read stays anchored (P2 #12).
    run_concurrent_dir_swap_atomic(argv[1]);

#if defined(__linux__)
    // Keep the probe socket above the old select()/FD_SETSIZE boundary. The
    // health probe must handle ordinary high-numbered process descriptors.
    std::vector<int> high_descriptors;
    while (high_descriptors.empty() || high_descriptors.back() < 1024) {
        const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        require(fd >= 0, "could not allocate a high descriptor for the health probe");
        high_descriptors.push_back(fd);
    }
    run_success_scenario(argv[1], "high-descriptor-health-probe",
                         R"({"apiVersion":"workerlet/app-v4"})", kPlainWorkerSource, 0,
                         "/@workerlet/orders/high-fd", "plain-ok");
    for (const int fd : high_descriptors) {
        close(fd);
    }
#endif

    std::cout << "PASS" << std::endl;
    return 0;
}
