// Frozen M1D managed executable RED suite.
//
// This is intentionally a process test, not another direct coordinator
// call. It proves that workerlet has a production managed mode independent
// of the benchmark-only single-worker fixture: host.json is validated and
// compiled, the long-lived Unix Admin service exposes a real source deploy,
// the warmed worker remains owned by the process, and SIGTERM closes the
// control plane and reaps that worker within a bounded time.

#include <jansson.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#if defined(__SANITIZE_THREAD__)
#define WORKERLET_TEST_TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define WORKERLET_TEST_TSAN_BUILD 1
#endif
#endif
#if !defined(WORKERLET_TEST_TSAN_BUILD)
#define WORKERLET_TEST_TSAN_BUILD 0
#endif

// Preserve the existing TSan-only 8x test-driver wait scale for both
// compiler families: GCC uses __SANITIZE_THREAD__, while Clang uses
// __has_feature(thread_sanitizer). Other configurations keep their waits.
constexpr int kTestWaitScale = WORKERLET_TEST_TSAN_BUILD ? 8 : 1;

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

pid_t child_process = -1;
bool owns_adopted_children = false;

// Only this test driver's descendants are eligible. A deliberate Host
// crash and a failing fixture must not leave Workers under init; these
// explicit cleanup exits never count as a successful product reap.
bool cleanup_adopted_children(const char* reason) {
    if (!owns_adopted_children)
        return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
        std::error_code error;
        for (std::filesystem::directory_iterator it("/proc/self/task", error), end;
             it != end && !error; it.increment(error)) {
            std::ifstream children(it->path() / "children");
            long pid = 0;
            while (children >> pid)
                (void)kill(static_cast<pid_t>(pid), SIGKILL);
        }
        int status = 0;
        pid_t reaped;
        while ((reaped = waitpid(-1, &status, WNOHANG)) > 0) {
            std::cerr << "FIXTURE_CHILD_CLEANUP reason=" << reason << " pid=" << reaped
                      << " status=" << status << '\n';
        }
        if (reaped == -1 && errno == ECHILD)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

[[noreturn]] void fail(const std::string& message) {
    if (child_process > 0) {
        (void)kill(child_process, SIGKILL);
        int ignored = 0;
        (void)waitpid(child_process, &ignored, 0);
        child_process = -1;
    }
    (void)cleanup_adopted_children("failed-fixture");
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

void write_file(const std::string& path, const std::string& bytes) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    require(fd >= 0, "cannot create managed executable fixture file");
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t count = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count > 0, "cannot write managed executable fixture file");
        offset += static_cast<std::size_t>(count);
    }
    require(close(fd) == 0, "cannot close managed executable fixture file");
}

void replace_file(const std::string& path, const std::string& bytes) {
    const int fd = open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    require(fd >= 0, "cannot replace managed executable fixture file");
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t count = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count > 0, "cannot replace managed executable fixture file");
        offset += static_cast<std::size_t>(count);
    }
    require(close(fd) == 0, "cannot close replaced managed executable fixture file");
}

std::string read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "cannot read managed executable fixture file");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

struct Fixture {
    std::string root = "/tmp/workerlet-managed-executable-XXXXXX";
    std::string applications_root;
    std::string state_root;
    std::string secret_root;
    std::string run_root;
    std::string socket_path;
    std::string host_config;
    std::string diagnostics_path;
    std::string blocking_worker_path;

    Fixture() {
        require(mkdtemp(root.data()) != nullptr, "cannot create managed executable fixture");
        applications_root = root + "/applications";
        state_root = root + "/state";
        secret_root = root + "/secrets";
        run_root = root + "/run";
        socket_path = run_root + "/admin.sock";
        host_config = root + "/host.json";
        diagnostics_path = root + "/host.stderr";
        blocking_worker_path = root + "/blocking-worker";
        require(mkdir(applications_root.c_str(), 0700) == 0 &&
                    mkdir(state_root.c_str(), 0700) == 0 && mkdir(secret_root.c_str(), 0700) == 0 &&
                    mkdir(run_root.c_str(), 0700) == 0,
                "cannot create managed executable directory tree");
        create_application("orders");

        // Every path and authority is explicit.
        const std::string document = "{\"apiVersion\":\"workerlet/host-v2\","
                                     "\"paths\":{\"applications\":\"" +
                                     applications_root + "\",\"state\":\"" + state_root +
                                     "\",\"secrets\":\"" + secret_root +
                                     "/{application}\"},"
                                     "\"admin\":{\"unix\":\"" +
                                     socket_path +
                                     "\"},"
                                     "\"listeners\":[{\"name\":\"default\",\"tcp\":\"127.0.0.1:0\","
                                     "\"routing\":{\"mode\":\"path\"}}],"
                                     "\"permissions\":{\"modules\":[\"workerlet:env\"],"
                                     "\"environmentNames\":[\"APP_*\"],\"fsReadRoots\":[],"
                                     "\"fetchTargets\":[],\"storageNamespaces\":[],"
                                     "\"stdioStreams\":[]},"
                                     "\"isolation\":{\"mode\":\"strict\",\"required\":[]},"
                                     "\"maximums\":{\"request\":{\"maxInflight\":10000}},"
                                     "\"capacity\":{\"workersTotal\":1}}";
        write_file(host_config, document);
        write_file(blocking_worker_path, "#!/bin/sh\nexec /bin/sleep 30\n");
        require(chmod(blocking_worker_path.c_str(), 0700) == 0,
                "cannot make blocking worker fixture executable");
    }

    // The fetch_body parameter lets a multi-App E2E give each App a
    // distinct response so cross-App routing bleed is observable.
    void create_application(const std::string& application,
                            const std::string& fetch_body = "managed-executable-ok") {
        const std::string app = applications_root + "/" + application;
        require(mkdir(app.c_str(), 0700) == 0, "cannot create managed executable App fixture");
        create_version(application, "v1", fetch_body);
    }

    void create_version(const std::string& application, const std::string& version_id,
                        const std::string& fetch_body = "managed-executable-ok") {
        const std::string version = applications_root + "/" + application + "/" + version_id;
        require(mkdir(version.c_str(), 0700) == 0,
                "cannot create managed executable Version fixture");
        write_file(
            version + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1}})json");
        write_file(version + "/bundle.mjs",
                   "export default { fetch: () => new Response('" + fetch_body + "') };");
    }

    void replace_host_text(const std::string& old_text, const std::string& new_text) {
        std::string document = read_file(host_config);
        const std::size_t offset = document.find(old_text);
        require(offset != std::string::npos, "managed host.json mutation target is absent");
        document.replace(offset, old_text.size(), new_text);
        replace_file(host_config, document);
    }

    ~Fixture() {
        if (child_process > 0) {
            (void)kill(child_process, SIGKILL);
            int ignored = 0;
            (void)waitpid(child_process, &ignored, 0);
            child_process = -1;
        }
        std::error_code ignored;
        (void)std::filesystem::remove_all(root, ignored);
    }

    std::string diagnostics() const {
        std::ifstream input(diagnostics_path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
};

void start_host_with_config(const Fixture& fixture, const char* host, const char* worker,
                            const char* config_path) {
    const int diagnostics =
        open(fixture.diagnostics_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    require(diagnostics >= 0, "cannot create managed executable diagnostics file");
    child_process = fork();
    require(child_process >= 0, "cannot fork managed Host executable");
    if (child_process == 0) {
        (void)dup2(diagnostics, STDERR_FILENO);
        close(diagnostics);
        execl(host, host, "--mode", "managed", "--host-config", config_path, "--worker", worker,
              static_cast<char*>(nullptr));
        _exit(127);
    }
    close(diagnostics);
}

void start_host(const Fixture& fixture, const char* host, const char* worker) {
    start_host_with_config(fixture, host, worker, fixture.host_config.c_str());
}

void require_startup_rejected(const Fixture& fixture, std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    for (;;) {
        struct stat socket_metadata = {};
        require(lstat(fixture.socket_path.c_str(), &socket_metadata) != 0,
                "invalid managed configuration published Admin readiness");
        int status = 0;
        const pid_t waited = waitpid(child_process, &status, WNOHANG);
        require(waited >= 0, "cannot inspect rejected managed Host");
        if (waited == child_process) {
            child_process = -1;
            require(WIFEXITED(status) && WEXITSTATUS(status) != 0,
                    "invalid managed configuration exited successfully");
            return;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "invalid managed configuration blocked Host startup");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void wait_for_socket(const Fixture& fixture) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
    for (;;) {
        // Readiness means "the Admin listener accepts connections", not "a
        // socket pathname exists". Crash-injection phases SIGKILL the host
        // and leave its socket file behind; the next start_host() phase
        // removes the stale pathname under the evidence rule and rebinds,
        // so waiting on the bare pathname would connect to a dead listener
        // (ECONNREFUSED) in the window before the new host's bind+listen.
        // Probe with connect(): only a live listener returns success.
        require(fixture.socket_path.size() < sizeof(sockaddr_un{}.sun_path),
                "managed Admin socket path is too long");
        const int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        require(probe >= 0, "cannot create managed Admin readiness probe");
        struct sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, fixture.socket_path.c_str(), fixture.socket_path.size() + 1);
        const int probe_result =
            connect(probe, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
        close(probe);
        if (probe_result == 0) {
            return;
        }
        int status = 0;
        const pid_t waited = waitpid(child_process, &status, WNOHANG);
        require(waited >= 0, "cannot inspect managed Host process");
        if (waited == child_process) {
            child_process = -1;
            fail("managed Host exited before binding Admin: " + fixture.diagnostics());
        }
        require(std::chrono::steady_clock::now() < deadline,
                "managed Host did not bind Admin: " + fixture.diagnostics());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

int connect_admin(const std::string& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(fd >= 0, "cannot create managed Admin client");
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    require(path.size() < sizeof(address.sun_path), "managed Admin socket path is too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    require(connect(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) == 0,
            "cannot connect to managed Admin socket");
    const struct timeval timeout = {5, 0};
    require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            "cannot bound managed Admin response");
    return fd;
}

std::string http_request(const std::string& path, const std::string& request) {
    const int fd = connect_admin(path);
    std::size_t offset = 0;
    while (offset < request.size()) {
#if defined(MSG_NOSIGNAL)
        const ssize_t count =
            send(fd, request.data() + offset, request.size() - offset, MSG_NOSIGNAL);
#else
        const ssize_t count = send(fd, request.data() + offset, request.size() - offset, 0);
#endif
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count > 0, "cannot send managed Admin request");
        offset += static_cast<std::size_t>(count);
    }
    require(shutdown(fd, SHUT_WR) == 0, "cannot finish managed Admin request");
    std::string response;
    char buffer[2048];
    for (;;) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count >= 0,
                (std::string("managed Admin response failed: ") + std::strerror(errno)).c_str());
        if (count == 0) {
            break;
        }
        response.append(buffer, static_cast<std::size_t>(count));
    }
    close(fd);
    return response;
}

json_t* parse_response(const std::string& response, unsigned status) {
    require(response.rfind("HTTP/1.1 " + std::to_string(status) + " ", 0) == 0,
            "managed Admin returned the wrong HTTP status: " + response);
    const std::size_t boundary = response.find("\r\n\r\n");
    require(boundary != std::string::npos, "managed Admin returned an incomplete HTTP response");
    const std::string body = response.substr(boundary + 4);
    json_error_t error = {};
    json_t* root = json_loadb(body.data(), body.size(), JSON_REJECT_DUPLICATES, &error);
    require(root != nullptr && json_is_object(root), "managed Admin returned invalid JSON");
    return root;
}

std::string deploy(const Fixture& fixture, const std::string& application = "orders",
                   const std::string& version = "v1", const std::string& tenant = "") {
    const std::string body = "{\"app\":\"" + application + "\",\"version\":\"" + version + "\"" +
                             (tenant.empty() ? "" : ",\"tenant\":\"" + tenant + "\"") + "}";
    const std::string request = "POST /v1/deploy HTTP/1.1\r\nHost: local\r\n"
                                "Content-Type: application/json\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" + body;
    json_t* response = parse_response(http_request(fixture.socket_path, request), 202);
    json_t* id = json_object_get(response, "operationId");
    require(json_is_string(id), "managed deploy omitted its operation ID");
    const std::string operation = json_string_value(id);
    json_decref(response);
    return operation;
}

std::string wait_terminal_state(const Fixture& fixture, const std::string& operation) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
    for (;;) {
        const std::string request =
            "GET /v1/operations/" + operation + " HTTP/1.1\r\nHost: local\r\n\r\n";
        json_t* response = parse_response(http_request(fixture.socket_path, request), 200);
        json_t* state = json_object_get(response, "state");
        require(json_is_string(state), "managed operation omitted its state");
        const std::string value = json_string_value(state);
        json_decref(response);
        if (value == "active" || value == "failed") {
            return value;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "managed executable operation did not become terminal");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void wait_active(const Fixture& fixture, const std::string& operation) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
    for (;;) {
        const std::string request =
            "GET /v1/operations/" + operation + " HTTP/1.1\r\nHost: local\r\n\r\n";
        json_t* response = parse_response(http_request(fixture.socket_path, request), 200);
        json_t* state = json_object_get(response, "state");
        require(json_is_string(state), "managed operation omitted its state");
        const std::string value = json_string_value(state);
        json_decref(response);
        require(value != "failed",
                "managed executable's real deploy failed: " + fixture.diagnostics());
        if (value == "active") {
            return;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "managed executable deploy did not become active");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void require_active_app(const Fixture& fixture, const std::string& application = "orders",
                        const std::string& version = "v1") {
    json_t* response =
        parse_response(http_request(fixture.socket_path, "GET /v1/apps/" + application +
                                                             " HTTP/1.1\r\nHost: local\r\n\r\n"),
                       200);
    require(json_is_true(json_object_get(response, "active")) &&
                json_is_string(json_object_get(response, "version")) &&
                std::string(json_string_value(json_object_get(response, "version"))) == version &&
                json_is_string(json_object_get(response, "generation")),
            "managed executable did not retain its active worker state");
    json_decref(response);
}

void stop_host(const Fixture& fixture) {
    require(kill(child_process, SIGTERM) == 0, "cannot signal managed Host");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(8 * kTestWaitScale);
    int status = 0;
    for (;;) {
        const pid_t waited = waitpid(child_process, &status, WNOHANG);
        require(waited >= 0, "cannot wait for managed Host shutdown");
        if (waited == child_process) {
            child_process = -1;
            break;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "managed Host did not stop within its shutdown bound");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "managed Host shutdown was not clean: " + fixture.diagnostics());
    if (owns_adopted_children) {
        int orphan_status = 0;
        pid_t orphan;
        do {
            orphan = waitpid(-1, &orphan_status, WNOHANG);
        } while (orphan < 0 && errno == EINTR);
        require(
            orphan == -1 && errno == ECHILD,
            "clean Host shutdown left an adopted live or zombie child (probe cleanup cannot count as product reap)");
    }
    struct stat metadata = {};
    require(lstat(fixture.socket_path.c_str(), &metadata) != 0 && errno == ENOENT,
            "managed Host left its Admin socket after shutdown");
}

// M2 item 2a crash injection: SIGKILL the Host and require it actually died
// from the signal — the audit anchor proving the crash landed where the
// test says it did (no clean-shutdown path ran, nothing was drained).
void kill_host() {
    require(kill(child_process, SIGKILL) == 0, "cannot SIGKILL managed Host");
    int status = 0;
    require(waitpid(child_process, &status, 0) == child_process,
            "cannot wait for crashed managed Host");
    child_process = -1;
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
            "managed Host did not die from SIGKILL");
    require(cleanup_adopted_children("intentional-host-crash"),
            "intentional crash descendants did not finish fixture cleanup");
}

bool path_exists(const std::string& path) {
    struct stat metadata = {};
    return stat(path.c_str(), &metadata) == 0;
}

// Picks a likely-free loopback port by binding :0 and closing. The
// listener sets SO_REUSEADDR, so the small race is harmless.
int pick_port() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "cannot create the TCP port probe");
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    require(bind(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) == 0,
            "cannot bind the TCP port probe");
    socklen_t length = sizeof(address);
    require(getsockname(fd, reinterpret_cast<struct sockaddr*>(&address), &length) == 0,
            "cannot read the probed TCP port");
    const int port = ntohs(address.sin_port);
    close(fd);
    require(port > 0, "the TCP port probe returned an invalid port");
    return port;
}

// Replaces the fixture's default listener with `count` path-mode public
// listener entries bound to `port`. count > 1 models the single-listener
// fail-closed gate, which must reject startup before any bind.
void add_public_listener(Fixture& fixture, int port, unsigned count = 1) {
    std::string fragment = "\"listeners\":[";
    for (unsigned index = 0; index < count; ++index) {
        if (index > 0) {
            fragment += ",";
        }
        fragment += "{\"name\":\"public-" + std::to_string(index) +
                    "\",\"tcp\":\"127.0.0.1:" + std::to_string(port) +
                    "\",\"publicOrigin\":\"http://localhost\","
                    "\"trusted\":false,\"routing\":{\"mode\":\"path\"}}";
    }
    fragment += "]";
    fixture.replace_host_text("\"listeners\":[{\"name\":\"default\",\"tcp\":\"127.0.0.1:0\","
                              "\"routing\":{\"mode\":\"path\"}}]",
                              fragment);
}

// One raw HTTP/1.1 exchange against the TCP data-plane listener; reads
// until a Content-Length body, a chunked body's terminal 0-chunk, or the
// connection close. Mirrors the listener contract harness's framing.
struct HttpResponse {
    int status = 0;
    std::string body;
};

int start_tcp_request(int port, const std::string& request) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "cannot create the data-plane HTTP socket");
    const struct timeval timeout = {10, 0};
    require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            "cannot set the data-plane receive timeout");
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    require(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1,
            "cannot build the loopback data-plane address");
    require(connect(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) == 0,
            "cannot connect to the data-plane listener");
    std::size_t sent = 0;
    while (sent < request.size()) {
        const ssize_t count = send(fd, request.data() + sent, request.size() - sent, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count > 0, "cannot write the data-plane request");
        sent += static_cast<std::size_t>(count);
    }
    return fd;
}

HttpResponse http_exchange_tcp(int port, const std::string& request) {
    const int fd = start_tcp_request(port, request);
    std::string wire;
    char buffer[4096];
    bool done = false;
    bool chunked = false;
    std::string chunked_body;
    while (!done) {
        const ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count >= 0, "data-plane HTTP exchange failed or timed out");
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
                chunked_body.append(wire, line_end + 2, size);
                pos = line_end + 2 + size + 2;
            }
        }
    }
    close(fd);
    HttpResponse response;
    const std::string::size_type code_start = wire.find(' ');
    if (code_start != std::string::npos) {
        response.status = std::atoi(wire.c_str() + code_start + 1);
    }
    const std::string::size_type head_end = wire.find("\r\n\r\n");
    if (head_end != std::string::npos) {
        response.body = chunked ? chunked_body : wire.substr(head_end + 4);
    }
    return response;
}

// The data-plane equivalent of require(): a status+body assertion whose
// message carries both observed values.
void require_http(const HttpResponse& response, int status, const std::string& body,
                  const std::string& context) {
    require(response.status == status && response.body == body,
            context + " (status " + std::to_string(response.status) + ", body '" + response.body +
                "')");
}

std::string retire(const Fixture& fixture, const std::string& application) {
    const std::string request = "POST /v1/apps/" + application +
                                "/retire HTTP/1.1\r\nHost: local\r\nContent-Length: 0\r\n\r\n";
    json_t* response = parse_response(http_request(fixture.socket_path, request), 202);
    json_t* id = json_object_get(response, "operationId");
    require(json_is_string(id), "managed retire omitted its operation ID");
    const std::string operation = json_string_value(id);
    json_decref(response);
    return operation;
}

// The generation digest the deployed active.json references.
std::string active_generation(const Fixture& fixture) {
    json_t* root = json_loads(read_file(fixture.state_root + "/apps/orders/active.json").c_str(),
                              JSON_REJECT_DUPLICATES, nullptr);
    require(root != nullptr && json_is_object(root), "cannot parse the active state document");
    json_t* generation = json_object_get(root, "generation");
    require(json_is_string(generation), "active state document has no generation");
    const std::string value = json_string_value(generation);
    json_decref(root);
    return value;
}

// --- item 5a: worker crash observation helpers ---
//
// The managed worker is the Host's direct child (workerlet_worker_spawn_ex uses
// posix_spawn). Linux /proc exposes the Host's live children; a SIGKILLed
// worker stays in the children list as a zombie (the Host reaps it only
// when it destroys the workerlet_worker), so the state char in
// /proc/<pid>/stat distinguishes a LIVE worker from its corpse.

std::vector<long> live_worker_children() {
    // /proc attributes a child to the thread that created it (posix_spawn
    // runs on whichever Host thread executes the deploy), so the leader's
    // own children file is not enough: scan every thread's children list.
    std::vector<long> live;
    const std::string task_dir = "/proc/" + std::to_string(child_process) + "/task";
    for (const auto& entry : std::filesystem::directory_iterator(task_dir)) {
        std::ifstream input(entry.path().string() + "/children");
        std::string token;
        while (input >> token) {
            std::ifstream stat("/proc/" + token + "/stat");
            std::string fields;
            std::getline(stat, fields);
            // /proc/<pid>/stat is "pid (comm) state ...": the state char
            // is the first character after the final ") " (comm may
            // contain spaces).
            const std::string::size_type state = fields.rfind(") ");
            if (state != std::string::npos && state + 2 < fields.size() &&
                fields[state + 2] != 'Z') {
                live.push_back(std::stol(token));
            }
        }
    }
    return live;
}

// The single live managed worker's pid, or -1 when none (or more than
// one, which the single-worker App model never produces).
long current_worker_pid() {
    const std::vector<long> live = live_worker_children();
    if (live.size() != 1) {
        return -1;
    }
    return live[0];
}

// The single live managed worker's pid, polled: the active-state write
// and the replacement's /proc entry do not commit atomically, and a
// crash-looping replacement can die a moment after the state flips — a
// one-shot scan races both windows. Returns the pid or fails with the
// Host diagnostics once the deadline passes.
long wait_current_worker(const Fixture& fixture) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
    while (std::chrono::steady_clock::now() < deadline) {
        const long pid = current_worker_pid();
        if (pid > 0) {
            return pid;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fail("no live managed worker: " + fixture.diagnostics());
    return -1; // unreachable
}

// Waits for the Host to spawn a replacement worker after `exited` was
// SIGKILLed — the first LIVE child whose pid differs. Dies with the Host
// diagnostics if no replacement arrives (the item-5a wiring is absent).
long wait_replacement(const Fixture& fixture, long exited) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
    while (std::chrono::steady_clock::now() < deadline) {
        for (const long pid : live_worker_children()) {
            if (pid != exited) {
                return pid;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fail("managed Host did not replace the crashed worker: " + fixture.diagnostics());
    return -1; // unreachable
}

// After the instability budget is exceeded the Host must publish the
// quarantined tombstone (state=quarantined, CRASH_BUDGET_EXCEEDED), report
// the App inactive on the Admin API, and never spawn another worker.
void require_quarantined(const Fixture& fixture) {
    const std::string tombstone = fixture.state_root + "/apps/orders/active.json";
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
    bool published = false;
    while (std::chrono::steady_clock::now() < deadline) {
        json_t* root = json_loads(read_file(tombstone).c_str(), JSON_REJECT_DUPLICATES, nullptr);
        if (root != nullptr) {
            json_t* state = json_object_get(root, "state");
            json_t* reason = json_object_get(root, "reason");
            if (json_is_string(state) && json_is_string(reason) &&
                std::string(json_string_value(state)) == "quarantined" &&
                std::string(json_string_value(reason)) == "CRASH_BUDGET_EXCEEDED") {
                published = true;
            }
            json_decref(root);
        }
        if (published) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    require(published, "Host never published the quarantined tombstone: " + fixture.diagnostics());
    json_t* apps = parse_response(
        http_request(fixture.socket_path, "GET /v1/apps/orders HTTP/1.1\r\nHost: local\r\n\r\n"),
        200);
    require(json_is_false(json_object_get(apps, "active")),
            "quarantined App still reports active on the Admin API");
    json_decref(apps);
    // The quarantine's own teardown of the current worker may still be
    // in flight when the tombstone lands (the Host writes the tombstone
    // before destroying the worker, and a slow ASan teardown can take
    // hundreds of milliseconds): first drain it, then verify the window.
    const auto drain = std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
    while (!live_worker_children().empty() && std::chrono::steady_clock::now() < drain) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    require(live_worker_children().empty(),
            "worker never left after quarantine: " + fixture.diagnostics());
    // The quarantine stops automatic replacement: a window strictly longer
    // than the replacement backoff must stay worker-less.
    const auto quiet = std::chrono::steady_clock::now() + std::chrono::seconds(3 * kTestWaitScale);
    while (std::chrono::steady_clock::now() < quiet) {
        require(
            live_worker_children().empty(), "Host spawned a worker after quarantine; live pids: " +
                                                [&] {
                                                    std::string pids;
                                                    for (const long pid : live_worker_children()) {
                                                        pids += std::to_string(pid) + " ";
                                                    }
                                                    return pids;
                                                }() +
                                                "; " + fixture.diagnostics());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// Drives the crash loop to quarantine against the explicitly configured
// small budget (maxEvents=2: the 3rd window event exceeds it): SIGKILL the
// live worker and wait for its replacement twice; the third kill must not
// be replaced — the Host quarantines instead. Returns the generation that
// was active when the loop started.
std::string crash_to_quarantine(const Fixture& fixture) {
    const std::string generation = active_generation(fixture);
    long worker = wait_current_worker(fixture);
    for (int event = 1; event <= 2; ++event) {
        require(kill(worker, SIGKILL) == 0, "cannot SIGKILL the managed worker");
        worker = wait_replacement(fixture, worker);
    }
    require(kill(worker, SIGKILL) == 0, "cannot SIGKILL the managed worker");
    require_quarantined(fixture);
    return generation;
}

// Explicitly configured small instability budget: the crash-loop tests
// must not depend on the default policy to reach quarantine within a test
// deadline.
void configure_small_crash_budget(Fixture& fixture) {
    fixture.replace_host_text("\"capacity\":{\"workersTotal\":1}}",
                              "\"capacity\":{\"workersTotal\":1},"
                              "\"recovery\":{\"crashBudget\":{\"maxEvents\":2,"
                              "\"window\":\"60s\"}}}");
}

// Plants a crashed deploy's staging remnant under stateRoot/staging/<op>.
// Recovery must never treat it as an error, never clean it, and never let
// it become the active generation. complete=false models a crash while a
// staging file was being written (boundary #1: no COMPLETE); complete=true
// models a crash after COMPLETE but before the generation rename (boundary
// #2/#3: every staging file is visible, nothing was published).
void plant_staging_remnant(const Fixture& fixture, const std::string& op, bool complete) {
    const std::string staging_root = fixture.state_root + "/staging";
    require(mkdir(staging_root.c_str(), 0700) == 0 || errno == EEXIST,
            "cannot ensure the staging root exists");
    const std::string dir = staging_root + "/" + op;
    require(mkdir(dir.c_str(), 0700) == 0, "cannot plant staging remnant directory");
    write_file(dir + "/bundle.bin", "half of a bundle");
    if (!complete) {
        return;
    }
    write_file(dir + "/source.bin", "source");
    write_file(dir + "/effective.json", "{}");
    write_file(dir + "/env.json", "[]");
    write_file(dir + "/workerlet.json", "{}");
    write_file(dir + "/artifact.json", "{}");
    write_file(dir + "/generation.json", "{}");
    write_file(dir + "/COMPLETE", "");
}

void install_held_orders_stream(const Fixture& fixture) {
    replace_file(fixture.applications_root + "/orders/v1/bundle.mjs", R"js(
        export default { fetch() {
            const chunk = new TextEncoder().encode("data: held\n\n");
            let timer;
            return new Response(new ReadableStream({
                start(c) {
                    c.enqueue(chunk);
                    timer = setInterval(() => c.enqueue(chunk), 100);
                },
                cancel() { clearInterval(timer); }
            }), {headers: {"Content-Type": "text/event-stream"}});
        } };
    )js");
}

int open_held_orders_stream(int port) {
    const int fd = start_tcp_request(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                           "Host: localhost\r\nConnection: close\r\n\r\n");
    std::string response;
    char bytes[1024];
    while (response.find("data: held") == std::string::npos) {
        const auto n = recv(fd, bytes, sizeof(bytes), 0);
        require(n > 0, "did not receive data from the live stream: " + response);
        response.append(bytes, static_cast<std::size_t>(n));
    }
    require(response.rfind("HTTP/1.1 200 ", 0) == 0, "stream returned a non-200 response");
    return fd;
}

int run_tenant_memory_cgroup(Fixture& fixture, const char* host, const char* worker,
                             const std::filesystem::path& group_root) {
    const int port = pick_port();
    replace_file(fixture.host_config,
                 R"({"apiVersion":"workerlet/host-v2","paths":{"applications":")" +
                     fixture.applications_root + R"(","state":")" + fixture.state_root +
                     R"(","secrets":")" + fixture.secret_root +
                     R"(/{application}"},"admin":{"unix":")" + fixture.socket_path +
                     R"("},"listeners":[{"name":"public","tcp":"127.0.0.1:)" +
                     std::to_string(port) + R"(","routing":{"mode":"path"}}],)" +
                     R"("isolation":{"mode":"strict","required":["cgroup-v2"],"cgroupRoot":")" +
                     group_root.string() + R"("},"capacity":{"workersTotal":4},)" +
                     R"("defaults":{"worker":{"memoryMax":"192MiB"}},)" +
                     R"("tenancy":{"defaultQuota":{"hardMemory":"384MiB"},)" +
                     R"("overrides":{"other":{"hardMemory":"512MiB"}}}})");
    fixture.create_application("billing");
    fixture.create_application("catalog");
    fixture.create_version("orders", "v2", "orders-v2");
    for (const auto* version : {"orders/v1", "orders/v2", "billing/v1", "catalog/v1"}) {
        replace_file(
            fixture.applications_root + "/" + version + "/workerlet.json",
            R"({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","pool":{"workers":1}})");
    }
    install_held_orders_stream(fixture);
    start_host(fixture, host, worker);
    wait_for_socket(fixture);
    std::set<long> known;
    auto deploy_one = [&](const char* app, const char* version, const char* tenant) {
        wait_active(fixture, deploy(fixture, app, version, tenant));
        const auto live = live_worker_children();
        const std::set<long> now(live.begin(), live.end());
        std::vector<long> added;
        std::set_difference(now.begin(), now.end(), known.begin(), known.end(),
                            std::back_inserter(added));
        require(now.size() == known.size() + 1 && added.size() == 1,
                std::string("expected a new resident worker alongside its peers: ") + app + "/" +
                    version);
        known = now;
        return added.front();
    };
    const long old_orders = deploy_one("orders", "v1", "shared");
    const int stream = open_held_orders_stream(port);
    const long billing = deploy_one("billing", "v1", "shared");
    const long catalog = deploy_one("catalog", "v1", "other");
    const long new_orders = deploy_one("orders", "v2", "shared");
    require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                         "Host: localhost\r\nConnection: close\r\n\r\n"),
                 200, "orders-v2", "the new orders generation must serve while v1 is draining");

    // cgroup.procs lists direct members. Accumulate each known PID into its ancestors so
    // the assertion is independent of tenant, app, generation, and worker directory names.
    std::map<std::filesystem::path, std::set<long>> members;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(group_root)) {
        if (!entry.is_directory()) {
            continue;
        }
        std::ifstream procs(entry.path() / "cgroup.procs");
        require(procs.is_open(), "cannot read cgroup.procs under " + entry.path().string());
        long pid;
        while (procs >> pid) {
            if (known.contains(pid)) {
                for (auto path = entry.path(); path != group_root; path = path.parent_path()) {
                    members[path].insert(pid);
                }
            }
        }
        require(procs.eof(), "invalid cgroup.procs under " + entry.path().string());
    }
    const std::set<long> shared{old_orders, new_orders, billing};
    bool shared_limit = false;
    bool other_limit = false;
    std::ostringstream observed;
    for (const auto& [group, pids] : members) {
        if (!std::filesystem::exists(group / "memory.max")) {
            continue; // A descendant can inherit a limit from a controller-enabled ancestor.
        }
        std::ifstream max_file(group / "memory.max");
        std::string limit;
        require(static_cast<bool>(max_file >> limit), "missing memory.max under " + group.string());
        observed << "\n  " << group.lexically_relative(group_root) << " memory.max=" << limit
                 << " workers=" << pids.size();
        if (pids == shared && limit == std::to_string(384ULL * 1024 * 1024)) {
            shared_limit = true;
        }
        if (pids == std::set<long>{catalog} && limit == std::to_string(512ULL * 1024 * 1024)) {
            other_limit = true;
        }
    }
    close(stream);
    stop_host(fixture);
    if (!shared_limit || !other_limit) {
        std::cerr << "FAIL: expected one 384 MiB cgroup covering both apps and both orders "
                     "generations, and an independent 512 MiB cgroup for catalog. Observed:"
                  << observed.str() << std::endl;
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    require(argc >= 2, "expected a managed test mode");
    const std::string mode = argv[1];
    require(argc == (mode == "host_managed_tenant_hard_memory_cgroup" ? 5 : 4),
            "expected mode, host, worker and a cgroup root for the tenant memory test");
#if defined(__linux__)
    require(prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0,
            "enable ownership of this fixture's crash descendants");
    owns_adopted_children = true;
#endif
    Fixture fixture;
    if (mode == "host_managed_tenant_hard_memory_cgroup") {
        return run_tenant_memory_cgroup(fixture, argv[2], argv[3], argv[4]);
    }
    if (mode == "host_managed_executable_binding_deploy") {
        // Binding v1 through the real workerlet process: the scanned
        // bindingsRoot snapshot, the effective compile, the worker
        // LOAD_BINDING load and the READY proof digest must all hold for
        // the deploy to reach active.
        const std::string bindings_root = fixture.root + "/bindings";
        require(mkdir(bindings_root.c_str(), 0700) == 0 &&
                    mkdir((bindings_root + "/mongo").c_str(), 0700) == 0,
                "cannot create bindingsRoot fixture");
        write_file(
            bindings_root + "/mongo/manifest.json",
            R"json({"apiVersion":"workerlet/binding-v1","sandbox":{"requires":["network-client"]},"permissions":{"modules":["workerlet:internal/core"],"net":{"allow":["127.0.0.1:27017"]},"env":[],"stdio":[]}})json");
        write_file(bindings_root + "/mongo/index.js",
                   "export default ({ config, secrets, log }) => {"
                   "  return { find(input) {"
                   "    return 'find:' + input.collection;"
                   "  } };"
                   "};");
        replace_file(
            fixture.host_config,
            "{\"apiVersion\":\"workerlet/host-v2\","
            "\"paths\":{\"applications\":\"" +
                fixture.applications_root + "\",\"state\":\"" + fixture.state_root +
                "\",\"secrets\":\"" + fixture.secret_root + "/{application}\",\"bindings\":\"" +
                bindings_root +
                "\"},"
                "\"admin\":{\"unix\":\"" +
                fixture.socket_path +
                "\"},"
                "\"listeners\":[{\"name\":\"public\",\"tcp\":\"127.0.0.1:0\",\"routing\":{\"mode\":\"path\"}}],"
                "\"permissions\":{\"modules\":[\"workerlet:env\"],\"environmentNames\":[\"APP_*\"]},"
                "\"isolation\":{\"mode\":\"strict\",\"required\":[]},"
                "\"maximums\":{\"request\":{\"maxInflight\":10000}},"
                "\"capacity\":{\"workersTotal\":1}}");
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"bindings":{"mongo":{"permissions":{"net":{"allow":["127.0.0.1:27017"]},"env":[],"stdio":[]},"config":{"database":"orders"}}},"pool":{"workers":1}})json");
        replace_file(fixture.applications_root + "/orders/v1/bundle.mjs",
                     "import mongo from 'workerlet:binding/mongo';"
                     "export default {"
                     "  fetch: async () => new Response("
                     "    'binding-executable-ok:' +"
                     "    await mongo.find({ collection: 'users' }))"
                     "};");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        require_active_app(fixture);
        stop_host(fixture);
        return 0;
    }
    if (mode == "host_managed_executable_binding_v2_blue_green_drain") {
        // Binding RPC v2 (M4A-M4D) under managed workerlet (`workerlet/host-v2`):
        // exercises Host-managed `paths.bindings` + `paths.secrets`, full canary
        // non-leakage across Admin, /metrics, diagnostics, and both committed
        // generation directories, M4D RpcTarget handles + asyncDispose, and
        // causally-gated M4B+M4C streaming Response pass-through whose post-cutover
        // and post-retire chunks cannot be pre-buffered before the Admin transition,
        // verifying exact generation/sequence/payload delivery to natural EOF and
        // clean `generation_drained` completion with zero crashes/replacements.
        const int port = pick_port();
        const int gate_fd = socket(AF_INET, SOCK_STREAM, 0);
        require(gate_fd >= 0, "cannot create Binding v2 causal gate listener");
        int reuse = 1;
        setsockopt(gate_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in gate_addr = {};
        gate_addr.sin_family = AF_INET;
        gate_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        gate_addr.sin_port = 0;
        require(bind(gate_fd, reinterpret_cast<const struct sockaddr*>(&gate_addr),
                     sizeof(gate_addr)) == 0 &&
                    listen(gate_fd, 4) == 0,
                "cannot bind/listen Binding v2 causal gate listener");
        socklen_t gate_len = sizeof(gate_addr);
        require(getsockname(gate_fd, reinterpret_cast<struct sockaddr*>(&gate_addr), &gate_len) ==
                    0,
                "cannot inspect Binding v2 causal gate port");
        const int gate_port = ntohs(gate_addr.sin_port);
        const struct timeval gate_tv = {10 * kTestWaitScale, 0};
        setsockopt(gate_fd, SOL_SOCKET, SO_RCVTIMEO, &gate_tv, sizeof(gate_tv));

        auto release_gate = [&](const std::string& expected_gen, const std::string& nonce) {
            const int conn = accept(gate_fd, nullptr, nullptr);
            require(conn >= 0, "Binding v2 causal gate did not receive worker fetch");
            setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &gate_tv, sizeof(gate_tv));
            std::string req;
            char buf[512];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = recv(conn, buf, sizeof(buf), 0);
                require(n > 0, "incomplete causal gate request: " + req);
                req.append(buf, static_cast<std::size_t>(n));
            }
            require(req.find("GET /gate?gen=" + expected_gen + " ") != std::string::npos,
                    "causal gate saw unexpected generation request: " + req);
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(nonce.size()) +
                "\r\nConnection: close\r\n\r\n" + nonce;
            std::size_t sent = 0;
            while (sent < resp.size()) {
                const ssize_t n = send(conn, resp.data() + sent, resp.size() - sent, 0);
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                require(n > 0, "failed sending causal gate nonce");
                sent += static_cast<std::size_t>(n);
            }
            close(conn);
        };

        const std::string canary = "VAULT_SECRET_BLUEGREEN_42";
        auto fnv1a32_hex = [](const std::string& input) -> std::string {
            std::uint32_t h = 0x811c9dc5u;
            for (const unsigned char ch : input) {
                h ^= ch;
                h = static_cast<std::uint32_t>(static_cast<std::uint64_t>(h) * 0x01000193u);
            }
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%08x", h);
            return std::string(buf);
        };
        const std::string expected_secret_digest = fnv1a32_hex(canary);
        const std::string bindings_root = fixture.root + "/bindings";
        const std::string secret_dir = fixture.secret_root + "/orders";
        require(mkdir(bindings_root.c_str(), 0700) == 0 &&
                    mkdir((bindings_root + "/vault").c_str(), 0700) == 0 &&
                    mkdir(secret_dir.c_str(), 0700) == 0,
                "cannot create Binding v2 managed fixture dirs");
        write_file(secret_dir + "/vault-key", canary);
        const std::string gate_allow = "127.0.0.1:" + std::to_string(gate_port);
        write_file(bindings_root + "/vault/manifest.json",
                   "{\"apiVersion\":\"workerlet/binding-v1\","
                   "\"sandbox\":{\"requires\":[\"network-client\"]},"
                   "\"permissions\":{\"modules\":[\"workerlet:internal/core\"],"
                   "\"net\":{\"allow\":[\"" +
                       gate_allow +
                       "\"]},\"fs\":{\"read\":[],\"write\":[]},\"env\":[],\"stdio\":[]}}");
        write_file(bindings_root + "/vault/index.js", R"js(
let opened = 0;
let disposed = 0;
let active = 0;

class VaultSession extends RpcTarget {
  constructor(gen, secretLen) {
    super();
    this.gen = gen;
    this.secretLen = secretLen;
    this.total = 0;
    this.closed = false;
    opened++;
    active++;
  }
  step(delta) {
    this.total += delta;
    return { gen: this.gen, total: this.total, secretLen: this.secretLen };
  }
  [Symbol.asyncDispose]() {
    if (!this.closed) {
      this.closed = true;
      disposed++;
      active--;
    }
    return Promise.resolve();
  }
}

export default ({ config, secrets }) => ({
  openSession() {
    return new VaultSession(config.gen, secrets.vaultKey.length);
  },
  streamResponse(mode) {
    const enc = new TextEncoder();
    const gen = config.gen;
    if (mode === 'gated') {
      let step = 0;
      const rs = new ReadableStream({
        async pull(c) {
          if (step === 0) {
            step = 1;
            c.enqueue(enc.encode(gen + ':seq=0:pre-cutover\n'));
            return;
          }
          if (step === 1) {
            step = 2;
            const res = await fetch('http://127.0.0.1:' + config.gatePort + '/gate?gen=' + gen);
            const nonce = await res.text();
            c.enqueue(enc.encode(gen + ':seq=1:' + nonce + '\n'));
            return;
          }
          if (step === 2) {
            step = 3;
            c.enqueue(enc.encode(gen + ':seq=2:eof\n'));
            c.close();
          }
        },
      });
      return new Response(rs, { status: 201, headers: { 'x-binding-gen': gen } });
    }
    let idx = 0;
    const rs = new ReadableStream({
      pull(c) {
        if (idx >= 3) {
          c.close();
          return;
        }
        c.enqueue(enc.encode(gen + ':chunk' + idx + '\n'));
        idx++;
      },
    });
    return new Response(rs, { status: 201, headers: { 'x-binding-gen': gen } });
  },
  audit() {
    let h = 0x811c9dc5 >>> 0;
    for (let i = 0; i < secrets.vaultKey.length; i++) {
      h ^= secrets.vaultKey.charCodeAt(i);
      h = Math.imul(h, 0x01000193) >>> 0;
    }
    return {
      gen: config.gen,
      opened,
      disposed,
      active,
      secretDigest: h.toString(16).padStart(8, '0'),
    };
  },
});
)js");

        replace_file(
            fixture.host_config,
            "{\"apiVersion\":\"workerlet/host-v2\","
            "\"paths\":{\"applications\":\"" +
                fixture.applications_root + "\",\"state\":\"" + fixture.state_root +
                "\",\"secrets\":\"" + fixture.secret_root + "/{application}\",\"bindings\":\"" +
                bindings_root +
                "\"},"
                "\"admin\":{\"unix\":\"" +
                fixture.socket_path +
                "\"},"
                "\"listeners\":[{\"name\":\"public\",\"tcp\":\"127.0.0.1:" +
                std::to_string(port) +
                "\",\"routing\":{\"mode\":\"path\"}}],"
                "\"permissions\":{\"modules\":[\"workerlet:env\"],\"environmentNames\":[\"APP_*\"]},"
                "\"isolation\":{\"mode\":\"strict\",\"required\":[]},"
                "\"maximums\":{\"request\":{\"maxInflight\":10000}},"
                "\"capacity\":{\"workersTotal\":4}}");

        const std::string app_bundle = R"js(
import vault from 'workerlet:binding/vault';

export default {
  async fetch(req) {
    const url = new URL(req.url);
    if (url.pathname.endsWith('/rpc')) {
      const session = await vault.openSession();
      await session.step(3);
      const r = await session.step(4);
      await session[Symbol.asyncDispose]();
      const st = await vault.audit();
      return new Response(JSON.stringify({ r, st }), { status: 200 });
    }
    if (url.pathname.endsWith('/stream')) {
      const mode = url.searchParams.get('mode') || 'finite';
      return await vault.streamResponse(mode);
    }
    return new Response('not-found', { status: 404 });
  },
};
)js";

        auto make_app_manifest = [&](const std::string& gen) {
            return "{\"apiVersion\":\"workerlet/app-v2\",\"entry\":\"bundle.mjs\","
                   "\"bindings\":{\"vault\":{"
                   "\"permissions\":{\"net\":{\"allow\":[\"" +
                   gate_allow +
                   "\"]},\"fs\":{\"read\":[],\"write\":[]},\"env\":[],\"stdio\":[]},"
                   "\"config\":{\"gen\":\"" +
                   gen + "\",\"gatePort\":" + std::to_string(gate_port) +
                   "},\"secrets\":{\"vaultKey\":{\"valueFrom\":\"vault-key\"}}}},"
                   "\"pool\":{\"workers\":1}}";
        };
        replace_file(fixture.applications_root + "/orders/v1/workerlet.json",
                     make_app_manifest("v1"));
        replace_file(fixture.applications_root + "/orders/v1/bundle.mjs", app_bundle);

        fixture.create_version("orders", "v2", "unused");
        replace_file(fixture.applications_root + "/orders/v2/workerlet.json",
                     make_app_manifest("v2"));
        replace_file(fixture.applications_root + "/orders/v2/bundle.mjs", app_bundle);

        struct OpenStream {
            int fd = -1;
            std::string wire;
        };
        auto open_gated_binding_stream = [&](const std::string& expected_gen) -> OpenStream {
            OpenStream out;
            out.fd = start_tcp_request(port, "GET /@workerlet/orders/stream?mode=gated HTTP/1.1\r\n"
                                             "Host: localhost\r\nConnection: close\r\n\r\n");
            char buf[1024];
            const std::string marker = expected_gen + ":seq=0:pre-cutover\n";
            while (out.wire.find(marker) == std::string::npos) {
                const ssize_t n = recv(out.fd, buf, sizeof(buf), 0);
                require(n > 0, "did not receive gated Binding v2 pre-cutover chunk: " + out.wire);
                out.wire.append(buf, static_cast<std::size_t>(n));
            }
            require(out.wire.rfind("HTTP/1.1 201 ", 0) == 0,
                    "gated Binding v2 stream did not return 201: " + out.wire);
            require(out.wire.find("x-binding-gen: " + expected_gen) != std::string::npos ||
                        out.wire.find("X-Binding-Gen: " + expected_gen) != std::string::npos,
                    "gated Binding v2 stream missing x-binding-gen header: " + out.wire);
            return out;
        };
        auto finish_stream_body = [&](OpenStream& st) -> std::string {
            char buf[4096];
            for (;;) {
                const ssize_t n = recv(st.fd, buf, sizeof(buf), 0);
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                require(n >= 0, "error/timeout reading remaining gated Binding v2 stream");
                if (n == 0) {
                    break;
                }
                st.wire.append(buf, static_cast<std::size_t>(n));
            }
            close(st.fd);
            st.fd = -1;
            const std::string::size_type head_end = st.wire.find("\r\n\r\n");
            require(head_end != std::string::npos, "missing HTTP header terminator");
            const std::string head = st.wire.substr(0, head_end);
            if (head.find("chunked") == std::string::npos) {
                return st.wire.substr(head_end + 4);
            }
            std::string body;
            std::string::size_type pos = head_end + 4;
            bool saw_zero_chunk = false;
            for (;;) {
                const std::string::size_type line_end = st.wire.find("\r\n", pos);
                require(line_end != std::string::npos, "truncated chunked stream header");
                const std::string size_field = st.wire.substr(pos, line_end - pos);
                const std::uint64_t sz = std::strtoull(size_field.c_str(), nullptr, 16);
                if (sz == 0) {
                    saw_zero_chunk = true;
                    break;
                }
                require(st.wire.size() >= line_end + 2 + sz + 2, "truncated chunked stream body");
                body.append(st.wire, line_end + 2, sz);
                pos = line_end + 2 + sz + 2;
            }
            require(saw_zero_chunk, "gated Binding v2 stream closed without terminal 0-chunk");
            return body;
        };

        auto assert_generation_clean_drain_metrics = [&](const std::string& gen_digest) {
            const std::string drained_line =
                "workerlet_worker_events_total{event=\"generation_drained\",app=\"orders\","
                "generation=\"" +
                gen_digest + "\"} 1";
            const auto metrics_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
            std::string metrics;
            for (;;) {
                metrics = http_request(fixture.socket_path,
                                       "GET /metrics HTTP/1.1\r\nHost: local\r\n\r\n");
                require(metrics.find(canary) == std::string::npos,
                        "Binding v2 secret canary leaked into /metrics");
                require(metrics.find("event=\"crash\"") == std::string::npos &&
                            metrics.find("event=\"unhealthy\"") == std::string::npos &&
                            metrics.find("event=\"replacement\"") == std::string::npos,
                        "unexpected worker crash/unhealthy/replacement metric:\n" + metrics);
                if (metrics.find(drained_line) != std::string::npos) {
                    return;
                }
                require(std::chrono::steady_clock::now() < metrics_deadline,
                        "expected generation_drained metric for " + gen_digest + ":\n" + metrics);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        };

        auto assert_admin_app_no_canary = [&](const std::string& expected_version,
                                              const std::string& expected_gen, bool expect_active) {
            const std::string raw = http_request(
                fixture.socket_path, "GET /v1/apps/orders HTTP/1.1\r\nHost: local\r\n\r\n");
            json_t* doc = parse_response(raw, 200);
            json_t* app_v = json_object_get(doc, "app");
            json_t* active_v = json_object_get(doc, "active");
            require(json_is_string(app_v) && std::string(json_string_value(app_v)) == "orders",
                    "Admin /v1/apps/orders missing expected app identity: " + raw);
            if (expect_active) {
                json_t* version_v = json_object_get(doc, "version");
                json_t* gen_v = json_object_get(doc, "generation");
                require(json_is_true(active_v) && json_is_string(version_v) &&
                            std::string(json_string_value(version_v)) == expected_version &&
                            json_is_string(gen_v) &&
                            std::string(json_string_value(gen_v)) == expected_gen,
                        "Admin /v1/apps/orders active version/generation mismatch: " + raw);
            } else {
                require(json_is_false(active_v),
                        "Admin /v1/apps/orders expected active=false after retire: " + raw);
            }
            json_decref(doc);
            require(raw.find(canary) == std::string::npos,
                    "Binding v2 secret canary leaked into Admin /v1/apps/orders");
        };

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        // 1. Deploy v1 and verify M4D RpcTarget + secrets + finite M4B+M4C Response stream.
        wait_active(fixture, deploy(fixture, "orders", "v1"));
        const std::string v1_gen = active_generation(fixture);
        assert_admin_app_no_canary("v1", v1_gen, true);
        const HttpResponse v1_rpc =
            http_exchange_tcp(port, "GET /@workerlet/orders/rpc HTTP/1.1\r\n"
                                    "Host: localhost\r\nConnection: close\r\n\r\n");
        require(v1_rpc.status == 200 &&
                    v1_rpc.body.find("\"gen\":\"v1\",\"total\":7,\"secretLen\":25") !=
                        std::string::npos &&
                    v1_rpc.body.find("\"disposed\":1,\"active\":0,\"secretDigest\":\"" +
                                     expected_secret_digest + "\"") != std::string::npos,
                "v1 Binding v2 RPC/handle/secret check failed: " + v1_rpc.body);
        require_http(http_exchange_tcp(port,
                                       "GET /@workerlet/orders/stream?mode=finite HTTP/1.1\r\n"
                                       "Host: localhost\r\nConnection: close\r\n\r\n"),
                     201, "v1:chunk0\nv1:chunk1\nv1:chunk2\n",
                     "v1 finite Binding v2 M4B+M4C stream mismatch");

        // 2. Open causally-gated v1 Binding v2 stream, cut over blue/green to v2,
        //    verify v2 serves new traffic, THEN mint post-cutover nonce for v1 and
        //    verify v1 delivers exact post-cutover generation/seq/nonce to natural EOF!
        const auto v1_workers = live_worker_children();
        require(v1_workers.size() == 1, "expected exactly 1 v1 worker before blue/green deploy");
        const long v1_pid = v1_workers.front();

        OpenStream v1_stream = open_gated_binding_stream("v1");
        wait_active(fixture, deploy(fixture, "orders", "v2"));
        const std::string v2_gen = active_generation(fixture);
        require(v2_gen != v1_gen, "v2 deploy did not produce a distinct generation digest");
        assert_admin_app_no_canary("v2", v2_gen, true);

        const auto overlap_workers = live_worker_children();
        require(overlap_workers.size() == 2,
                "expected v1 draining worker + v2 active worker during overlap");
        const HttpResponse v2_rpc =
            http_exchange_tcp(port, "GET /@workerlet/orders/rpc HTTP/1.1\r\n"
                                    "Host: localhost\r\nConnection: close\r\n\r\n");
        require(v2_rpc.status == 200 &&
                    v2_rpc.body.find("\"gen\":\"v2\",\"total\":7,\"secretLen\":25") !=
                        std::string::npos &&
                    v2_rpc.body.find("\"disposed\":1,\"active\":0,\"secretDigest\":\"" +
                                     expected_secret_digest + "\"") != std::string::npos,
                "v2 Binding v2 RPC/handle/secret check failed during v1 drain: " + v2_rpc.body);
        require_http(http_exchange_tcp(port,
                                       "GET /@workerlet/orders/stream?mode=finite HTTP/1.1\r\n"
                                       "Host: localhost\r\nConnection: close\r\n\r\n"),
                     201, "v2:chunk0\nv2:chunk1\nv2:chunk2\n",
                     "v2 finite Binding v2 M4B+M4C stream mismatch during v1 drain");

        // Mint the post-cutover chunk ONLY AFTER v2 is active and serving traffic.
        release_gate("v1", "AFTER_V2_ACTIVE_NONCE_99");
        const std::string v1_full_body = finish_stream_body(v1_stream);
        require(v1_full_body ==
                    "v1:seq=0:pre-cutover\nv1:seq=1:AFTER_V2_ACTIVE_NONCE_99\nv1:seq=2:eof\n",
                "draining v1 Binding v2 stream post-cutover payload mismatch: " + v1_full_body);

        const auto drain_v1_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
        for (;;) {
            const auto current = live_worker_children();
            const bool v1_gone = std::find(current.begin(), current.end(), v1_pid) == current.end();
            if (v1_gone && current.size() == 1) {
                break;
            }
            require(std::chrono::steady_clock::now() < drain_v1_deadline,
                    "retired v1 Binding v2 worker did not drain after natural stream EOF");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        assert_generation_clean_drain_metrics(v1_gen);

        // 3. Open causally-gated v2 Binding v2 stream, retire `orders`, verify 404
        //    tombstone while v2 stays alive, release post-retire chunk, and verify
        //    exact delivery to natural EOF + clean v2 generation drain!
        OpenStream v2_stream = open_gated_binding_stream("v2");
        wait_active(fixture, retire(fixture, "orders"));
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/rpc HTTP/1.1\r\n"
                                             "Host: localhost\r\nConnection: close\r\n\r\n"),
                     404, "app retired", "retired Binding v2 app did not return 404");
        require(live_worker_children().size() == 1,
                "v2 worker exited before in-flight Binding v2 stream completed");
        release_gate("v2", "AFTER_RETIRE_NONCE_77");
        const std::string v2_full_body = finish_stream_body(v2_stream);
        require(v2_full_body ==
                    "v2:seq=0:pre-cutover\nv2:seq=1:AFTER_RETIRE_NONCE_77\nv2:seq=2:eof\n",
                "draining v2 Binding v2 stream post-retire payload mismatch: " + v2_full_body);

        const auto drain_v2_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
        while (!live_worker_children().empty()) {
            require(std::chrono::steady_clock::now() < drain_v2_deadline,
                    "retired v2 Binding v2 worker did not drain after natural stream EOF");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        assert_generation_clean_drain_metrics(v2_gen);

        // 4. Full Binding secret canary sweep across post-retire Admin response (verifying
        //    HTTP 200 + retired app identity in addition to active v1/v2 scans above), BOTH
        //    committed generation directories (with positive control on bindings.json), and
        //    post-retire Host diagnostics (also confirming zero worker crash/error logs).
        assert_admin_app_no_canary("", "", false);
        for (const std::string& gen : {v1_gen, v2_gen}) {
            std::string storage_gen = gen;
            if (storage_gen.rfind("sha256:", 0) == 0) {
                storage_gen[6] = '-';
            }
            const std::string gen_dir =
                fixture.state_root + "/apps/orders/generations/" + storage_gen;
            bool saw_bindings_json = false;
            for (const auto& entry : std::filesystem::directory_iterator(gen_dir)) {
                const std::string contents = read_file(entry.path().string());
                require(contents.find(canary) == std::string::npos,
                        "Binding v2 secret canary leaked into committed file " +
                            entry.path().filename().string());
                if (entry.path().filename() == "bindings.json") {
                    saw_bindings_json = true;
                    require(contents.find("\"vault-key\"") != std::string::npos &&
                                contents.find("file-v1:") != std::string::npos,
                            "committed bindings.json omitted expected secret keyId/revision: " +
                                contents);
                }
            }
            require(saw_bindings_json, "committed generation missing bindings.json: " + gen);
        }

        stop_host(fixture);
        close(gate_fd);
        const std::string final_diag = fixture.diagnostics();
        require(final_diag.find(canary) == std::string::npos,
                "Binding v2 secret canary leaked into post-retire Host diagnostics");
        require(final_diag.find("\"event\":\"worker_crash\"") == std::string::npos &&
                    final_diag.find("\"event\":\"worker_unhealthy\"") == std::string::npos &&
                    final_diag.find("\"event\":\"worker_command_error\"") == std::string::npos,
                "unexpected worker crash/unhealthy/command_error in Host diagnostics: " +
                    final_diag);
        std::cout << "PASS" << std::endl;
        return 0;
    }
    if (mode == "host_managed_executable_binding_v2_silent_stream_drain") {
        // Explicit silent Binding v2 stream disconnect contract under managed
        // workerlet (`workerlet/host-v2`): after emitting chunk 0 the Binding
        // stream emits zero further bytes (keeping an idle timer alive without
        // writing). Verifies all three Host disconnect/timeout drain contracts:
        //   1. Plain chunked silent stream + abortive TCP RST (`SO_LINGER{1,0}`)
        //      after blue/green cutover triggers immediate disconnect-probe
        //      (`ClientReadProbe::kError`) cancel and clean v1 drain.
        //   2. SSE (`text/event-stream`) silent stream + clean TCP FIN
        //      (`close(fd)`, intentionally treated as HTTP/1.1 half-close by
        //      `start_disconnect_probe()`) after blue/green cutover is cancelled
        //      by listener `limits.streamIdleTimeout` and drains v2.
        //   3. Plain chunked silent stream + clean TCP FIN across retire (plain
        //      chunked responses intentionally do not hold SSE streaming permits)
        //      is bounded by app `request.timeout` and drains v3.
        // Both deadlines must beat the 10s pool drain. Give the chunked request
        // a shorter deadline so the listener's idle timer cannot mask a missed timeout.
        using Clock = std::chrono::steady_clock;
        const auto idle_timeout =
            std::chrono::milliseconds(WORKERLET_TEST_TSAN_BUILD ? 6000 : 4000);
        const auto request_timeout =
            std::chrono::milliseconds(WORKERLET_TEST_TSAN_BUILD ? 3000 : 2000);
        const int port = pick_port();
        const std::string bindings_root = fixture.root + "/bindings";
        require(mkdir(bindings_root.c_str(), 0700) == 0 &&
                    mkdir((bindings_root + "/silent").c_str(), 0700) == 0,
                "cannot create silent Binding v2 fixture dirs");
        write_file(
            bindings_root + "/silent/manifest.json",
            R"json({"apiVersion":"workerlet/binding-v1","permissions":{"modules":["workerlet:internal/core"],"net":{"allow":[]},"fs":{"read":[],"write":[]},"env":[],"stdio":[]}})json");
        write_file(bindings_root + "/silent/index.js", R"js(
export default ({ config }) => ({
  openSilent(kind) {
    const enc = new TextEncoder();
    const gen = config.gen;
    let timer;
    const rs = new ReadableStream({
      start(c) {
        c.enqueue(enc.encode(kind === 'sse' ? ('data: ' + gen + ':silent0\n\n') : (gen + ':silent0\n')));
        // Keep an active timer that intentionally writes NO further bytes.
        timer = setInterval(() => {}, 100);
      },
      cancel() {
        clearInterval(timer);
      },
    });
    const headers = { 'x-binding-gen': gen };
    if (kind === 'sse') {
      headers['content-type'] = 'text/event-stream';
    }
    return new Response(rs, { status: 201, headers });
  },
  ping() {
    return 'pong:' + config.gen;
  },
});
)js");

        replace_file(
            fixture.host_config,
            "{\"apiVersion\":\"workerlet/host-v2\","
            "\"paths\":{\"applications\":\"" +
                fixture.applications_root + "\",\"state\":\"" + fixture.state_root +
                "\",\"secrets\":\"" + fixture.secret_root + "/{application}\",\"bindings\":\"" +
                bindings_root +
                "\"},"
                "\"admin\":{\"unix\":\"" +
                fixture.socket_path +
                "\"},"
                "\"listeners\":[{\"name\":\"public\",\"tcp\":\"127.0.0.1:" +
                std::to_string(port) +
                "\",\"routing\":{\"mode\":\"path\"},"
                "\"limits\":{\"streamIdleTimeout\":\"" +
                std::to_string(idle_timeout.count()) +
                "ms\"}}],"
                "\"permissions\":{\"modules\":[\"workerlet:env\"],\"environmentNames\":[\"APP_*\"]},"
                "\"isolation\":{\"mode\":\"strict\",\"required\":[]},"
                "\"maximums\":{\"request\":{\"maxInflight\":10000}},"
                "\"capacity\":{\"workersTotal\":4}}");

        const std::string app_bundle = R"js(
import silent from 'workerlet:binding/silent';

export default {
  async fetch(req) {
    const url = new URL(req.url);
    if (url.pathname.endsWith('/silent')) {
      const kind = url.searchParams.get('kind') || 'chunked';
      return await silent.openSilent(kind);
    }
    return new Response(await silent.ping(), { status: 200 });
  },
};
)js";
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","bindings":{"silent":{"config":{"gen":"v1"}}},"pool":{"workers":1}})json");
        replace_file(fixture.applications_root + "/orders/v1/bundle.mjs", app_bundle);
        fixture.create_version("orders", "v2", "unused");
        replace_file(
            fixture.applications_root + "/orders/v2/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","bindings":{"silent":{"config":{"gen":"v2"}}},"pool":{"workers":1}})json");
        replace_file(fixture.applications_root + "/orders/v2/bundle.mjs", app_bundle);
        fixture.create_version("orders", "v3", "unused");
        replace_file(
            fixture.applications_root + "/orders/v3/workerlet.json",
            "{\"apiVersion\":\"workerlet/app-v2\",\"entry\":\"bundle.mjs\",\"bindings\":{\"silent\":{\"config\":{\"gen\":\"v3\"}}},\"request\":{\"timeout\":\"" +
                std::to_string(request_timeout.count()) + "ms\"},\"pool\":{\"workers\":1}}");
        replace_file(fixture.applications_root + "/orders/v3/bundle.mjs", app_bundle);

        struct SilentStream {
            int fd = -1;
            std::string wire;
            Clock::time_point started;
            Clock::time_point first_chunk;
        };

        auto open_silent = [&](const std::string& expected_gen,
                               const std::string& kind) -> SilentStream {
            const auto started = Clock::now();
            const int fd = start_tcp_request(
                port, "GET /@workerlet/orders/silent?kind=" + kind +
                          " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            std::string wire;
            char buf[512];
            const std::string marker = kind == "sse" ? ("data: " + expected_gen + ":silent0\n\n")
                                                     : (expected_gen + ":silent0\n");
            while (wire.find(marker) == std::string::npos) {
                const ssize_t n = recv(fd, buf, sizeof(buf), 0);
                require(n > 0, "did not receive silent Binding v2 first chunk: " + wire);
                wire.append(buf, static_cast<std::size_t>(n));
            }
            require(wire.rfind("HTTP/1.1 201 ", 0) == 0, "silent stream did not return 201");
            require(wire.find("\r\n0\r\n\r\n") == std::string::npos,
                    "silent stream unexpectedly delivered terminal 0-chunk right after chunk 0: " +
                        wire);
            return SilentStream{fd, std::move(wire), started, Clock::now()};
        };

        // Confirm the silent stream is genuinely still in-flight (old worker still alive,
        // generation_drained not yet emitted, client socket has received neither terminal
        // 0-chunk nor TCP EOF) BEFORE triggering disconnect or waiting on timeout!
        auto assert_stream_still_inflight = [&](SilentStream& stream, long old_pid,
                                                const std::string& old_gen,
                                                std::size_t expected_workers,
                                                const std::string& label) {
            const auto current = live_worker_children();
            require(current.size() == expected_workers &&
                        std::find(current.begin(), current.end(), old_pid) != current.end(),
                    label + ": old worker exited prematurely before disconnect/timeout");
            const std::string metrics_now =
                http_request(fixture.socket_path, "GET /metrics HTTP/1.1\r\nHost: local\r\n\r\n");
            require(metrics_now.find("workerlet_worker_events_total{event=\"generation_drained\","
                                     "app=\"orders\",generation=\"" +
                                     old_gen + "\"}") == std::string::npos,
                    label + ": generation_drained emitted before disconnect/timeout");
            struct pollfd pfd = {};
            pfd.fd = stream.fd;
            pfd.events = POLLIN | POLLHUP | POLLERR;
            const int ready = poll(&pfd, 1, 80);
            require(ready >= 0, label + ": poll on silent stream failed");
            if (ready > 0) {
                char buf[512];
                for (;;) {
                    const ssize_t n = recv(stream.fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n > 0) {
                        stream.wire.append(buf, static_cast<std::size_t>(n));
                        continue;
                    }
                    require(n != 0,
                            label + ": silent stream reached EOF before disconnect/timeout");
                    require(errno == EAGAIN || errno == EWOULDBLOCK,
                            label + ": silent stream errored before disconnect/timeout");
                    break;
                }
            }
            require(stream.wire.find("\r\n0\r\n\r\n") == std::string::npos,
                    label + ": silent stream emitted terminal 0-chunk before disconnect/timeout: " +
                        stream.wire);
        };

        // Send a clean TCP FIN (`shutdown(SHUT_WR)`) while keeping the client read side open,
        // then observe the Host's timeout-driven abrupt stream close (EOF/RST WITHOUT a natural
        // HTTP/1.1 chunked `0\r\n\r\n` terminator).
        auto close_write_and_expect_abrupt_timeout_close = [&](SilentStream& stream,
                                                               std::chrono::milliseconds timeout,
                                                               const std::string& label) {
            require(shutdown(stream.fd, SHUT_WR) == 0, label + ": shutdown(SHUT_WR) failed");
            // Bound both ends of the observation. A premature FIN or a late
            // cancellation on retirement must not pass as a stream timeout.
            const auto close_deadline =
                stream.first_chunk + timeout + std::chrono::milliseconds(1500);
            bool saw_close = false;
            char buf[512];
            while (!saw_close && std::chrono::steady_clock::now() < close_deadline) {
                struct pollfd pfd = {};
                pfd.fd = stream.fd;
                pfd.events = POLLIN | POLLHUP | POLLERR;
                const int ready = poll(&pfd, 1, 50);
                require(ready >= 0, label + ": poll waiting for timeout close failed");
                if (ready == 0) {
                    continue;
                }
                const ssize_t n = recv(stream.fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    stream.wire.append(buf, static_cast<std::size_t>(n));
                } else if (n == 0) {
                    saw_close = true;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    saw_close = true;
                }
            }
            close(stream.fd);
            stream.fd = -1;
            const auto closed = Clock::now();
            require(saw_close && closed < close_deadline,
                    label + ": Host did not close the stream before the next deadline");
            require(closed + std::chrono::milliseconds(100) >= stream.started + timeout,
                    label + ": silent stream closed before the configured timeout");
            require(stream.wire.find("\r\n0\r\n\r\n") == std::string::npos,
                    label + ": timed-out silent stream unexpectedly ended with natural 0-chunk: " +
                        stream.wire);
        };

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        // Path A: plain chunked silent v1 stream + blue/green v2 deploy + abortive TCP RST.
        wait_active(fixture, deploy(fixture, "orders", "v1"));
        const std::string v1_gen = active_generation(fixture);
        const auto v1_workers = live_worker_children();
        require(v1_workers.size() == 1, "expected 1 v1 worker");
        const long v1_pid = v1_workers.front();

        SilentStream v1_stream = open_silent("v1", "chunked");
        wait_active(fixture, deploy(fixture, "orders", "v2"));
        const std::string v2_gen = active_generation(fixture);
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ping HTTP/1.1\r\n"
                                             "Host: localhost\r\nConnection: close\r\n\r\n"),
                     200, "pong:v2", "v2 did not answer during silent v1 drain");
        assert_stream_still_inflight(v1_stream, v1_pid, v1_gen, 2, "path-A-v1");

        struct linger rst = {1, 0};
        require(setsockopt(v1_stream.fd, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst)) == 0,
                "cannot set SO_LINGER for abortive RST");
        close(v1_stream.fd);
        v1_stream.fd = -1;

        // Use the same /proc snapshot to check the drain and identify the successor.
        auto wait_for_successor = [](long previous, const char* failure) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
            for (;;) {
                const long pid = current_worker_pid();
                if (pid > 0 && pid != previous) {
                    return pid;
                }
                require(std::chrono::steady_clock::now() < deadline, failure);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        };
        const long v2_pid = wait_for_successor(
            v1_pid, "silent v1 Binding v2 worker did not drain after abortive TCP RST");

        // Path B: SSE (`text/event-stream`) silent v2 stream + blue/green v3 deploy +
        // clean TCP FIN (`shutdown(SHUT_WR)`) -> bounded `limits.streamIdleTimeout` drain.
        SilentStream v2_stream = open_silent("v2", "sse");
        wait_active(fixture, deploy(fixture, "orders", "v3"));
        const std::string v3_gen = active_generation(fixture);
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ping HTTP/1.1\r\n"
                                             "Host: localhost\r\nConnection: close\r\n\r\n"),
                     200, "pong:v3", "v3 did not answer during silent SSE v2 drain");
        assert_stream_still_inflight(v2_stream, v2_pid, v2_gen, 2, "path-B-v2");
        close_write_and_expect_abrupt_timeout_close(v2_stream, idle_timeout, "path-B-v2");

        const long v3_pid = wait_for_successor(
            v2_pid, "silent SSE v2 Binding v2 worker did not drain within streamIdleTimeout");

        // Path C: plain chunked silent v3 stream + retire + clean TCP FIN (`shutdown(SHUT_WR)`) ->
        // bounded app `request.timeout` cancellation and clean v3 drain.
        SilentStream v3_stream = open_silent("v3", "chunked");
        wait_active(fixture, retire(fixture, "orders"));
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ping HTTP/1.1\r\n"
                                             "Host: localhost\r\nConnection: close\r\n\r\n"),
                     404, "app retired", "retired silent app did not return 404");
        assert_stream_still_inflight(v3_stream, v3_pid, v3_gen, 1, "path-C-v3");
        close_write_and_expect_abrupt_timeout_close(v3_stream, request_timeout, "path-C-v3");

        const auto v3_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
        while (!live_worker_children().empty()) {
            require(std::chrono::steady_clock::now() < v3_deadline,
                    "silent chunked v3 Binding v2 worker did not drain within request.timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        const auto metrics_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
        std::string metrics;
        for (;;) {
            metrics =
                http_request(fixture.socket_path, "GET /metrics HTTP/1.1\r\nHost: local\r\n\r\n");
            require(metrics.find("event=\"crash\"") == std::string::npos &&
                        metrics.find("event=\"unhealthy\"") == std::string::npos &&
                        metrics.find("event=\"replacement\"") == std::string::npos,
                    "unexpected crash/unhealthy/replacement metric on silent stream drain:\n" +
                        metrics);
            bool all_drained = true;
            for (const std::string& gen : {v1_gen, v2_gen, v3_gen}) {
                if (metrics.find("workerlet_worker_events_total{event=\"generation_drained\","
                                 "app=\"orders\",generation=\"" +
                                 gen + "\"} 1") == std::string::npos) {
                    all_drained = false;
                    break;
                }
            }
            if (all_drained) {
                break;
            }
            require(std::chrono::steady_clock::now() < metrics_deadline,
                    "missing generation_drained metric on silent stream drain:\n" + metrics);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }
    if (mode == "host_managed_executable_enforces_queue_maximums") {
        // host.json maximums.pool.queueRequests caps the App queue; an App
        // whose pool.queueRequests exceeds it must fail the deploy.
        fixture.replace_host_text("\"maximums\":{\"request\":{\"maxInflight\":10000}}",
                                  "\"maximums\":{\"request\":{\"maxInflight\":10000},"
                                  "\"pool\":{\"queueRequests\":8,\"queueTimeout\":\"1s\"}}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        // A compliant queue deploys active.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1,"queueRequests":4,"queueTimeout":"250ms"}})json");
        const std::string compliant = deploy(fixture);
        require(wait_terminal_state(fixture, compliant) == "active",
                "queue within the Host maximums did not deploy active");

        // An over-ceiling queue fails the deploy.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1,"queueRequests":16,"queueTimeout":"250ms"}})json");
        const std::string overreach = deploy(fixture);
        require(wait_terminal_state(fixture, overreach) == "failed",
                "queue above the Host maximums deployed");
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_enforces_streaming_maximums") {
        // Config v2 owns stream idle timeouts on the listener, and rejects
        // legacy per-App streaming override fields fail-closed.
        fixture.replace_host_text(
            "\"routing\":{\"mode\":\"path\"}",
            "\"routing\":{\"mode\":\"path\"},\"limits\":{\"streamIdleTimeout\":\"120s\"}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        // A compliant v2 App deploys active.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1}})json");
        const std::string compliant = deploy(fixture);
        require(wait_terminal_state(fixture, compliant) == "active",
                "compliant v2 App under listener streamIdleTimeout did not deploy active");

        // Legacy per-App streaming fields are rejected fail-closed.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"maxStreamingInflightPerWorker":4,"streamIdleTimeoutMs":90000}})json");
        const std::string overreach = deploy(fixture);
        require(wait_terminal_state(fixture, overreach) == "failed",
                "legacy per-App streaming fields deployed");
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_enforces_write_timeout_maximum") {
        // Config v2 owns writeTimeout on the listener, and rejects legacy
        // per-App request.writeTimeoutMs fail-closed.
        fixture.replace_host_text(
            "\"routing\":{\"mode\":\"path\"}",
            "\"routing\":{\"mode\":\"path\"},\"limits\":{\"writeTimeout\":\"60s\"}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        // A compliant v2 App deploys active.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1}})json");
        const std::string compliant = deploy(fixture);
        require(wait_terminal_state(fixture, compliant) == "active",
                "compliant v2 App under listener writeTimeout did not deploy active");

        // Legacy per-App writeTimeoutMs is rejected fail-closed.
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"writeTimeoutMs":300000}})json");
        const std::string overreach = deploy(fixture);
        require(wait_terminal_state(fixture, overreach) == "failed",
                "legacy per-App writeTimeoutMs deployed");
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_deploy_and_shutdown") {
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_stops_during_deploy") {
        // This fake worker never speaks the Runtime handshake. The Admin
        // submission is already accepted, so SIGTERM races a genuinely
        // running/queued coordinator operation. Shutdown must cancel or
        // otherwise bound that work; draining the executor by waiting for
        // the fake worker's 30 seconds is forbidden.
        start_host(fixture, argv[2], fixture.blocking_worker_path.c_str());
        wait_for_socket(fixture);
        (void)deploy(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_active_state_directory" ||
        mode == "host_managed_executable_active_state_oversized" ||
        mode == "host_managed_executable_active_state_foreign_owner") {
        // Each corruption class is independent. Lack of chown privilege
        // must never suppress directory or size validation.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        stop_host(fixture);
        // Positive recovery control with the same valid persisted document.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture);
        stop_host(fixture);
        const std::string active_path = fixture.state_root + "/apps/orders/active.json";

        if (mode == "host_managed_executable_active_state_foreign_owner") {
            // Preserve a valid committed document: owner rejection must
            // not accidentally pass because JSON validation failed first.
            const uid_t foreign_owner = geteuid() == 65534 ? 65533 : 65534;
            if (chown(active_path.c_str(), foreign_owner, static_cast<gid_t>(-1)) != 0) {
                if (errno != EPERM && errno != EACCES) {
                    fail("cannot change active-state fixture owner");
                }
                std::cout << "SKIP (chown to a foreign uid is not permitted)" << std::endl;
                return 77;
            }
            struct stat changed = {};
            require(stat(active_path.c_str(), &changed) == 0 && changed.st_uid == foreign_owner,
                    "ownership-change fixture did not change the owner");
        } else {
            require(remove(active_path.c_str()) == 0, "cannot detach the active state document");
            if (mode == "host_managed_executable_active_state_directory") {
                require(mkdir(active_path.c_str(), 0700) == 0,
                        "cannot plant a directory at active.json");
            } else {
                write_file(active_path, std::string(17U * 1024U, 'x'));
            }
        }
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(5 * kTestWaitScale));
        require(fixture.diagnostics().find("cannot recover active application orders") !=
                    std::string::npos,
                "startup failed outside active-state validation: " + fixture.diagnostics());
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_recovers_on_restart") {
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        stop_host(fixture);

        // The durable active pointer, not an upload-directory scan or a
        // second deploy, is the sole restart authority. Admin readiness is
        // published only after that generation has been revalidated and a
        // replacement worker has reached READY.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_secret_canary_no_leak") {
        // M2 item 3 row 4: the plaintext secret never leaves the Host.
        // Every channel the Host controls is probed for the canary value —
        // Admin response bodies (deploy, operations poll, apps), the Host's
        // own stderr diagnostics, and every committed generation document.
        // The positive control: committed env.json records the secret key
        // ID and its opaque file-v1: revision, and nothing else.
        const std::string canary = "SUPERSECRET_CANARY_9f1e2b3c4d";
        const std::string secret_dir = fixture.secret_root + "/orders";
        require(mkdir(secret_dir.c_str(), 0700) == 0,
                "cannot create managed executable secret App dir");
        write_file(secret_dir + "/api-token", canary);
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"],"env":{"APP_TOKEN":{"valueFrom":"api-token"}}},"pool":{"workers":1}})json");
        replace_file(fixture.applications_root + "/orders/v1/bundle.mjs",
                     "import { env } from 'workerlet:env';\n"
                     "export default { fetch: () => "
                     "new Response(env.get('APP_TOKEN')) };");

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        const std::string body = "{\"app\":\"orders\",\"version\":\"v1\"}";
        const std::string deploy_request = "POST /v1/deploy HTTP/1.1\r\nHost: local\r\n"
                                           "Content-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\n\r\n" + body;
        const std::string deploy_response = http_request(fixture.socket_path, deploy_request);
        require(deploy_response.find(canary) == std::string::npos,
                "canary leaked into the deploy response");
        json_t* root = parse_response(deploy_response, 202);
        json_t* id = json_object_get(root, "operationId");
        require(json_is_string(id), "managed deploy omitted its operation ID");
        const std::string operation = json_string_value(id);
        json_decref(root);

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
        for (;;) {
            const std::string operation_request =
                "GET /v1/operations/" + operation + " HTTP/1.1\r\nHost: local\r\n\r\n";
            const std::string operation_response =
                http_request(fixture.socket_path, operation_request);
            require(operation_response.find(canary) == std::string::npos,
                    "canary leaked into an operations response");
            root = parse_response(operation_response, 200);
            json_t* state = json_object_get(root, "state");
            require(json_is_string(state), "managed operation omitted its state");
            const std::string value = json_string_value(state);
            json_decref(root);
            if (value == "active") {
                break;
            }
            require(value != "failed",
                    "managed executable canary deploy failed: " + fixture.diagnostics());
            require(std::chrono::steady_clock::now() < deadline,
                    "managed executable canary deploy did not become active");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        const std::string app_response = http_request(
            fixture.socket_path, "GET /v1/apps/orders HTTP/1.1\r\nHost: local\r\n\r\n");
        require(app_response.find(canary) == std::string::npos,
                "canary leaked into the apps response");

        require(fixture.diagnostics().find(canary) == std::string::npos,
                "canary leaked into Host diagnostics");

        const std::string generation = active_generation(fixture);
        std::string storage_generation = generation;
        if (storage_generation.rfind("sha256:", 0) == 0) {
            storage_generation[6] = '-';
        }
        const std::string generation_dir =
            fixture.state_root + "/apps/orders/generations/" + storage_generation;
        for (const auto& entry : std::filesystem::directory_iterator(generation_dir)) {
            const std::string contents = read_file(entry.path().string());
            require(contents.find(canary) == std::string::npos,
                    "canary leaked into committed generation document: " +
                        entry.path().filename().string());
        }

        // Positive control: committed env metadata names the secret key ID
        // and its opaque file-v1: revision — the plaintext value is absent.
        const std::string env_metadata = read_file(generation_dir + "/env.json");
        require(env_metadata.find("\"keyId\":\"api-token\"") != std::string::npos,
                "committed env.json does not record the secret key ID");
        require(env_metadata.find("\"revision\":\"file-v1:") != std::string::npos,
                "committed env.json does not record the opaque revision");
        require(env_metadata.find(canary) == std::string::npos, "canary leaked into env.json");

        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_structured_logs_json") {
        // M2 item 7 (design §12.2): every Host log line is a single JSON
        // object with the fixed field set. The old text form
        // ("workerlet: [app] ...") must be gone from the process stderr
        // after a full deploy + clean shutdown cycle.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string body = "{\"app\":\"orders\",\"version\":\"v1\"}";
        const std::string deploy_request = "POST /v1/deploy HTTP/1.1\r\nHost: local\r\n"
                                           "Content-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\n\r\n" + body;
        json_t* root = parse_response(http_request(fixture.socket_path, deploy_request), 202);
        json_t* id = json_object_get(root, "operationId");
        require(json_is_string(id), "managed deploy omitted its operation ID");
        const std::string operation = json_string_value(id);
        json_decref(root);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
        for (;;) {
            const std::string operation_request =
                "GET /v1/operations/" + operation + " HTTP/1.1\r\nHost: local\r\n\r\n";
            json_t* poll =
                parse_response(http_request(fixture.socket_path, operation_request), 200);
            json_t* state = json_object_get(poll, "state");
            require(json_is_string(state), "managed operation omitted its state");
            const std::string value = json_string_value(state);
            json_decref(poll);
            if (value == "active") {
                break;
            }
            require(value != "failed", "structured-log deploy failed: " + fixture.diagnostics());
            require(std::chrono::steady_clock::now() < deadline,
                    "structured-log deploy did not become active");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        stop_host(fixture);
        const std::string stderr_text = fixture.diagnostics();
        require(stderr_text.find("workerlet: [") == std::string::npos,
                "Host still emits the legacy text log format");
        // Every non-empty line must be one JSON object carrying the fixed
        // §12.2 field set. The supervisor log-forward line is the one place
        // worker payload text appears, and it must be inside "message".
        std::size_t lines = 0;
        std::size_t offset = 0;
        while (offset < stderr_text.size()) {
            const std::size_t newline = stderr_text.find('\n', offset);
            const std::string line = stderr_text.substr(
                offset, newline == std::string::npos ? std::string::npos : newline - offset);
            offset = newline == std::string::npos ? stderr_text.size() : newline + 1;
            if (line.empty()) {
                continue;
            }
            ++lines;
            require(line[0] == '{', "non-JSON log line: " + line);
            json_error_t error = {};
            json_t* entry = json_loads(line.c_str(), JSON_REJECT_DUPLICATES, &error);
            require(entry != nullptr && json_is_object(entry),
                    "log line is not a JSON object: " + line);
            require(json_is_string(json_object_get(entry, "timestamp")) &&
                        json_is_string(json_object_get(entry, "level")) &&
                        json_is_string(json_object_get(entry, "event")),
                    "log line misses fixed fields: " + line);
            json_decref(entry);
        }
        require(lines >= 2, "Host produced no log lines across deploy and shutdown");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_metrics_endpoint") {
        // M2 item 7 (design §12.1): GET /metrics on the Admin unix socket
        // returns Prometheus text for the fixed low-cardinality metric
        // families — worker events, recovery, deploy stages, isolation and
        // process resources — with controlled labels only. No request IDs,
        // URLs, version free text or error messages ever become labels.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string body = "{\"app\":\"orders\",\"version\":\"v1\"}";
        const std::string deploy_request = "POST /v1/deploy HTTP/1.1\r\nHost: local\r\n"
                                           "Content-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\n\r\n" + body;
        json_t* root = parse_response(http_request(fixture.socket_path, deploy_request), 202);
        json_t* id = json_object_get(root, "operationId");
        require(json_is_string(id), "managed deploy omitted its operation ID");
        const std::string operation = json_string_value(id);
        json_decref(root);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
        for (;;) {
            const std::string operation_request =
                "GET /v1/operations/" + operation + " HTTP/1.1\r\nHost: local\r\n\r\n";
            json_t* poll =
                parse_response(http_request(fixture.socket_path, operation_request), 200);
            json_t* state = json_object_get(poll, "state");
            require(json_is_string(state), "managed operation omitted its state");
            const std::string value = json_string_value(state);
            json_decref(poll);
            if (value == "active") {
                break;
            }
            require(value != "failed", "metrics deploy failed: " + fixture.diagnostics());
            require(std::chrono::steady_clock::now() < deadline,
                    "metrics deploy did not become active");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const std::string response =
            http_request(fixture.socket_path, "GET /metrics HTTP/1.1\r\nHost: local\r\n\r\n");
        require(response.rfind("HTTP/1.1 200 ", 0) == 0,
                "metrics endpoint returned a non-200 status: " + response);
        const std::size_t boundary = response.find("\r\n\r\n");
        require(boundary != std::string::npos,
                "metrics endpoint returned an incomplete HTTP response");
        const std::string body_text = response.substr(boundary + 4);
        // Prometheus text format.
        require(body_text.find("# TYPE workerlet_worker_events_total counter") != std::string::npos,
                "metrics omit the worker events family");
        require(body_text.find("event=\"starting\"") != std::string::npos ||
                    body_text.find("event=\"ready\"") != std::string::npos ||
                    body_text.find("event=\"crash\"") != std::string::npos,
                "metrics omit any worker event");
        require(body_text.find("workerlet_recovery_") != std::string::npos,
                "metrics omit the recovery family");
        require(body_text.find("workerlet_deploy_stage") != std::string::npos,
                "metrics omit the deploy stage family");
        require(body_text.find("workerlet_isolation_") != std::string::npos,
                "metrics omit the isolation family");
        require(body_text.find("workerlet_process_") != std::string::npos ||
                    body_text.find("workerlet_worker_rss_bytes") != std::string::npos,
                "metrics omit the process resource family");
        require(body_text.find("workerlet_log_") != std::string::npos,
                "metrics omit the log-drop family");
        // Controlled labels only: the App label is present, high-cardinality
        // label sources never are.
        require(body_text.find("app=\"orders\"") != std::string::npos,
                "metrics omit the controlled app label");
        require(body_text.find("request_id=") == std::string::npos &&
                    body_text.find("url=") == std::string::npos &&
                    body_text.find("host=") == std::string::npos &&
                    body_text.find("version=") == std::string::npos &&
                    body_text.find("error=") == std::string::npos,
                "metrics leaked a high-cardinality label");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_mid_deploy_keeps_old") {
        // M2 item 2a, boundary #7 (post version-mapping, pre active.json) —
        // a REAL SIGKILL, no clean-shutdown path. The v2 deploy must hang
        // in the worker-warm phase: by then the generation rename (Phase C)
        // and the version mapping (Phase D) have both hit the disk, but
        // persist_active_state (Phase F) has not run yet. The old active.json
        // is then the only authority; restart must keep v1 active and
        // serving, and the v2 generation + mapping must survive as inert
        // orphans (recovery never half-clears a published generation).
        //
        // A plain blocking worker cannot serve here: once v1 is durably
        // active, boot recovery waits for the replacement worker's READY
        // BEFORE publishing Admin readiness, so a host started with a
        // blocking worker never binds Admin (main.cc, "replacement worker
        // reaches READY before Admin readiness is published"). The warm
        // phase is instead hung with a self-forwarding worker script: the
        // first spawn (v1 boot recovery) execs the real worker so Admin
        // binds normally; the second spawn (v2 deploy warm) execs
        // /bin/sleep 30 and never emits READY.
        fixture.create_version("orders", "v2");
        replace_file(fixture.applications_root + "/orders/v2/bundle.mjs",
                     "export default { fetch: () => new Response('v2-different') };");
        const std::string warm_hang_worker = fixture.root + "/warm-hang-worker";
        const std::string warm_counter = fixture.root + "/warm-counter";
        write_file(warm_hang_worker, "#!/bin/sh\n"
                                     "if [ -f " +
                                         warm_counter +
                                         " ]; then\n"
                                         "  exec /bin/sleep 30\n"
                                         "fi\n"
                                         ": > " +
                                         warm_counter +
                                         "\n"
                                         "exec " +
                                         argv[3] + " \"$@\"\n");
        require(chmod(warm_hang_worker.c_str(), 0700) == 0,
                "cannot make warm-hang worker fixture executable");

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string first = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, first) == "active",
                "initial v1 deploy failed before the crash matrix");
        stop_host(fixture);
        const std::string g1 = active_generation(fixture);

        start_host(fixture, argv[2], warm_hang_worker.c_str());
        wait_for_socket(fixture);
        (void)deploy(fixture, "orders", "v2");
        // The audit anchor for the crash point: wait until the v2
        // generation AND its version mapping are both visible on disk
        // (Phases C and D done, i.e. every durable trace of the new
        // generation except active.json), while the warm phase is still
        // hung on /bin/sleep (Phase F not started → active.json is still
        // the old v1 document), then SIGKILL.
        const std::string generations = fixture.state_root + "/apps/orders/generations";
        const std::string mapping = fixture.state_root + "/apps/orders/versions/v2.json";
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
        bool published = false;
        while (std::chrono::steady_clock::now() < deadline) {
            for (const auto& entry : std::filesystem::directory_iterator(generations)) {
                if (entry.path().filename().string() != g1) {
                    published = true;
                    break;
                }
            }
            if (published && path_exists(mapping)) {
                break;
            }
            published = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(published, "v2 generation and mapping never reached the disk before "
                           "the crash");
        kill_host();
        // SIGKILL skips the clean-shutdown unlink, so the Admin socket
        // inode survives as crash evidence. The next boot removes it under
        // the three-evidence rule before rebinding (admin_api.cc), but the
        // fixture must not race that: wait_for_socket() only lstat's, so
        // the stale pathname would pass it before the new Host binds.
        require(path_exists(fixture.socket_path), "SIGKILL must leave the Admin socket in place");
        require(unlink(fixture.socket_path.c_str()) == 0,
                "cannot clear the crashed Host's stale Admin socket");

        // Restart: v1 must come back active and serving; the v2 generation
        // and its version mapping must still be on disk (inert orphans).
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture, "orders", "v1");
        require(path_exists(fixture.state_root + "/apps/orders/versions/v2.json"),
                "recovery cleaned a published version mapping");
        std::size_t generations_on_disk = 0;
        for (const auto& entry : std::filesystem::directory_iterator(generations)) {
            (void)entry;
            ++generations_on_disk;
        }
        require(generations_on_disk == 2,
                "recovery did not preserve the published orphan generation");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_staging_remnants") {
        // M2 item 2a, boundaries #1 and #2/#3 (staging phase): a crashed
        // deploy leaves stateRoot/staging/<op>/ behind. Restart must
        // succeed, keep the old version active, never treat the remnant as
        // a candidate generation, and never clean it (the COMPLETE/generation
        // boundary must not full-clean: a staged-but-unpublished tree is
        // still potential history, not garbage).
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the staging crash matrix");
        stop_host(fixture);

        plant_staging_remnant(fixture, "op-crash-partial", false);
        plant_staging_remnant(fixture, "op-crash-complete", true);

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture);
        require(path_exists(fixture.state_root + "/staging/op-crash-partial/bundle.bin"),
                "recovery cleaned a partial staging remnant");
        require(path_exists(fixture.state_root + "/staging/op-crash-complete/COMPLETE"),
                "recovery cleaned a COMPLETE-marked staging remnant");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_orphan_generation") {
        // M2 item 2a, boundaries #4-#7 (published generation, old active):
        // a crash after the generation rename but before active.json
        // covers both the visible-but-unsynced generation (an fsync crash
        // leaves the same visible tree) and the committed generation with a
        // version mapping but no active flip. The old active.json is the
        // only authority: restart must serve v1 and leave the orphan
        // generation + mapping inert on disk.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the orphan matrix");
        stop_host(fixture);
        const std::string g1 = active_generation(fixture);
        std::string g1_storage = g1;
        if (g1_storage.rfind("sha256:", 0) == 0) {
            g1_storage[6] = '-';
        }

        const std::string g2 = "sha256:" + std::string(64, '2');
        const std::string g2_storage = "sha256-" + std::string(64, '2');
        const std::string base = fixture.state_root + "/apps/orders/generations/";
        std::error_code copy_error;
        std::filesystem::copy(base + g1_storage, base + g2_storage,
                              std::filesystem::copy_options::recursive, copy_error);
        require(!copy_error, "cannot plant orphan generation: " + copy_error.message());
        write_file(fixture.state_root + "/apps/orders/versions/v2.json",
                   "{\"generation\":\"" + g2 + "\"}\n");

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture, "orders", "v1");
        require(path_exists(base + g2_storage + "/COMPLETE"),
                "recovery removed a published orphan generation");
        require(path_exists(fixture.state_root + "/apps/orders/versions/v2.json"),
                "recovery removed an orphan version mapping");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_quarantined_not_resurrected") {
        // M2 item 2a: a quarantined tombstone (the item-5 QUARANTINING
        // protocol's persisted state) must survive a restart — the Host
        // must not resurrect a worker for it, must keep the document and
        // its reason, and must still boot.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the quarantine matrix");
        stop_host(fixture);
        const std::string g1 = active_generation(fixture);

        replace_file(fixture.state_root + "/apps/orders/active.json",
                     "{\"schema\":\"workerlet-active-v1\",\"app\":\"orders\","
                     "\"state\":\"quarantined\",\"version\":\"v1\","
                     "\"generation\":\"" +
                         g1 +
                         "\","
                         "\"reason\":\"CRASH_BUDGET_EXCEEDED\"}");

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        json_t* apps =
            parse_response(http_request(fixture.socket_path,
                                        "GET /v1/apps/orders HTTP/1.1\r\nHost: local\r\n\r\n"),
                           200);
        require(json_is_false(json_object_get(apps, "active")),
                "quarantined App resurrected its worker on restart");
        json_decref(apps);
        json_t* state =
            json_loads(read_file(fixture.state_root + "/apps/orders/active.json").c_str(),
                       JSON_REJECT_DUPLICATES, nullptr);
        require(state != nullptr && json_is_string(json_object_get(state, "state")) &&
                    std::string(json_string_value(json_object_get(state, "state"))) ==
                        "quarantined" &&
                    json_is_string(json_object_get(state, "reason")) &&
                    std::string(json_string_value(json_object_get(state, "reason"))) ==
                        "CRASH_BUDGET_EXCEEDED",
                "restart rewrote or lost the quarantined tombstone");
        json_decref(state);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_replaced") {
        // M2 item 5a row 1: an unexpected worker exit (real SIGKILL, no
        // clean drain) is observed by the Host and the worker is replaced
        // against the SAME committed generation — the replacement
        // revalidates the existing active generation and never rewrites
        // active.json, so the generation digest is unchanged and the App
        // keeps serving.
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the replacement matrix");
        const std::string g1 = active_generation(fixture);
        const long first = current_worker_pid();
        require(first > 0, "no live worker after the deploy");
        require(kill(first, SIGKILL) == 0, "cannot SIGKILL the managed worker");
        (void)wait_replacement(fixture, first);
        require(active_generation(fixture) == g1, "replacement rewrote the committed generation");
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_deploy_overlaps_quarantine") {
        // Hold only the next real Worker exec, before READY, so deployment
        // owns the App operation lock while the old generation exhausts
        // its budget. No protocol messages or Worker replies are faked.
        configure_small_crash_budget(fixture);
        const int port = pick_port();
        add_public_listener(fixture, port);
        fixture.create_version("orders", "v2", "quarantine-new-generation");
        const std::string arm = fixture.root + "/arm", claim = fixture.root + "/claim";
        const std::string held_pid_file = fixture.root + "/held.pid",
                          release = fixture.root + "/release";
        const std::string wrapper = fixture.root + "/gated-real-worker";
        write_file(
            wrapper,
            "#!/bin/sh\n"
            "if [ -e '" +
                arm + "' ] && mkdir '" + claim +
                "' 2>/dev/null; then\n"
                "  printf '%s\\n' \"$$\" > '" +
                held_pid_file +
                "'\n"
                "  count=0\n  while [ ! -e '" +
                release +
                "' ]; do\n"
                "    count=$((count+1))\n    [ \"$count\" -le 1000 ] || exit 90\n    sleep 0.01\n  done\nfi\n"
                "exec '" +
                std::string(argv[3]) + "' \"$@\"\n");
        require(chmod(wrapper.c_str(), 0700) == 0, "make actual Worker exec gate executable");
        start_host(fixture, argv[2], wrapper.c_str());
        wait_for_socket(fixture);
        wait_active(fixture, deploy(fixture));
        const std::string old_generation = active_generation(fixture);
        long worker = wait_current_worker(fixture);
        const std::string fetch =
            "GET /@workerlet/orders/ HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        require_http(http_exchange_tcp(port, fetch), 200, "managed-executable-ok",
                     "old generation serves before overlap");
        // The shared startup permit is singleflight per App. Consume the
        // first two budget events before holding the new warm; only the
        // final event needs to overlap the deployment's App lock.
        for (unsigned event = 0; event < 2; ++event) {
            require(kill(worker, SIGKILL) == 0,
                    "terminate exact old Worker before the overlap barrier");
            worker = wait_replacement(fixture, worker);
            bool served = false;
            const auto ready_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
            while (std::chrono::steady_clock::now() < ready_deadline) {
                const auto reply = http_exchange_tcp(port, fetch);
                if (reply.status == 200 && reply.body == "managed-executable-ok") {
                    served = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            require(served, "each old replacement actually serves before the next budget event");
        }
        write_file(arm, "");
        const auto next = deploy(fixture, "orders", "v2");
        long held_pid = -1;
        const auto held_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
        while (std::chrono::steady_clock::now() < held_deadline) {
            if (path_exists(held_pid_file))
                held_pid = std::strtol(read_file(held_pid_file).c_str(), nullptr, 10);
            if (held_pid > 0)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(held_pid > 0 && held_pid != worker,
                "new generation really waits before exec/READY");
        require(kill(worker, SIGKILL) == 0,
                "final old-generation budget event overlaps the new warm");
        bool decision = false;
        const auto decision_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5 * kTestWaitScale);
        while (std::chrono::steady_clock::now() < decision_deadline && !decision) {
            std::istringstream lines(fixture.diagnostics());
            std::string line;
            while (std::getline(lines, line)) {
                json_t* root = json_loads(line.c_str(), JSON_REJECT_DUPLICATES, nullptr);
                if (!root)
                    continue;
                const auto* event = json_string_value(json_object_get(root, "event"));
                const auto* generation = json_string_value(json_object_get(root, "generation"));
                const auto* result = json_string_value(json_object_get(root, "result"));
                decision = decision ||
                           (event && generation && result && std::string(event) == "quarantine" &&
                            generation == old_generation &&
                            std::string(result) == "crash_budget_exceeded");
                json_decref(root);
            }
            if (!decision)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Release the bounded gate even on an assertion failure below.
        write_file(release, "");
        require(decision, "actual old pool reaches quarantine while new warm holds the App lock");
        require(wait_terminal_state(fixture, next) == "active",
                "deployment commit must not deadlock with old quarantine");
        require_active_app(fixture, "orders", "v2");
        require_http(http_exchange_tcp(port, fetch), 200, "quarantine-new-generation",
                     "new generation serves after old quarantine");
        const auto new_generation = active_generation(fixture);
        require(new_generation != old_generation,
                "overlap test activates a different immutable generation");
        stop_host(fixture); // joins the persistence queue before inspecting disk
        require(active_generation(fixture) == new_generation,
                "late old event cannot replace the new durable identity");
        start_host(fixture, argv[2], wrapper.c_str());
        wait_for_socket(fixture);
        require_active_app(fixture, "orders", "v2");
        require_http(http_exchange_tcp(port, fetch), 200, "quarantine-new-generation",
                     "restart recovers new generation after the queued event");
        stop_host(fixture);
        std::cout
            << "PASS: real Host deployment overlaps old quarantine without deadlock or stale tombstone"
            << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_crash_loop_quarantines") {
        // M2 item 5a rows 2-3: repeated unexpected exits within the
        // instability window consume the generation's crash budget
        // (explicitly configured: maxEvents=2, so the 3rd window event
        // triggers). The Host must stop replacing, publish the quarantined
        // tombstone with CRASH_BUDGET_EXCEEDED, report the App inactive,
        // and never spawn again.
        configure_small_crash_budget(fixture);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the crash-loop matrix");
        (void)crash_to_quarantine(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_quarantine_releases_capacity") {
        configure_small_crash_budget(fixture);
        fixture.create_application("invoices", "capacity-reused");
        const int port = pick_port();
        add_public_listener(fixture, port);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        wait_active(fixture, deploy(fixture));
        crash_to_quarantine(fixture);
        const auto next = deploy(fixture, "invoices", "v1");
        const bool activated = wait_terminal_state(fixture, next) == "active";
        if (activated) {
            require_http(
                http_exchange_tcp(
                    port,
                    "GET /@workerlet/invoices/ HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"),
                200, "capacity-reused", "another App uses the actual reaped generation's capacity");
        }
        stop_host(fixture); // clean up the old implementation before reporting RED
        require(
            activated,
            "quarantined and actually reaped generation must release steady capacity for another App");
        std::cout << "PASS: quarantined generation releases actual worker capacity" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_quarantine_cleared_by_deploy") {
        // M2 item 5a row 4: the kKeepQuarantined tombstone must not block
        // a human-ordered deploy. An explicit deploy of a NEW Version
        // clears the quarantine, activates a fresh generation, and resets
        // the crash budget — the freshly activated worker may crash once
        // and is replaced, not instantly re-quarantined (the counter did
        // not carry over).
        configure_small_crash_budget(fixture);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the quarantine-clear matrix");
        const std::string g1 = crash_to_quarantine(fixture);

        fixture.create_version("orders", "v2");
        replace_file(fixture.applications_root + "/orders/v2/bundle.mjs",
                     "export default { fetch: () => new Response('v2-different') };");
        const std::string redeploy = deploy(fixture, "orders", "v2");
        require(wait_terminal_state(fixture, redeploy) == "active",
                "explicit deploy did not clear the quarantine");
        require_active_app(fixture, "orders", "v2");
        const std::string g2 = active_generation(fixture);
        require(g2 != g1, "deploy after quarantine reused the quarantined generation");
        // Budget reset: one more crash is replaced, never re-quarantined.
        const long fresh = current_worker_pid();
        require(fresh > 0, "no live worker after the quarantine-clearing deploy");
        require(kill(fresh, SIGKILL) == 0, "cannot SIGKILL the freshly activated worker");
        (void)wait_replacement(fixture, fresh);
        require_active_app(fixture, "orders", "v2");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_boot_recovery_bounded") {
        // M2 item 5a boot boundedness: the crash budget is per-process
        // memory, so a clean restart must not inherit a nearly-exhausted
        // counter — a worker that consumed events 1-2 of the budget before
        // shutdown must recover and survive two more crashes without
        // instantly quarantining. The fresh counter must still close the
        // loop: the 3rd post-restart event quarantines exactly as before.
        configure_small_crash_budget(fixture);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        require(wait_terminal_state(fixture, operation) == "active",
                "initial deploy failed before the boot matrix");
        long worker = current_worker_pid();
        require(worker > 0, "no live worker after the deploy");
        // Consume most of the budget, then stop cleanly (normal shutdown
        // is not an instability event: no tombstone is expected).
        for (int event = 1; event <= 2; ++event) {
            require(kill(worker, SIGKILL) == 0, "cannot SIGKILL the managed worker");
            worker = wait_replacement(fixture, worker);
        }
        stop_host(fixture);

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture);
        const std::string g1 = active_generation(fixture);
        // The recovered worker serves the same committed generation and
        // the budget starts from zero: two more crashes are replaced.
        worker = current_worker_pid();
        require(worker > 0, "no live worker after the restart");
        for (int event = 1; event <= 2; ++event) {
            require(kill(worker, SIGKILL) == 0, "cannot SIGKILL the managed worker");
            worker = wait_replacement(fixture, worker);
        }
        require(active_generation(fixture) == g1,
                "post-restart replacement rewrote the committed generation");
        // The fresh budget is a real budget: the 3rd event still
        // quarantines.
        require(kill(worker, SIGKILL) == 0, "cannot SIGKILL the managed worker");
        require_quarantined(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // M2 item 5b §10.5.6: a crash-looping App's replacement requests must
    // not starve another App's deploy — the shared fair startup-permit
    // queue hands the next permit to the other App in bounded time, and
    // the crash-looping App is slowed, never stopped.
    if (mode == "host_managed_executable_crash_loop_does_not_starve_other_app") {
        Fixture fixture;
        fixture.create_application("invoices");
        fixture.replace_host_text("\"capacity\":{\"workersTotal\":1}}",
                                  "\"capacity\":{\"workersTotal\":2},"
                                  "\"recovery\":{\"crashBudget\":{\"maxEvents\":5,"
                                  "\"window\":\"60s\"}}}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string orders_operation = deploy(fixture, "orders", "v1");
        wait_active(fixture, orders_operation);
        require_active_app(fixture, "orders");
        // Drive orders into a crash loop; the last grant is orders', so
        // the queue's fairness state prefers another App next.
        for (int cycle = 0; cycle < 2; ++cycle) {
            const long pid = wait_current_worker(fixture);
            require(kill(pid, SIGKILL) == 0, "cannot SIGKILL the orders worker");
            wait_replacement(fixture, pid);
        }
        // The third crash's replacement is still in backoff when the
        // invoices deploy is issued; both join the shared queue.
        const long orders_worker = wait_current_worker(fixture);
        require(kill(orders_worker, SIGKILL) == 0, "cannot SIGKILL the orders worker");
        const std::string invoices_operation = deploy(fixture, "invoices", "v1");
        // The invoices deploy completes in bounded time even though the
        // orders replacement keeps re-joining the queue behind it.
        wait_active(fixture, invoices_operation);
        require_active_app(fixture, "invoices");
        // The orders replacement still arrives: the fair queue slows a
        // crash-looping App but never starves it. Require the pair to
        // hold across several polls: a replacement that appears and dies
        // instantly is still starvation, and trusting one instant lets
        // the assertion's re-read race the worker's exit. On failure the
        // Host's own stderr (spawn errors, backoff, quarantine) ships in
        // the diagnostic.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
        int stable = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (live_worker_children().size() >= 2) {
                if (++stable >= 5) {
                    break;
                }
            } else {
                stable = 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        require(stable >= 5, "orders replacement starved or unstable behind the invoices "
                             "deploy: " +
                                 fixture.diagnostics());
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // M2 item 6: the active health probe (design §7.4). A configured
    // healthCheck turns the supervisor's poll loop into a probe loop:
    // every recovery.activeHealthInterval the worker's GET path is
    // probed, two consecutive non-2xx verdicts (recovery
    // .activeHealthFailures) recycle the worker through the item-5a
    // replacement chain, and each recycle counts against the shared
    // instability budget (§10.5.2) — a persistently unhealthy App reaches
    // quarantine exactly like a crash loop. The worker is never killed
    // here: every pid rotation is probe-driven.
    if (mode == "host_managed_executable_active_health_recycles_unhealthy") {
        Fixture fixture;
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"healthCheck":{"path":"/health","timeout":"500ms"}})json");
        replace_file(fixture.applications_root + "/orders/v1/bundle.mjs",
                     "export default { fetch: (request) => {"
                     // The probe delivers the data-plane URL shape (absolute URL,
                     // App id as the authority), so the handler matches the probe
                     // exactly like a real request to /health.
                     "  if (request.url === 'http://orders/health') {"
                     "    return new Response('down', { status: 503 });"
                     "  }"
                     "  return new Response('managed-executable-ok');"
                     "} };");
        fixture.replace_host_text("\"capacity\":{\"workersTotal\":1}}",
                                  "\"capacity\":{\"workersTotal\":1},"
                                  "\"recovery\":{\"healthCheck\":{\"interval\":\"250ms\","
                                  "\"failures\":2},"
                                  "\"crashBudget\":{\"maxEvents\":2,\"window\":\"60s\"}}}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        const long initial = current_worker_pid();
        require(initial > 0, "no live worker before the health probe loop");
        // Two consecutive 503 verdicts recycle the worker: the first
        // live pid that differs from `initial` is the probe-driven
        // replacement (budget event 1 of maxEvents=2).
        long worker = wait_replacement(fixture, initial);
        // Recycle #2 (budget event 2)...
        worker = wait_replacement(fixture, worker);
        // Recycle #3 exceeds the budget: the Host must quarantine,
        // never keep recycling. The diagnostics prove every rotation was
        // probe-driven: consecutive-failure verdicts and the health
        // recycle message, with NO crash-path message anywhere (nothing
        // was killed in this test).
        require_quarantined(fixture);
        const std::string diagnostics = fixture.diagnostics();
        require(diagnostics.find("health probe failed (2 consecutive)") != std::string::npos,
                "no probe-failure evidence in Host diagnostics");
        require(diagnostics.find("replaced unhealthy worker") != std::string::npos,
                "replacement was not probe-driven in Host diagnostics");
        require(diagnostics.find("replaced crashed worker") == std::string::npos,
                "a crash path claimed the probe-driven replacement");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // A healthy probe path must never recycle: the worker stays put
    // across many probe cycles and the App stays active. This guards the
    // probe against an always-fail implementation (the passive signal
    // must remain the sole replacement trigger for a healthy worker).
    if (mode == "host_managed_executable_active_health_healthy_stays") {
        Fixture fixture;
        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"healthCheck":{"path":"/health","timeout":"500ms"}})json");
        fixture.replace_host_text("\"capacity\":{\"workersTotal\":1}}",
                                  "\"capacity\":{\"workersTotal\":1},"
                                  "\"recovery\":{\"healthCheck\":{\"interval\":\"250ms\","
                                  "\"failures\":2},"
                                  "\"crashBudget\":{\"maxEvents\":2,\"window\":\"60s\"}}}");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string operation = deploy(fixture);
        wait_active(fixture, operation);
        const long initial = current_worker_pid();
        require(initial > 0, "no live worker before the healthy probe window");
        // ~16 probe cycles at 250ms; the worker must survive them all.
        const auto window =
            std::chrono::steady_clock::now() + std::chrono::seconds(4 * kTestWaitScale);
        while (std::chrono::steady_clock::now() < window) {
            require(current_worker_pid() == initial,
                    "healthy worker was recycled by the active health "
                    "probe: " +
                        fixture.diagnostics());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_host_config_fifo") {
        require(unlink(fixture.host_config.c_str()) == 0 &&
                    mkfifo(fixture.host_config.c_str(), 0600) == 0,
                "cannot create host.json FIFO fixture");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_host_config_symlink") {
        const std::string target = fixture.root + "/host.real.json";
        require(rename(fixture.host_config.c_str(), target.c_str()) == 0 &&
                    symlink(target.c_str(), fixture.host_config.c_str()) == 0,
                "cannot create host.json symlink fixture");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_embedded_nul_path") {
        fixture.replace_host_text(fixture.socket_path, fixture.socket_path + "\\u0000ignored");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_ambiguous_secret_template") {
        fixture.replace_host_text("/{application}\"", "/{application}/ignored\"");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_unsafe_admin_mode") {
        // host-v2 fixes the production Admin socket at 0600 and rejects any
        // explicit admin.mode field fail-closed.
        fixture.replace_host_text("\"admin\":{\"unix\":", "\"admin\":{\"mode\":\"0666\",\"unix\":");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_negative_workers_total") {
        // Release hardening: a negative capacity.workersTotal must fail
        // startup (the unsigned cast would otherwise turn -1 into
        // UINT64_MAX and grant absurd capacity).
        fixture.replace_host_text("\"workersTotal\":1", "\"workersTotal\":-1");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_oversized_workers_total") {
        // Release hardening: capacity.workersTotal beyond INT_MAX must fail
        // startup (the value is narrowed to int for the capacity permit;
        // without the ceiling the narrow wraps negative).
        fixture.replace_host_text("\"workersTotal\":1", "\"workersTotal\":2147483648");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_negative_max_inflight") {
        // Release hardening: a negative maximums.request.maxInflight
        // must fail startup (the unsigned cast would otherwise accept it).
        fixture.replace_host_text("\"maximums\":{\"request\":{\"maxInflight\":10000}}",
                                  "\"maximums\":{\"request\":{\"maxInflight\":-5}}");
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_rejects_zero_or_negative_pool_bounds") {
        // Release hardening: workerlet.json invalid pool bounds must fail the
        // deploy, never spin up a zero/negative worker pool or overflow into
        // the uint32 cast.
        fixture.create_version("orders", "v2");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":0}})json");
        const std::string zero_workers = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, zero_workers) == "failed",
                "pool.workers=0 deployed active");

        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"minReady":-2,"maxWorkers":1}})json");
        const std::string negative_min = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, negative_min) == "failed",
                "pool.minReady=-2 deployed active");

        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"minReady":1,"maxWorkers":0}})json");
        const std::string zero_max = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, zero_max) == "failed",
                "pool.maxWorkers=0 deployed active");

        replace_file(
            fixture.applications_root + "/orders/v1/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"minReady":1,"maxWorkers":-3}})json");
        const std::string negative_max = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, negative_max) == "failed",
                "pool.maxWorkers=-3 deployed active");

        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_enforces_global_worker_capacity") {
        fixture.create_application("payments");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string first = deploy(fixture, "orders");
        require(wait_terminal_state(fixture, first) == "active",
                "first App did not consume the one-worker Host capacity");
        const std::string second = deploy(fixture, "payments");
        require(wait_terminal_state(fixture, second) == "failed",
                "Host activated more workers than capacity.workersTotal");
        require_active_app(fixture);
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_redeploys_with_capacity_one") {
        // host-v2 automatically derives activationSurgeWorkers >= 2 so a
        // zero-downtime replacement of a 1-worker App succeeds when
        // capacity.workersTotal == 1.
        fixture.create_version("orders", "v2");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string first = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, first) == "active",
                "initial deploy did not consume the App's worker slot");
        const std::string replacement = deploy(fixture, "orders", "v2");
        require(wait_terminal_state(fixture, replacement) == "active",
                "capacity one prevented replacement of its existing App");
        require_active_app(fixture, "orders", "v2");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_executable_recovery_consumes_capacity") {
        fixture.create_application("payments");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string first = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, first) == "active",
                "initial deploy did not become active before restart");
        stop_host(fixture);

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture, "orders", "v1");
        const std::string second = deploy(fixture, "payments", "v1");
        require(wait_terminal_state(fixture, second) == "failed",
                "recovered worker did not consume global Host capacity");
        require_active_app(fixture, "orders", "v1");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_retired_stream_tenant_memory") {
        const int port = pick_port();
        replace_file(
            fixture.host_config,
            "{\"apiVersion\":\"workerlet/host-v2\",\"paths\":{\"applications\":\"" +
                fixture.applications_root + "\",\"state\":\"" + fixture.state_root +
                "\",\"secrets\":\"" + fixture.secret_root + "/{application}\"}," +
                "\"admin\":{\"unix\":\"" + fixture.socket_path + "\"}," +
                "\"listeners\":[{\"name\":\"public\",\"tcp\":\"127.0.0.1:" + std::to_string(port) +
                "\",\"routing\":{\"mode\":\"path\"}}]," + "\"capacity\":{\"workersTotal\":4}," +
                "\"tenancy\":{\"overrides\":{\"shared\":{\"hardMemory\":\"1MiB\"}}}}");
        fixture.create_application("peer");
        for (const auto& app : {"orders", "peer"}) {
            replace_file(
                fixture.applications_root + "/" + app + "/v1/workerlet.json",
                R"({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","pool":{"workers":1}})");
        }
        install_held_orders_stream(fixture);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        wait_active(fixture, deploy(fixture, "orders", "v1", "shared"));
        const int fd = open_held_orders_stream(port);
        wait_active(fixture, retire(fixture, "orders"));
        const auto rejected = deploy(fixture, "peer", "v1", "shared");
        require(wait_terminal_state(fixture, rejected) == "failed",
                "retiring the still-open stream released its tenant's memory early");
        const auto metrics =
            http_request(fixture.socket_path, "GET /metrics HTTP/1.1\r\nHost: local\r\n\r\n");
        require(
            metrics.find(
                "workerlet_pool_rejections_total{app=\"peer\",tenant=\"shared\",reason=\"tenant_hard_memory\"} 1") !=
                std::string::npos,
            "peer deploy failed without the expected tenant memory rejection");
        // C1 3-surface parity: Admin GET /v1/apps/peer and structured logs
        // report the exact same canonical rejection reason as /metrics.
        json_t* peer_status = parse_response(
            http_request(fixture.socket_path, "GET /v1/apps/peer HTTP/1.1\r\nHost: local\r\n\r\n"),
            200);
        json_t* rejections = json_object_get(peer_status, "rejections");
        json_t* last_rejection = json_object_get(peer_status, "lastRejectionReason");
        require(json_is_object(rejections) &&
                    json_integer_value(json_object_get(rejections, "tenant_hard_memory")) == 1 &&
                    json_is_string(last_rejection) &&
                    std::string(json_string_value(last_rejection)) == "tenant_hard_memory",
                "Admin /v1/apps/peer omitted canonical tenant_hard_memory rejection diagnostics");
        json_decref(peer_status);
        const std::string diag = fixture.diagnostics();
        require(diag.find("\"event\":\"pool_rejection\"") != std::string::npos &&
                    diag.find("\"app\":\"peer\"") != std::string::npos &&
                    diag.find("\"tenant\":\"shared\"") != std::string::npos &&
                    diag.find("\"reason\":\"tenant_hard_memory\"") != std::string::npos,
                "Structured logs omitted canonical pool_rejection entry for tenant_hard_memory: " +
                    diag);
        close(fd);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
        while (!live_worker_children().empty()) {
            require(std::chrono::steady_clock::now() < deadline,
                    "retired worker did not exit after disconnect");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        wait_active(fixture, deploy(fixture, "peer", "v1", "shared"));
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_http_e2e_multi_app") {
        // §9.6 E2E through the real TCP data plane: listener-routed deploy,
        // multi-App isolation (item 7), in-place replacement (item 4), and
        // the retire tombstone — new requests get 404 (item 6) while the
        // surviving App keeps serving.
        const int port = pick_port();
        add_public_listener(fixture, port);
        // Two Apps each hold a 1-worker pool; the fixture's default
        // workersTotal of 1 must grow to fit both (§9.6-7). §9.4: the
        // in-place replacement below overlaps the old and new generations,
        // so one surge slot is granted.
        fixture.replace_host_text("\"capacity\":{\"workersTotal\":1}",
                                  "\"capacity\":{\"workersTotal\":4}");
        fixture.create_application("payments", "payments-executable-ok");
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);

        const std::string first = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, first) == "active",
                "the E2E App did not reach active state");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "managed-executable-ok",
                     "a configured listener did not reach the deployed App "
                     "(§9.6-1)");

        // A path that never names an App stays the router's 404.
        require_http(http_exchange_tcp(port, "GET /admin HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     404, "path routing requires the /@workerlet/{app} prefix",
                     "a non-App path did not map to 404");

        // Second App: real multi-App routing without cross-App bleed (§9.6-7).
        const std::string second = deploy(fixture, "payments", "v1");
        require(wait_terminal_state(fixture, second) == "active",
                "the second App did not reach active state");
        require_http(http_exchange_tcp(port, "GET /@workerlet/payments/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "payments-executable-ok",
                     "the payments App did not serve its own response");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "managed-executable-ok", "the payments deploy bled into orders (§9.6-7)");

        // In-place replacement: new requests only reach the new generation
        // (§9.6-4); the other App is untouched.
        fixture.create_version("orders", "v2", "orders-v2-ok");
        const std::string replacement = deploy(fixture, "orders", "v2");
        require(wait_terminal_state(fixture, replacement) == "active",
                "the orders replacement did not reach active state");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "orders-v2-ok",
                     "new requests did not move to the replacement "
                     "generation (§9.6-4)");
        require_http(http_exchange_tcp(port, "GET /@workerlet/payments/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "payments-executable-ok", "the orders replacement bled into payments");

        // Retire: the route becomes a tombstone — new requests are 404
        // (§9.6-6), while the live App keeps serving.
        const std::string retired = retire(fixture, "payments");
        require(wait_terminal_state(fixture, retired) == "active",
                "the payments retire did not complete");
        require_http(http_exchange_tcp(port, "GET /@workerlet/payments/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     404, "app retired", "a retired App did not map to 404 (§9.6-6)");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "orders-v2-ok", "the retire bled into a live App");

        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_http_restart_recovers_route") {
        // §9.6-3: after a restart the recovered generation serves over the
        // real listener again — the durable active document, not the
        // upload, is the recovery source.
        const int port = pick_port();
        add_public_listener(fixture, port);
        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        const std::string first = deploy(fixture, "orders", "v1");
        require(wait_terminal_state(fixture, first) == "active",
                "the restart E2E App did not reach active state");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "managed-executable-ok",
                     "the pre-restart listener did not serve the App");
        stop_host(fixture);

        start_host(fixture, argv[2], argv[3]);
        wait_for_socket(fixture);
        require_active_app(fixture, "orders", "v1");
        require_http(http_exchange_tcp(port, "GET /@workerlet/orders/ HTTP/1.1\r\n"
                                             "Host: localhost\r\n"
                                             "Connection: close\r\n\r\n"),
                     200, "managed-executable-ok",
                     "the recovered generation did not serve over the "
                     "listener (§9.6-3)");
        stop_host(fixture);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_http_rejects_multiple_listeners") {
        // §9.2 all-or-fail / v1 single-consumer event sink: two configured
        // listeners fail startup closed instead of serving with a broken
        // response fan-out.
        const int port = pick_port();
        add_public_listener(fixture, port, 2);
        start_host(fixture, argv[2], argv[3]);
        require_startup_rejected(fixture, std::chrono::seconds(1 * kTestWaitScale));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    fail("unknown managed executable test mode");
}
