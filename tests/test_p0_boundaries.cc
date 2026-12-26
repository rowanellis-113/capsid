#include "workerlet/runtime.h"

#include "common/win32_compat.h"

#if defined(__linux__)
#include <fcntl.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace {

void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const char* message) {
    if (!condition) {
        fail(message);
    }
}

void require_result(workerlet_result result, const char* operation) {
    if (result != WORKERLET_OK) {
        fail(std::string(operation) + ": " + workerlet_result_string(result));
    }
}

std::string read_file(const char* path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        fail(std::string("cannot open fixture: ") + path);
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void pump(workerlet_worker* worker) {
    const workerlet_result flush = workerlet_worker_flush(worker);
    if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK && flush != WORKERLET_CLOSED) {
        fail(std::string("flush: ") + workerlet_result_string(flush));
    }
    const int fd = workerlet_worker_fd(worker);
    if (fd >= 0) {
        workerlet_pollfd descriptor = {};
        descriptor.fd = fd;
        descriptor.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&descriptor, 1, 10);
    }
}

bool next_event(workerlet_worker* worker, workerlet_event* event) {
    std::memset(event, 0, sizeof(*event));
    event->struct_size = sizeof(*event);
    const workerlet_result result = workerlet_worker_next_event(worker, event);
    if (result == WORKERLET_OK) {
        return true;
    }
    if (result == WORKERLET_WOULD_BLOCK || result == WORKERLET_CLOSED) {
        return false;
    }
    fail(std::string("next event: ") + workerlet_result_string(result));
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

workerlet_worker* spawn_loaded(const char* worker_path, const std::string& bundle,
                               uint32_t max_header_bytes, uint32_t max_queued_bytes) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.max_header_bytes = max_header_bytes;
    config.max_queued_bytes = max_queued_bytes;
    config.initial_stream_window = 1024;
    config.request_timeout_ms = 2000;

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "spawn");
    require_result(workerlet_worker_load_bundle(
                       worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()),
                   "load bundle");
    wait_ready(worker);
    return worker;
}

void wait_request_error(workerlet_worker* worker, uint64_t request_id) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_REQUEST_CREDIT) {
                continue;
            }
            if (event.type == WORKERLET_EVENT_ERROR && event.request_id == request_id) {
                return;
            }
            if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited instead of returning request error");
            }
        }
    }
    fail("request error timeout");
}

void test_strict_sandbox_fails_closed(const char* worker_path, const std::string& bundle) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "strict spawn");
    require_result(workerlet_worker_load_bundle(
                       worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()),
                   "strict load");

    bool terminal = false;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_READY) {
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#if defined(__APPLE__) && (defined(WORKERLET_ASAN_BUILD) || defined(WORKERLET_TSAN_BUILD) ||       \
                           defined(WORKERLET_SANITIZER_SANDBOX))
                const uint32_t expected_base =
                    WORKERLET_SANDBOX_FEATURE_RLIMITS | WORKERLET_SANDBOX_FEATURE_SEATBELT;
#else
                const uint32_t expected_base = WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE;
#endif
                require((event.flags & expected_base) == expected_base,
                        "strict READY reports all mandatory platform sandbox features");
                terminal = true;
                break;
#else
                fail("strict sandbox silently accepted an unavailable policy");
#endif
            }
            if (event.type == WORKERLET_EVENT_ERROR) {
                const std::string message(reinterpret_cast<const char*>(event.payload.data),
                                          event.payload.size);
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
                fail(std::string("strict platform sandbox failed: ") + message);
#else
                require(message.find("strict sandbox is unavailable") != std::string::npos,
                        "strict sandbox error is explicit");
                terminal = true;
                break;
#endif
            }
        }
        if (terminal) {
            break;
        }
    }
    require(terminal, "strict sandbox produced no terminal startup event");
    workerlet_worker_destroy(worker);
}

void test_bundle_enqueue_is_atomic(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.max_queued_bytes = 512;

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "atomic spawn");
    const std::vector<uint8_t> oversized(1024, 'x');
    require(workerlet_worker_load_bundle(worker, &oversized[0], oversized.size()) ==
                WORKERLET_WOULD_BLOCK,
            "oversized bundle must fail before partial enqueue");

    static const char valid_bundle[] = "export default { fetch() { return new Response('ok'); } };";
    require_result(workerlet_worker_load_bundle(worker,
                                                reinterpret_cast<const uint8_t*>(valid_bundle),
                                                sizeof(valid_bundle) - 1),
                   "load bundle after atomic rejection");
    wait_ready(worker);
    workerlet_worker_destroy(worker);
}

void test_named_bundle_crosses_frame_boundary(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;

    std::string bundle = "export default { fetch() { return new Response('ok'); } };\n/*";
    bundle.append(5u * 1024u * 1024u, 'x');
    bundle.append("*/");

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "named bundle spawn");
    require_result(
        workerlet_worker_load_bundle_named(worker, reinterpret_cast<const uint8_t*>(bundle.data()),
                                           bundle.size(), "https://example.test/application.js"),
        "load named multi-frame bundle");
    wait_ready(worker);
    workerlet_worker_destroy(worker);
}

void test_invalid_config_is_rejected(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;

    workerlet_worker* worker = NULL;
    config.js_heap_limit = static_cast<uint64_t>(std::numeric_limits<int>::max()) + 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "unrepresentable QuickJS heap limit rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.process_memory_limit = config.js_heap_limit - 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "process memory limit below JS heap rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.max_header_bytes = 64u * 1024u + 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "header limit beyond protocol capacity rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.max_queued_bytes = 4u * 1024u * 1024u + 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "queue limit beyond parser capacity rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 2;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "invalid strict sandbox boolean rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.sandbox_required_features = WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "required sandbox features without strict mode rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_required_features = WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "required cgroup feature without path rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_cgroup_path = "relative/cgroup";
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "relative cgroup path rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.sandbox_reserved = 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "nonzero sandbox reserved field rejected");

    workerlet_resource_limits limits;
    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = 1u << 31;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "unknown resource limit field rejected");

    workerlet_resource_limits_init(&limits);
    limits.reserved = 1;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "nonzero resource limit reserved field rejected");

    workerlet_resource_limits_init(&limits);
    limits.struct_size--;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "undersized resource limit descriptor rejected");

    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS;
    limits.file_descriptors = 3;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "file descriptor limit below IPC requirement rejected");

    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX;
    limits.cgroup_cpu_quota_us = 10000;
    limits.cgroup_cpu_period_us = 100000;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "cgroup resource limits without strict cgroup rejected");

    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX;
    limits.cgroup_cpu_quota_us = 0;
    limits.cgroup_cpu_period_us = 100000;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_cgroup_path = "/sys/fs/cgroup/workerlet-invalid";
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "zero cgroup CPU quota rejected before spawn");

    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX;
    limits.cgroup_cpu_quota_us = 10000;
    limits.cgroup_cpu_period_us = 999;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_cgroup_path = "/sys/fs/cgroup/workerlet-invalid";
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "cgroup CPU period below kernel minimum rejected before spawn");

    workerlet_resource_limits_init(&limits);
    limits.enabled_fields = WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT;
    limits.cgroup_cpu_weight = 10001;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_cgroup_path = "/sys/fs/cgroup/workerlet-invalid";
    config.resource_limits = &limits;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "cgroup CPU weight outside kernel range rejected before spawn");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    const std::string oversized_ca_path(4097, 'a');
    config.tls_ca_bundle_path = oversized_ca_path.c_str();
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "oversized TLS CA bundle path rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.max_fetch_request_body_bytes = UINT64_C(9007199254740991) + 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "Fetch request body limit beyond exact JS integer range rejected");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.max_fetch_response_body_bytes = UINT64_C(9007199254740991) + 1;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "Fetch response body limit beyond exact JS integer range rejected");

    workerlet_egress_policy egress_policy;
    workerlet_egress_policy_init(&egress_policy);
    egress_policy.struct_size--;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.egress_policy = &egress_policy;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "undersized egress policy descriptor rejected");

    workerlet_egress_policy_init(&egress_policy);
    egress_policy.rule_count = 1;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.egress_policy = &egress_policy;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "egress policy with missing rules rejected");

    workerlet_egress_rule egress_rule;
    workerlet_egress_rule_init(&egress_rule);
    egress_rule.action = WORKERLET_EGRESS_ALLOW;
    egress_rule.target = "10.1.2.3/8";
    workerlet_egress_policy_init(&egress_policy);
    egress_policy.rules = &egress_rule;
    egress_policy.rule_count = 1;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.egress_policy = &egress_policy;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "non-canonical egress CIDR rejected before spawn");

    const std::string maximum_hostname = std::string(63, 'a') + "." + std::string(63, 'b') + "." +
                                         std::string(63, 'c') + "." + std::string(61, 'd');
    std::vector<workerlet_egress_rule> oversized_rules(256);
    for (size_t index = 0; index < oversized_rules.size(); ++index) {
        workerlet_egress_rule_init(&oversized_rules[index]);
        oversized_rules[index].action = WORKERLET_EGRESS_ALLOW;
        oversized_rules[index].target = maximum_hostname.c_str();
    }
    workerlet_egress_policy_init(&egress_policy);
    egress_policy.rules = &oversized_rules[0];
    egress_policy.rule_count = static_cast<uint32_t>(oversized_rules.size());
    workerlet_worker_config_init(&config);
    config.worker_path = "/workerlet/nonexistent-worker";
    config.egress_policy = &egress_policy;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "oversized HELLO egress policy rejected before spawn");

    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_required_features = WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "required network namespace without descriptor rejected");

#if defined(__linux__)
    const int network_namespace = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    require(network_namespace >= 0, "open current network namespace");
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.sandbox_network_namespace_fd = network_namespace;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "network namespace descriptor without strict mode rejected");
    close(network_namespace);

    const int regular_file = open("/dev/null", O_RDONLY | O_CLOEXEC);
    require(regular_file >= 0, "open non-namespace descriptor");
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 1;
    config.sandbox_network_namespace_fd = regular_file;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_INVALID_ARGUMENT,
            "non-network-namespace descriptor rejected");
    close(regular_file);
#endif
}

void test_inflight_limit(const char* worker_path, const std::string& bundle) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.strict_sandbox = 0;
    config.max_inflight_requests = 1;

    workerlet_worker* worker = NULL;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "inflight spawn");
    require_result(workerlet_worker_load_bundle(
                       worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()),
                   "inflight load");
    wait_ready(worker);
    require_result(
        workerlet_worker_begin_request(worker, 80, "GET", "https://example.test/reuse", NULL, 0),
        "first inflight request");
    require(workerlet_worker_begin_request(worker, 81, "GET", "https://example.test/reuse", NULL,
                                           0) == WORKERLET_WOULD_BLOCK,
            "host enforces max inflight requests atomically");
    require_result(workerlet_worker_cancel(worker, 80), "cancel inflight request");
    require_result(
        workerlet_worker_begin_request(worker, 81, "GET", "https://example.test/reuse", NULL, 0),
        "request admitted after inflight cancellation");
    require_result(workerlet_worker_cancel(worker, 81), "cancel admitted request");
    workerlet_worker_destroy(worker);
}

void test_configured_limits(const char* worker_path, const std::string& bundle) {
    require(bundle.size() + 1024 < 8192, "P0 fixture must fit below the oversized response chunk");
    const uint32_t max_queued_bytes = static_cast<uint32_t>(bundle.size() + 1024);
    workerlet_worker* worker = spawn_loaded(worker_path, bundle, 512, max_queued_bytes);

    std::vector<uint8_t> large_value(600, 'v');
    static const uint8_t name[] = "x-large";
    workerlet_header header = {};
    header.name.data = name;
    header.name.size = sizeof(name) - 1;
    header.value.data = &large_value[0];
    header.value.size = large_value.size();
    require(workerlet_worker_begin_request(worker, 90, "GET", "https://example.test/reuse", &header,
                                           1) == WORKERLET_INVALID_ARGUMENT,
            "host enforces configured request header limit");

    require_result(workerlet_worker_begin_request(worker, 91, "GET",
                                                  "https://example.test/large-header", NULL, 0),
                   "begin large response header");
    require_result(workerlet_worker_end_request(worker, 91), "end large response header");
    wait_request_error(worker, 91);

    require_result(workerlet_worker_begin_request(worker, 92, "GET",
                                                  "https://example.test/large-chunk", NULL, 0),
                   "begin large response chunk");
    require_result(workerlet_worker_end_request(worker, 92), "end large response chunk");
    // Queue-saturation fix: max_queued_bytes is a wire-queue limit, not
    // a per-response size limit. A body larger than the queue segments
    // and must complete, never fail closed (design §2 contract #2).
    bool completed = false;
    size_t bytes_received = 0;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && !completed) {
        pump(worker);
        workerlet_event event;
        while (next_event(worker, &event)) {
            if (event.type == WORKERLET_EVENT_REQUEST_CREDIT) {
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
                bytes_received += event.payload.size;
                require_result(workerlet_worker_grant_response_credit(
                                   worker, 92, static_cast<uint32_t>(event.payload.size)),
                               "grant large-chunk credit");
            } else if (event.type == WORKERLET_EVENT_RESPONSE_END && event.request_id == 92) {
                completed = true;
            } else if (event.type == WORKERLET_EVENT_ERROR && event.request_id == 92) {
                fail("large body failed instead of segmenting");
            } else if (event.type == WORKERLET_EVENT_EXIT) {
                fail("worker exited during large-chunk response");
            }
        }
    }
    require(completed, "large response chunk completed");
    require(bytes_received == 8192, "large response chunk delivered 8192 bytes");
    workerlet_worker_destroy(worker);
}

void test_crash_then_respawn(const char* worker_path, const std::string& bundle) {
    workerlet_worker* worker = spawn_loaded(worker_path, bundle, 64u * 1024u, 4u * 1024u * 1024u);
    require_result(workerlet_worker_terminate(worker), "terminate worker");

    bool exited = false;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK && event.type == WORKERLET_EVENT_EXIT) {
            exited = true;
            break;
        }
        if (result != WORKERLET_OK && result != WORKERLET_WOULD_BLOCK &&
            result != WORKERLET_CLOSED) {
            fail("unexpected crash event result");
        }
        const int fd = workerlet_worker_fd(worker);
        if (fd >= 0) {
            workerlet_pollfd descriptor = {};
            descriptor.fd = fd;
            descriptor.events = POLLIN;
            workerlet::win32::workerlet_poll(&descriptor, 1, 10);
        }
    }
    require(exited, "worker crash must surface as EXIT");
    workerlet_worker_destroy(worker);

    workerlet_worker* replacement =
        spawn_loaded(worker_path, bundle, 64u * 1024u, 4u * 1024u * 1024u);
    workerlet_worker_destroy(replacement);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        fail("expected worker path and fixture path");
    }
    const std::string bundle = read_file(argv[2]);
    test_strict_sandbox_fails_closed(argv[1], bundle);
    test_bundle_enqueue_is_atomic(argv[1]);
    test_named_bundle_crosses_frame_boundary(argv[1]);
    test_invalid_config_is_rejected(argv[1]);
    test_inflight_limit(argv[1], bundle);
    test_configured_limits(argv[1], bundle);
    test_crash_then_respawn(argv[1], bundle);
    return 0;
}
