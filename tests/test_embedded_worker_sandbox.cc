// Zero-Host Embedded Integration Smoke Test (Stage S4):
// Compiled WITHOUT capsid_host_core (zero Boost, zero OpenSSL, zero Jansson).
// Verifies BOTH embedded integration topologies under strict_sandbox = 1 on
// Linux, macOS, and Windows:
//   1. Standard sidecar embedding (installed Capsid::capsid_runtime + capsid-worker) +
//      capsid_compile_module_bytecode() + capsid_immutable_source_create().
//   2. Single-binary self-spawn embedding (capsid::runtime +
//      Capsid::capsid_worker_core via include/capsid/worker_embed.h) where this
//      executable spawns ITSELF as the OS-sandboxed strict worker process!

#include "capsid/runtime.h"
#include "capsid/worker_embed.h"
#include "common/win32_compat.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void require_ok(capsid_result r, const char* op) {
    if (r != CAPSID_OK) {
        const char* detail = capsid_last_error();
        std::cerr << "FAIL: " << op << " -> " << capsid_result_string(r)
                  << (detail ? (std::string(" (") + detail + ")") : std::string()) << std::endl;
        std::exit(1);
    }
}

#if !defined(_WIN32)
// These probes run at executable entry, before the Worker closes inherited FDs.
int run_compile_probe(const char* name) {
    if (std::strncmp(name, "check-fd-", 9) == 0) {
        const int fd = std::atoi(name + 9);
        if (fcntl(fd, F_GETFD) >= 0 || errno != EBADF) {
            return 1;
        }
        return write(STDOUT_FILENO, "ok", 2) == 2 ? 0 : 1;
    }
    if (std::strcmp(name, "closed-pipes") == 0) {
        if (write(STDOUT_FILENO, "partial", 7) != 7) {
            return 1;
        }
        close(STDIN_FILENO);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        sleep(3);
        return 0;
    }
    return -1;
}

void check_compile_lifetime(const char* self) {
    capsid_compile_options opts;
    require_ok(capsid_compile_options_init(&opts, sizeof(opts)), "compile_options_init");
    opts.worker_path = self;
    const uint8_t source[] = {';'};
    capsid_compile_result result = {};
    const int fd = fcntl(STDOUT_FILENO, F_DUPFD, 32);
    require(fd >= 0, "create inheritable descriptor");
    const std::string probe = "check-fd-" + std::to_string(fd);
    opts.source_name = probe.c_str();
    require_ok(capsid_compile_module_bytecode(&opts, source, sizeof(source), &result),
               "compiler must start without the host descriptor");
    require(result.size == 2 && std::memcmp(result.data, "ok", 2) == 0, "compiler probe output");
    capsid_compile_result_free(&result);
    require(fcntl(fd, F_GETFD) == 0, "parent descriptor must remain open and inheritable");
    close(fd);

    opts.source_name = "closed-pipes";
    opts.timeout_ms = 300;
    const auto start = std::chrono::steady_clock::now();
    const capsid_result rc = capsid_compile_module_bytecode(&opts, source, sizeof(source), &result);
    const char* detail = capsid_last_error();
    require(rc == CAPSID_CHILD_ERROR && detail && std::strstr(detail, "timed out"),
            "closed pipes must not end the compile deadline");
    require(std::chrono::steady_clock::now() - start < std::chrono::seconds(2),
            "compile waited for late process exit");
    require(!result.data && result.size == 0, "timeout published a partial result");
    int status = 0;
    require(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD, "compiler was not reaped");
}
#endif

template <class Fn> void pump_until(capsid_worker* worker, Fn on_event) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        const capsid_result flush = capsid_worker_flush(worker);
        require(flush == CAPSID_OK || flush == CAPSID_WOULD_BLOCK, "flush failed");
        capsid_event ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.struct_size = sizeof(ev);
        const capsid_result rc = capsid_worker_next_event(worker, &ev);
        if (rc == CAPSID_OK) {
            if (ev.type == CAPSID_EVENT_EXIT) {
                require(false, std::string("worker exited unexpectedly (status=") +
                                   std::to_string(ev.status) +
                                   ", flags=" + std::to_string(ev.flags) + ")");
            }
            if (ev.type == CAPSID_EVENT_ERROR) {
                std::string msg(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
                require(false, "worker error: " + msg);
            }
            if (on_event(ev)) {
                return;
            }
            continue;
        }
        require(rc == CAPSID_WOULD_BLOCK,
                std::string("next_event failed: ") + capsid_result_string(rc));
        capsid_pollfd pfd;
        std::memset(&pfd, 0, sizeof(pfd));
        pfd.fd = capsid_worker_fd(worker);
        pfd.events = POLLIN | (flush == CAPSID_WOULD_BLOCK ? POLLOUT : 0);
        require(capsid::win32::capsid_poll(&pfd, 1, 50) >= 0, "poll failed");
    }
    require(false, "timed out waiting for worker event");
}

void run_strict_worker_roundtrip(const char* worker_exe, const char* label,
                                 bool use_compiled_bytecode) {
    const std::string js = "function greet(name) { return 'strict:' + name; }\n"
                           "export default { fetch(req) { return new Response(greet('" +
                           std::string(label) +
                           "') + '|' + greet.toString().includes('strict:')); } };\n";

    capsid_protocol_options opts;
    require_ok(capsid_protocol_options_init(&opts, sizeof(opts)), "protocol_options_init");
    opts.descriptor_version = CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities = CAPSID_PROTOCOL_CAP_MODULE_WORKER;

    capsid_compile_result compiled = {NULL, 0};
    int64_t ro_source = -1;
    if (use_compiled_bytecode) {
        capsid_compile_options copts;
        require_ok(capsid_compile_options_init(&copts, sizeof(copts)), "compile_options_init");
        copts.worker_path = worker_exe;
        copts.source_name = "file:///embedded-strict.js";
        copts.strict_sandbox = 1u;
        require_ok(capsid_compile_module_bytecode(
                       &copts, reinterpret_cast<const uint8_t*>(js.data()), js.size(), &compiled),
                   "capsid_compile_module_bytecode");
        require(compiled.data != NULL && compiled.size > 0, "compiled bytecode non-empty");
        require_ok(capsid_immutable_source_create(reinterpret_cast<const uint8_t*>(js.data()),
                                                  js.size(), &ro_source),
                   "capsid_immutable_source_create");
        opts.descriptor_version = CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3;
        opts.borrowed_source_handle = ro_source;
        opts.borrowed_source_size = static_cast<uint64_t>(js.size());
    }

    capsid_worker_config cfg;
    capsid_worker_config_init(&cfg);
    cfg.worker_path = worker_exe;
    cfg.strict_sandbox = 1u;

    capsid_worker* worker = NULL;
    require_ok(capsid_worker_spawn_ex(&cfg, &opts, &worker), "spawn strict embedded worker");
    if (ro_source >= 0) {
        capsid_immutable_source_close(ro_source);
        ro_source = -1;
    }

    if (use_compiled_bytecode) {
        require_ok(capsid_worker_load_trusted_bytecode_named(worker, compiled.data, compiled.size,
                                                             "file:///embedded-strict.js"),
                   "load trusted bytecode");
        capsid_compile_result_free(&compiled);
    } else {
        require_ok(capsid_worker_load_bundle_named(worker,
                                                   reinterpret_cast<const uint8_t*>(js.data()),
                                                   js.size(), "file:///embedded-strict.js"),
                   "load source bundle");
    }

    uint32_t ready_flags = 0;
    pump_until(worker, [&ready_flags](const capsid_event& ev) {
        if (ev.type != CAPSID_EVENT_READY) {
            return false;
        }
        ready_flags = ev.flags;
        return true;
    });
    const uint32_t expected_base = CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE;
    require((ready_flags & expected_base) == expected_base,
            std::string(label) + ": READY flags missing PLATFORM_STRICT_BASE");

    require_ok(
        capsid_worker_begin_bodyless_request(worker, 1, "GET", "https://embedded.test/", NULL, 0),
        "begin request");
    std::string body;
    pump_until(worker, [worker, &body](const capsid_event& ev) {
        if (ev.type == CAPSID_EVENT_RESPONSE_BODY) {
            body.append(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
            require_ok(capsid_worker_grant_response_credit(worker, ev.request_id,
                                                           static_cast<uint32_t>(ev.payload.size)),
                       "grant credit");
        }
        return ev.type == CAPSID_EVENT_RESPONSE_END;
    });
    const std::string expected_body = std::string("strict:") + label + "|true";
    require(body == expected_body, std::string(label) + ": body mismatch, got '" + body +
                                       "' expected '" + expected_body + "'");

    require_ok(capsid_worker_shutdown(worker), "shutdown");
    capsid_worker_destroy(worker);
}

} // namespace

int main(int argc, char** argv) {
#if !defined(_WIN32)
    if (argc >= 4 && std::strcmp(argv[1], "--compile-module") == 0) {
        const int probe = run_compile_probe(argv[3]);
        if (probe >= 0) {
            return probe;
        }
    }
#endif
    // Single-binary dispatch: when spawned as a child worker or --compile-module
    // subprocess, immediately enter the worker CLI entrypoint!
    if (capsid_is_worker_cli(argc, argv)) {
        return capsid_worker_cli_main(argc, argv);
    }
    require(argc == 2, "usage: test-embedded-worker-sandbox <capsid-worker>");
    const char* sidecar_worker = argv[1];
    const char* self_exe = argv[0];
#if !defined(_WIN32)
    check_compile_lifetime(self_exe);
#endif

    // 1. Sidecar capsid-worker (source + compiled bytecode w/ borrowed RO source)
    run_strict_worker_roundtrip(sidecar_worker, "sidecar-src", false);
    run_strict_worker_roundtrip(sidecar_worker, "sidecar-bc", true);

    // 2. Single-binary self-spawn (this executable IS the sandboxed worker!)
    run_strict_worker_roundtrip(self_exe, "singlebin-src", false);
    run_strict_worker_roundtrip(self_exe, "singlebin-bc", true);

#if defined(__APPLE__) && !defined(CAPSID_ASAN_BUILD) && !defined(CAPSID_TSAN_BUILD) &&            \
    !defined(CAPSID_SANITIZER_SANDBOX)
    // 3. macOS in-worker phys_footprint memory ceiling enforcement (Stage S2):
    // Configure js_heap_limit = 32 MiB and process_memory_limit = 32 MiB, then
    // progressively dirty 1 MiB Uint8Array pages inside JS so total process
    // phys_footprint (native runtime + JS buffers) crosses 32 MiB BEFORE JS
    // hits js_heap_limit. The worker must terminate itself via _exit(137).
    {
        const std::string oom_js =
            "const keep = [];\n"
            "export default { fetch() {\n"
            "  for (let n = 0; n < 31; ++n) {\n"
            "    const b = new Uint8Array(1024 * 1024);\n"
            "    for (let i = 0; i < b.length; i += 4096) b[i] = (n + i) & 255;\n"
            "    keep.push(b);\n"
            "    let s = 0; for (let k = 0; k < 50000; ++k) s += b[k];\n"
            "  }\n"
            "  return new Response('survived:' + keep.length);\n"
            "} };\n";
        capsid_worker_config cfg;
        capsid_worker_config_init(&cfg);
        cfg.worker_path = sidecar_worker;
        cfg.strict_sandbox = 1u;
        cfg.js_heap_limit = 32ULL * 1024ULL * 1024ULL;
        cfg.process_memory_limit = 32ULL * 1024ULL * 1024ULL;
        capsid_worker* worker = NULL;
        require_ok(capsid_worker_spawn_ex(&cfg, NULL, &worker),
                   "spawn darwin phys_footprint worker");
        require_ok(capsid_worker_load_bundle_named(worker,
                                                   reinterpret_cast<const uint8_t*>(oom_js.data()),
                                                   oom_js.size(), "file:///darwin-oom.js"),
                   "load darwin oom bundle");
        pump_until(worker, [](const capsid_event& ev) { return ev.type == CAPSID_EVENT_READY; });
        require_ok(
            capsid_worker_begin_bodyless_request(worker, 1, "GET", "https://oom.test/", NULL, 0),
            "begin darwin oom request");
        bool saw_exit = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline && !saw_exit) {
            const capsid_result fl = capsid_worker_flush(worker);
            require(fl == CAPSID_OK || fl == CAPSID_WOULD_BLOCK || fl == CAPSID_CLOSED,
                    "flush darwin oom");
            capsid_event ev;
            std::memset(&ev, 0, sizeof(ev));
            ev.struct_size = sizeof(ev);
            const capsid_result rc = capsid_worker_next_event(worker, &ev);
            if (rc == CAPSID_OK) {
                if (ev.type == CAPSID_EVENT_EXIT) {
                    saw_exit = true;
                    break;
                }
                if (ev.type == CAPSID_EVENT_ERROR) {
                    std::string emsg(reinterpret_cast<const char*>(ev.payload.data),
                                     ev.payload.size);
                    require(false,
                            "darwin phys_footprint worker errored instead of exiting: " + emsg);
                }
                require(ev.type != CAPSID_EVENT_RESPONSE_END,
                        "darwin phys_footprint ceiling failed to terminate over-budget worker");
                continue;
            }
            if (rc == CAPSID_CLOSED) {
                saw_exit = true;
                break;
            }
            require(rc == CAPSID_WOULD_BLOCK, "next_event darwin oom");
            capsid_pollfd pfd = {};
            pfd.fd = capsid_worker_fd(worker);
            pfd.events = POLLIN | (fl == CAPSID_WOULD_BLOCK ? POLLOUT : 0);
            (void)capsid::win32::capsid_poll(&pfd, 1, 50);
        }
        capsid_worker_destroy(worker);
        require(saw_exit, "darwin phys_footprint worker did not exit when exceeding memory limit");
    }
#endif

#if defined(_WIN32)
    // 4. Windows in-worker handle-quota enforcement (NEW-P1-2):
    // Verify file_descriptor_limit <= reserve (budget 0) fails capsid:fs
    // readText/stat/list with EMFILE, while default budget (64) succeeds.
    {
        const std::string fs_js =
            "import { fs } from 'capsid:fs';\n"
            "export default { fetch() {\n"
            "  const results = {};\n"
            "  for (const [k, fn] of [\n"
            "    ['read', () => fs.readText('C:/Windows/win.ini').length > 0 ? 'ok' : 'empty'],\n"
            "    ['stat', () => fs.stat('C:/Windows/win.ini').type],\n"
            "    ['list', () => Array.isArray(fs.list('C:/Windows')) ? 'ok' : 'bad'],\n"
            "  ]) {\n"
            "    try { results[k] = fn(); } catch (e) { results[k] = String(e?.message || e); }\n"
            "  }\n"
            "  return new Response(JSON.stringify(results));\n"
            "} };\n";
        const char* fs_module = "capsid:fs";
        capsid_permission_rule read_rule;
        std::memset(&read_rule, 0, sizeof(read_rule));
        read_rule.struct_size = sizeof(read_rule);
        read_rule.action = CAPSID_PERMISSION_ALLOW;
        read_rule.permission = CAPSID_PERMISSION_READ;
        read_rule.resource = "C:/Windows";
        read_rule.rule_id = 1u;

        capsid_capability_policy cap_policy;
        capsid_capability_policy_init(&cap_policy);
        cap_policy.application_identity = "win32-fd-quota";
        cap_policy.allowed_modules = &fs_module;
        cap_policy.allowed_module_count = 1u;
        cap_policy.rules = &read_rule;
        cap_policy.rule_count = 1u;

        auto run_fs_case = [&](uint32_t fd_limit) -> std::string {
            capsid_worker_config cfg;
            capsid_worker_config_init(&cfg);
            capsid_resource_limits limits;
            capsid_resource_limits_init(&limits);
            limits.enabled_fields = CAPSID_RESOURCE_LIMIT_FILE_DESCRIPTORS;
            limits.file_descriptors = fd_limit;
            cfg.worker_path = sidecar_worker;
            cfg.strict_sandbox = 1u;
            cfg.resource_limits = &limits;
            cfg.capability_policy = &cap_policy;
            capsid_worker* worker = NULL;
            require_ok(capsid_worker_spawn_ex(&cfg, NULL, &worker), "spawn win32 fd-quota worker");
            require_ok(capsid_worker_load_bundle_named(
                           worker, reinterpret_cast<const uint8_t*>(fs_js.data()), fs_js.size(),
                           "file:///win32-fd-quota.js"),
                       "load win32 fd-quota bundle");
            pump_until(worker,
                       [](const capsid_event& ev) { return ev.type == CAPSID_EVENT_READY; });
            require_ok(capsid_worker_begin_bodyless_request(worker, 1, "GET", "https://quota.test/",
                                                            NULL, 0),
                       "begin win32 fd-quota request");
            std::string body;
            bool ended = false;
            while (!ended) {
                pump_until(worker, [&](const capsid_event& ev) {
                    if (ev.type == CAPSID_EVENT_RESPONSE_BODY) {
                        body.append(reinterpret_cast<const char*>(ev.payload.data),
                                    ev.payload.size);
                        return false;
                    }
                    if (ev.type == CAPSID_EVENT_RESPONSE_END) {
                        ended = true;
                        return true;
                    }
                    require(ev.type != CAPSID_EVENT_EXIT,
                            "unexpected worker exit during win32 fd-quota test");
                    return false;
                });
            }
            capsid_worker_destroy(worker);
            return body;
        };

        const std::string tight_body = run_fs_case(16u);
        require(tight_body ==
                    "{\"read\":\"filesystem operation failed\",\"stat\":\"filesystem operation "
                    "failed\",\"list\":\"filesystem operation failed\"}",
                "win32 tight fd quota (16) failed to reject capsid:fs ops: " + tight_body);
        const std::string normal_body = run_fs_case(64u);
        require(normal_body.find("\"read\":\"ok\"") != std::string::npos &&
                    normal_body.find("\"stat\":\"file\"") != std::string::npos &&
                    normal_body.find("\"list\":\"ok\"") != std::string::npos,
                "win32 normal fd quota (64) unexpectedly failed capsid:fs ops: " + normal_body);
    }
#endif

    std::cout << "PASS test-embedded-worker-sandbox (sidecar + single-binary strict)" << std::endl;
    return 0;
}
