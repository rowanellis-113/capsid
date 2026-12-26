// workerlet executable entry point.
//
// Two execution shapes:
//   - Local dev mode (default, cross-platform): mounts an isomorphic app dir
//     (--app-dir <dir>) onto LocalDevHost (GenerationPool + ManagedListener).
//   - Managed production mode (--mode managed, Linux, macOS, Windows): reads
//     host.json, recovers durable state, and runs the Unix-socket Admin
//     coordinator (implemented in src/host/managed_runtime.cc).
// stdout never carries readiness or logs; diagnostics go to stderr.

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "build_identity.h"
#include "common/node_builtin_modules.h"
#include "host/bytecode_attestation.h"
#include "host/config.h"
#include "host/inspector_service.h"
#include "host/local_dev_host.h"
#include "host/managed_runtime.h"
#include "host/metrics.h"
#include "host/parent_stop_monitor.h"
#include "host/structured_log.h"
#include "common/json_escape.h"
#include "host/net_target.h"

#include <boost/asio/ip/address.hpp>
#include <boost/system/error_code.hpp>

#if defined(_WIN32)
#include "common/win32_compat.h"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace workerlet::host {

[[noreturn]] void startup_fail(const std::string& message) {
    // M2 item 7 (§12.2): a startup failure is a structured line on stderr
    // — one JSON object with the fixed field set, message JSON-escaped.
    // There is no StructuredLog instance yet at this point (a failure may
    // precede its construction), so the line is written directly.
    const std::string escaped = workerlet::json_escape(message);
    const std::uint64_t timestamp_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
    std::fprintf(stderr,
                 "{\"timestamp\":\"%llu\",\"level\":\"error\","
                 "\"event\":\"startup\",\"result\":\"fail\","
                 "\"message\":\"%s\"}\n",
                 static_cast<unsigned long long>(timestamp_ms), escaped.c_str());
    std::exit(2);
}

} // namespace workerlet::host

namespace {

[[noreturn]] void fail(const std::string& message) { workerlet::host::startup_fail(message); }

#if defined(_WIN32)
// `_get_osfhandle` treats a descriptor whose CRT slot is not FOPEN as an
// invalid parameter; with the default handler that terminates the process
// (Node's `stdio: 'ignore'` for an extra fd leaves exactly such a slot).
// Install a no-op invalid-parameter handler just for this lookup so an
// unusable --ready-fd reports "not an open descriptor" instead of crashing.
void windows_invalid_parameter_noop(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int,
                                    std::uintptr_t) {}

bool ready_fd_is_open(int fd) {
    const _invalid_parameter_handler previous =
        _set_invalid_parameter_handler(windows_invalid_parameter_noop);
    const bool open = _get_osfhandle(fd) != -1;
    _set_invalid_parameter_handler(previous);
    return open;
}
#endif

bool valid_application_id(const std::string& application) {
    return workerlet::host::valid_tenant_id(application);
}

std::uint64_t parse_positive_integer(const std::string& value, const char* name) {
    if (value.empty()) {
        fail(std::string("--") + name + " requires a positive integer");
    }
    for (const char c : value) {
        if (c < '0' || c > '9') {
            fail(std::string("--") + name + " requires a positive integer: " + value);
        }
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' || parsed == 0 ||
        parsed > static_cast<unsigned long long>(std::numeric_limits<std::int64_t>::max())) {
        fail(std::string("--") + name + " requires a positive integer: " + value);
    }
    return static_cast<std::uint64_t>(parsed);
}

int parse_open_output_fd(const std::string& raw, const char* flag_name, bool require_above_two) {
    const std::uint64_t parsed = parse_positive_integer(raw, flag_name);
    if ((require_above_two && parsed < 3) ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<short>::max())) {
        fail(std::string("--") + flag_name +
             (require_above_two ? " must be a descriptor above 2"
                                : " must be a positive descriptor number"));
    }
    const int fd = static_cast<int>(parsed);
#if defined(_WIN32)
    if (!ready_fd_is_open(fd)) {
        fail(std::string("--") + flag_name + " is not an open descriptor");
    }
#else
    if (fcntl(fd, F_GETFD) == -1) {
        fail(std::string("--") + flag_name + " is not an open descriptor");
    }
#endif
    return fd;
}

// host:port or [ipv6]:port; decimal ports in [0, 65535].
void parse_listen(const std::string& value, std::string* out_address, std::uint16_t* out_port) {
    if (!workerlet::parse_tcp_endpoint(value, out_address, out_port, /*allow_zero_port=*/true)) {
        fail("--listen requires host:port with decimal port in [0, 65535]: " + value);
    }
}

// Keep the watcher inside this call so it is joined before the caller's
// host object is destroyed, including when startup or run() throws.
int run_local_with_parent_stop(workerlet::host::LocalDevHost& host,
                               std::unique_ptr<workerlet::host::ParentStopMonitor> monitor,
                               workerlet::host::StructuredLog* log) {
    std::string error;
    if (monitor && !monitor->start([&host] { host.request_stop(); }, &error)) {
        log->log(workerlet::host::LogLane::kControl,
                 {.level = "error",
                  .event = workerlet::host::log_events::kStartup,
                  .result = "fail",
                  .message = error});
        return 1;
    }
    int result = host.run();
    if (monitor) {
        monitor->cancel();
        if (!monitor->error().empty()) {
            log->log(workerlet::host::LogLane::kControl,
                     {.level = "error",
                      .event = workerlet::host::log_events::kShutdown,
                      .result = "fail",
                      .message = monitor->error()});
            result = 1;
        }
    }
    return result;
}
void print_help() {
    std::fputs(
        "Usage:\n"
        "  Local development host (Linux, macOS, Windows):\n"
        "    workerlet --app-dir <dir> [options]\n"
        "      --app-dir <dir>           Application directory containing workerlet.json (default: .)\n"
        "      --app <id>                Application ID override (default: local)\n"
        "      --listen <ip:port>        TCP listen endpoint (default: 127.0.0.1:8080)\n"
        "      --worker <path>           Path to workerlet-core executable\n"
        "      --workers <count>         Fixed local worker count override (1..256)\n"
        "      --host-config <file>      Optional workerlet/host-v3 ceiling configuration\n"
        "      --secrets-dir <dir>       Directory of application secret files\n"
        "      --bindings-dir <dir>      Directory of installed Binding packages\n"
        "      --strict-sandbox <on|off> Enable platform worker sandbox enforcement\n"
        "      --compat-flag <flag>      Enable compatibility flag (nodejs_compat,\n"
        "                                service_worker_syntax; repeatable)\n"
        "      --ready-fd <fd>           File descriptor for workerlet-ready-v1 JSON line\n"
        "      --stop-fd <fd>            File descriptor (>2) whose EOF triggers graceful stop\n"
        "      --artifact-mode <mode>    Artifact selection: source, auto, bytecode\n"
        "                                Omit to cache eligible multi-worker source bundles\n"
        "      --bytecode-version <ver>  Expected bytecode attestation version (default: local)\n"
        "      --inspect <on|addr:port>  Enable loopback CDP inspector (single-worker dev only)\n"
        "      --inspect-brk <on|addr>   Break on first application statement before READY\n"
        "      --inspect-wait <on|addr>  Wait for debugger attach before evaluating application\n"
        "      --inspect-bindings <spec> Expose JS Binding targets: off (default), on, id1,id2\n"
        "      --inspect-brk-binding <id> Break on first statement of Binding <id>\n"
        "      --inspector-ready-fd <fd> File descriptor for inspector_ready JSON line\n"
        "      --inspect-attach-timeout-ms <ms> Attach wait timeout in ms (0 = unlimited)\n"
        "\n"
        "  Managed production host (Linux, macOS, Windows):\n"
        "    workerlet --mode managed --host-config <file> --worker <path> [options]\n"
        "      --host-config <file>      Managed workerlet/host-v3 configuration\n"
        "      --worker <path>           Path to workerlet-core executable\n"
        "      --data-dir <dir>          Optional host topology root (derives omitted paths & admin.unix)\n"
        "      --ready-fd <fd>           File descriptor for readiness signal after bind\n"
        "      --stop-fd <fd>            File descriptor (>2) whose EOF triggers graceful stop\n"
        "\n"
        "  General:\n"
        "    -h, --help                  Show this help message and exit\n"
        "    -V, --version               Show version information and exit\n",
        stdout);
}

void print_version() {
    std::fprintf(stdout, "workerlet %s (abi=%u fetchrpc=%u)\n", WORKERLET_BUILD_RUNTIME_VERSION,
                 WORKERLET_BUILD_ABI_VERSION, WORKERLET_BUILD_FETCHRPC_VERSION);
}

} // namespace

int main(int argc, char** argv) {
    for (int index = 1; index < argc; ++index) {
        if (argv[index] != nullptr &&
            (std::strcmp(argv[index], "--help") == 0 || std::strcmp(argv[index], "-h") == 0)) {
            print_help();
            return 0;
        }
    }
    if (argc == 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-V") == 0)) {
        print_version();
        return 0;
    }
#if defined(__GLIBC__)
    // P1 follow-up (review §12.2): transient pool/replacement threads
    // each parked a 64 MiB glibc malloc-arena reservation in the Host's
    // address space for its whole lifetime. Retired generations are now
    // destroyed promptly, so the thread population is small and stable;
    // cap the arena count so address space does not creep per
    // replacement burst. Threads beyond the cap share arenas (no
    // failure mode), only allocation contention.
    mallopt(M_ARENA_MAX, 8);
#endif
    std::map<std::string, std::string> values;
    std::vector<std::string> compat_flags;
    for (int index = 1; index < argc; ++index) {
        const char* arg = argv[index];
        if (arg == nullptr || arg[0] != '-' || arg[1] != '-') {
            fail("arguments must be --key value or --key=value pairs");
        }
        const std::string_view spec(arg + 2);
        const std::size_t eq = spec.find('=');
        std::string name;
        std::string value;
        if (eq != std::string_view::npos) {
            name.assign(spec.substr(0, eq));
            value.assign(spec.substr(eq + 1));
            if (name.empty()) {
                fail("arguments must be --key value or --key=value pairs");
            }
            if (value.empty()) {
                fail("missing value for --" + name);
            }
        } else {
            if (spec.empty()) {
                fail("arguments must be --key value or --key=value pairs");
            }
            name.assign(spec);
            const char* next = index + 1 < argc ? argv[++index] : nullptr;
            if (next == nullptr || next[0] == '\0') {
                fail("missing value for --" + name);
            }
            value = next;
        }
        if (name == "compat-flag") {
            if (!workerlet::is_valid_compatibility_flag(value)) {
                fail("unknown --compat-flag \"" + value +
                     "\": expected nodejs_compat or service_worker_syntax");
            }
            if (std::find(compat_flags.begin(), compat_flags.end(), value) == compat_flags.end()) {
                compat_flags.push_back(std::move(value));
            }
            continue;
        }
        if (values.find(name) != values.end()) {
            fail("duplicate argument: --" + name);
        }
        values[name] = std::move(value);
    }

    const auto optional_value = [&values](const std::string& name) -> const std::string* {
        const auto it = values.find(name);
        return it == values.end() ? nullptr : &it->second;
    };

    if (const std::string* mode = optional_value("mode")) {
        if (*mode == "managed") {
            const auto require = [&values](const std::string& name) -> std::string {
                auto it = values.find(name);
                if (it == values.end()) {
                    fail("missing --" + name);
                }
                return it->second;
            };
            // Strict managed CLI allowlist: --host-config, --worker, optional
            // --data-dir, optional --ready-fd, and optional --stop-fd.
            if (!compat_flags.empty()) {
                fail("--mode managed accepts only --host-config, --worker, --data-dir, "
                     "--ready-fd and --stop-fd");
            }
            for (const std::pair<const std::string, std::string>& entry : values) {
                if (entry.first != "mode" && entry.first != "host-config" &&
                    entry.first != "worker" && entry.first != "data-dir" &&
                    entry.first != "ready-fd" && entry.first != "stop-fd") {
                    fail("--mode managed accepts only --host-config, --worker, --data-dir, "
                         "--ready-fd and --stop-fd");
                }
            }
            workerlet::host::ManagedRuntimeOptions managed_options;
            managed_options.host_config_path = require("host-config");
            managed_options.worker_path = require("worker");
            if (const std::string* data_dir = optional_value("data-dir")) {
                managed_options.data_dir = *data_dir;
            }
            if (const std::string* ready_text = optional_value("ready-fd")) {
                managed_options.ready_fd = parse_open_output_fd(*ready_text, "ready-fd", false);
            }
            if (const std::string* stop_text = optional_value("stop-fd")) {
                const std::uint64_t parsed_stop = parse_positive_integer(*stop_text, "stop-fd");
                if (parsed_stop < 3 ||
                    parsed_stop > static_cast<std::uint64_t>(std::numeric_limits<short>::max()) ||
                    (managed_options.ready_fd >= 0 &&
                     parsed_stop == static_cast<std::uint64_t>(managed_options.ready_fd))) {
                    fail("--stop-fd must be a descriptor above 2 and distinct from --ready-fd");
                }
                managed_options.stop_fd = static_cast<int>(parsed_stop);
            }
            return workerlet::host::run_managed(managed_options);
        }
        fail("unknown --mode \"" + *mode + "\": only --mode managed is supported");
    }

    if (optional_value("data-dir") != nullptr) {
        fail("--data-dir is only valid with --mode managed");
    }

    // Strict allowlist for local dev CLI (docs/design/config-v2.md §5 &
    // docs/design/debugger/single-worker-cdp.md §7.1).
    static constexpr std::string_view known_local_arguments[] = {
        "app-dir",
        "app",
        "host-config",
        "listen",
        "worker",
        "workers",
        "secrets-dir",
        "bindings-dir",
        "strict-sandbox",
        "ready-fd",
        "stop-fd",
        "artifact-mode",
        "bytecode-version",
        "inspect",
        "inspect-brk",
        "inspect-wait",
        "inspect-bindings",
        "inspect-brk-binding",
        "inspector-ready-fd",
        "inspect-attach-timeout-ms",
    };
    for (const auto& argument : values) {
        bool known = false;
        for (const auto name : known_local_arguments) {
            if (argument.first == name) {
                known = true;
                break;
            }
        }
        if (!known) {
            fail("unknown argument: --" + argument.first);
        }
    }

    workerlet::host::LocalDevHostOptions options;
    options.compat_flags = std::move(compat_flags);
    if (const std::string* app_dir = optional_value("app-dir")) {
        options.app_dir = *app_dir;
    }
    if (const std::string* app = optional_value("app")) {
        options.application = *app;
    }
    if (!valid_application_id(options.application)) {
        fail("--app is not a valid App ID");
    }
    if (const std::string* host_cfg = optional_value("host-config")) {
        options.host_config_path = *host_cfg;
    }
    if (const std::string* listen = optional_value("listen")) {
        std::string addr;
        std::uint16_t port = 0;
        parse_listen(*listen, &addr, &port);
        boost::system::error_code address_error;
        const boost::asio::ip::address parsed = boost::asio::ip::make_address(addr, address_error);
        if (address_error) {
            fail("--listen requires an IP address: " + addr);
        }
        (void)parsed;
        options.listen = *listen;
        options.listen_explicit = true;
    }
    if (const std::string* worker = optional_value("worker")) {
        options.worker_path = *worker;
    }
    if (const std::string* workers = optional_value("workers")) {
        const std::uint64_t parsed = parse_positive_integer(*workers, "workers");
        constexpr std::uint64_t kMaxLocalWorkers = 256;
        if (parsed > kMaxLocalWorkers) {
            fail("--workers exceeds the local worker limit (" + std::to_string(kMaxLocalWorkers) +
                 ")");
        }
        options.workers_override = static_cast<std::uint32_t>(parsed);
    }
    if (const std::string* secrets_dir = optional_value("secrets-dir")) {
        options.secrets_dir = *secrets_dir;
    }
    if (const std::string* bindings_dir = optional_value("bindings-dir")) {
        options.bindings_dir = *bindings_dir;
    }
    if (const std::string* sandbox = optional_value("strict-sandbox")) {
        if (*sandbox != "on" && *sandbox != "off") {
            fail("--strict-sandbox must be on or off");
        }
        options.strict_sandbox = (*sandbox == "on");
    }
    if (const std::string* artifact_mode = optional_value("artifact-mode")) {
        options.explicit_artifact_mode = true;
        if (*artifact_mode == "source") {
            options.artifact_mode = workerlet::host::LocalArtifactMode::kSource;
        } else if (*artifact_mode == "auto") {
            options.artifact_mode = workerlet::host::LocalArtifactMode::kAuto;
        } else if (*artifact_mode == "bytecode") {
            options.artifact_mode = workerlet::host::LocalArtifactMode::kBytecode;
        } else {
            fail("--artifact-mode must be source, auto, or bytecode");
        }
    }
    if (const std::string* bc_version = optional_value("bytecode-version")) {
        if (!workerlet::host::is_valid_bytecode_version(*bc_version)) {
            fail("--bytecode-version must be a non-empty path segment without '/'");
        }
        options.bytecode_version = *bc_version;
    }

    const std::string* inspect_flag = optional_value("inspect");
    const std::string* inspect_brk_flag = optional_value("inspect-brk");
    const std::string* inspect_wait_flag = optional_value("inspect-wait");
    const std::string* inspect_bindings_flag = optional_value("inspect-bindings");
    const std::string* inspect_brk_binding_flag = optional_value("inspect-brk-binding");
    const std::string* inspector_ready_fd_flag = optional_value("inspector-ready-fd");
    const std::string* inspect_attach_timeout_flag = optional_value("inspect-attach-timeout-ms");
    const int primary_inspect_count =
        (inspect_flag ? 1 : 0) + (inspect_brk_flag ? 1 : 0) + (inspect_wait_flag ? 1 : 0);
    const bool any_inspect_flag = primary_inspect_count > 0 || inspect_bindings_flag != nullptr ||
                                  inspect_brk_binding_flag != nullptr ||
                                  inspector_ready_fd_flag != nullptr ||
                                  inspect_attach_timeout_flag != nullptr;
    if (any_inspect_flag) {
#if !defined(WORKERLET_DEBUGGER_ENABLED) || !WORKERLET_DEBUGGER_ENABLED
        fail("debugger flags (--inspect*) are unavailable because WORKERLET_ENABLE_DEBUGGER=OFF");
#endif
        if (primary_inspect_count == 0) {
            fail("--inspect-bindings, --inspect-brk-binding, --inspector-ready-fd, and "
                 "--inspect-attach-timeout-ms require --inspect, --inspect-brk, or --inspect-wait");
        }
        if (primary_inspect_count > 1) {
            fail("specify at most one of --inspect, --inspect-brk, or --inspect-wait");
        }
        if (options.workers_override > 1U) {
            fail("--inspect* requires single-worker mode (--workers 1)");
        }
        const std::string& ep_spec = inspect_flag       ? *inspect_flag
                                     : inspect_brk_flag ? *inspect_brk_flag
                                                        : *inspect_wait_flag;
        std::string ep_error;
        if (!workerlet::host::parse_inspector_loopback_endpoint(ep_spec, nullptr, nullptr,
                                                                &ep_error)) {
            fail(ep_error);
        }
        options.inspector.enabled = true;
        options.inspector.listen = ep_spec;
        options.inspector.app_mode =
            inspect_brk_flag ? workerlet::protocol::kInspectorAppBrk
                             : (inspect_wait_flag ? workerlet::protocol::kInspectorAppWait
                                                  : workerlet::protocol::kInspectorAppRun);
        if (inspect_bindings_flag != nullptr) {
            if (*inspect_bindings_flag == "off") {
                options.inspector.all_bindings = false;
                options.inspector.binding_filter.clear();
            } else if (*inspect_bindings_flag == "on") {
                options.inspector.all_bindings = true;
            } else {
                std::size_t pos = 0;
                while (pos <= inspect_bindings_flag->size()) {
                    const std::size_t comma = inspect_bindings_flag->find(',', pos);
                    const std::string item = comma == std::string::npos
                                                 ? inspect_bindings_flag->substr(pos)
                                                 : inspect_bindings_flag->substr(pos, comma - pos);
                    if (item.empty() || item.size() > workerlet::protocol::kInspectorMaxIdBytes) {
                        fail("--inspect-bindings contains an empty or oversized binding id");
                    }
                    options.inspector.binding_filter.push_back(item);
                    if (comma == std::string::npos) {
                        break;
                    }
                    pos = comma + 1;
                }
                if (options.inspector.binding_filter.size() >
                    workerlet::protocol::kInspectorMaxFilterCount) {
                    fail("--inspect-bindings exceeds the 64-binding limit");
                }
            }
        }
        if (inspect_brk_binding_flag != nullptr) {
            if (inspect_brk_binding_flag->empty() ||
                inspect_brk_binding_flag->size() > workerlet::protocol::kInspectorMaxIdBytes) {
                fail("--inspect-brk-binding requires a valid binding id");
            }
            options.inspector.brk_binding_id = *inspect_brk_binding_flag;
        }
        if (inspector_ready_fd_flag != nullptr) {
            options.inspector.ready_fd =
                parse_open_output_fd(*inspector_ready_fd_flag, "inspector-ready-fd", false);
        }
        if (inspect_attach_timeout_flag != nullptr) {
            if (*inspect_attach_timeout_flag == "0") {
                options.inspector.attach_timeout_ms = 0;
            } else {
                options.inspector.attach_timeout_ms = parse_positive_integer(
                    *inspect_attach_timeout_flag, "inspect-attach-timeout-ms");
            }
        }
    }

    if (const std::string* ready_text = optional_value("ready-fd")) {
        options.ready_fd = parse_open_output_fd(*ready_text, "ready-fd", false);
        if (options.inspector.ready_fd >= 0 && options.inspector.ready_fd == options.ready_fd) {
            fail("--inspector-ready-fd must be distinct from --ready-fd");
        }
    }

    std::unique_ptr<workerlet::host::ParentStopMonitor> parent_stop;
    if (const std::string* stop_text = optional_value("stop-fd")) {
        const std::uint64_t parsed_stop = parse_positive_integer(*stop_text, "stop-fd");
        if (parsed_stop < 3 ||
            parsed_stop > static_cast<std::uint64_t>(std::numeric_limits<short>::max()) ||
            (options.ready_fd >= 0 &&
             parsed_stop == static_cast<std::uint64_t>(options.ready_fd)) ||
            (options.inspector.ready_fd >= 0 &&
             parsed_stop == static_cast<std::uint64_t>(options.inspector.ready_fd))) {
            fail("--stop-fd must be a descriptor above 2, distinct from --ready-fd and "
                 "--inspector-ready-fd");
        }
        std::string stop_error;
        parent_stop =
            workerlet::host::ParentStopMonitor::create(static_cast<int>(parsed_stop), &stop_error);
        if (!parent_stop) {
            fail("--stop-fd: " + stop_error);
        }
    }

    auto structured_log =
        std::make_unique<workerlet::host::StructuredLog>([](const std::string& line) {
#if defined(_WIN32)
            const ssize_t written =
                ::write(STDERR_FILENO, line.data(), static_cast<unsigned int>(line.size()));
#else
            const ssize_t written = ::write(STDERR_FILENO, line.data(), line.size());
#endif
            (void)written;
        });
    auto metrics = std::make_unique<workerlet::host::MetricsRegistry>();
    options.log = structured_log.get();
    options.metrics = metrics.get();

    workerlet::host::LocalDevHost host(std::move(options));
    const int exit_code =
        run_local_with_parent_stop(host, std::move(parent_stop), structured_log.get());
    structured_log->log(workerlet::host::LogLane::kControl,
                        {.event = workerlet::host::log_events::kShutdown});
    structured_log->flush();
    return exit_code;
}
