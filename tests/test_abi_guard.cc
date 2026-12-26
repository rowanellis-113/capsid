// WP-06, spec §10.4: no C++ exception may cross an extern "C" boundary.
//
// A controllable global operator new countdown sweeps every allocation
// observed in a successful spawn for the selected configuration. Request,
// bundle, event and shutdown scenarios also exercise their first failure.
// Each injected allocation failure must yield
// WORKERLET_OUT_OF_MEMORY (or WORKERLET_INTERNAL_ERROR for injected
// non-bad_alloc failures) with a non-empty workerlet_last_error(), never a
// crash, never a leaked child.
//
// Usage: test-abi-guard [worker_path [configuration]]
// A worker path enables spawn sweeps and request scenarios. Without it,
// controlled missing-executable and allocator checks run independently.
#include "workerlet/runtime.h"

#ifdef WORKERLET_TEST_HOST_REHASH
#include "host/worker_executor.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <array>
#include <exception>

#if defined(_WIN32)
#include <windows.h>
#endif

#if defined(__linux__)
#include <errno.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// Keep allocator probe entry points observable under optimization.
// Inlining their malloc/free implementation into callers also makes GCC
// diagnose a false new/free mismatch for the intentional replacements.
#if defined(_MSC_VER)
#define WORKERLET_TEST_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define WORKERLET_TEST_NOINLINE __attribute__((noinline))
#else
#define WORKERLET_TEST_NOINLINE
#endif

namespace {

// Global allocation-failure countdown. g_fail_countdown >= 0 arms it:
// the allocation at which it reaches 0 fails (with bad_alloc, or with a
// runtime_error when g_inject_runtime_error is set).
long g_fail_countdown = -1;
bool g_inject_runtime_error = false;
bool g_runtime_error_raised = false;
bool g_runtime_error_swallowed = false;
long g_allocation_count = 0;
bool g_count_allocations = false;
enum class ConfigurationCase {
    Default,
    EgressEmpty,
    EgressRules,
    CapabilityEmpty,
    PermissionRule,
    CapabilitySnapshot,
    V4Carriage,
    V4Channels,
    SnapshotV4Channels
};
ConfigurationCase g_configuration_case = ConfigurationCase::Default;

} // namespace

WORKERLET_TEST_NOINLINE void* operator new(std::size_t size) {
    if (g_count_allocations)
        ++g_allocation_count;
    if (g_fail_countdown >= 0) {
        if (g_fail_countdown == 0) {
            if (g_inject_runtime_error) {
                // Disarm before constructing: the exception object itself
                // allocates, which would recurse into this allocator.
                g_fail_countdown = -1;
                g_runtime_error_raised = true;
                throw std::runtime_error("injected non-bad_alloc failure");
            }
            throw std::bad_alloc();
        }
        --g_fail_countdown;
    }
    if (void* memory = std::malloc(size ? size : 1)) {
        return memory;
    }
    throw std::bad_alloc();
}

WORKERLET_TEST_NOINLINE void* operator new[](std::size_t size) { return ::operator new(size); }

WORKERLET_TEST_NOINLINE void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    // Own the nothrow variants too: without these definitions the sanitizer
    // runtime provides them, and the later delete → std::free would trip
    // ASan's alloc-dealloc-mismatch (nothrow-new memory freed as malloc).
    try {
        return ::operator new(size);
    } catch (...) {
        if (g_inject_runtime_error && g_runtime_error_raised) {
            g_runtime_error_swallowed = true;
        }
        return nullptr;
    }
}

WORKERLET_TEST_NOINLINE void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return ::operator new(size, std::nothrow);
}

WORKERLET_TEST_NOINLINE void operator delete(void* memory) noexcept { std::free(memory); }

WORKERLET_TEST_NOINLINE void operator delete[](void* memory) noexcept { std::free(memory); }

WORKERLET_TEST_NOINLINE void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

WORKERLET_TEST_NOINLINE void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

WORKERLET_TEST_NOINLINE void operator delete(void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

WORKERLET_TEST_NOINLINE void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

WORKERLET_TEST_NOINLINE void operator delete(void* memory, std::size_t,
                                             const std::nothrow_t&) noexcept {
    std::free(memory);
}

WORKERLET_TEST_NOINLINE void operator delete[](void* memory, std::size_t,
                                               const std::nothrow_t&) noexcept {
    std::free(memory);
}

static long g_checks = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            return 1;                                                                              \
        }                                                                                          \
        ++g_checks;                                                                                \
    } while (0)

#if defined(__linux__)
static bool open_descriptor_count(std::size_t* count) {
    DIR* directory = opendir("/proc/self/fd");
    if (!directory)
        return false;
    std::size_t observed = 0;
    errno = 0;
    while (const dirent* entry = readdir(directory)) {
        if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0)
            ++observed;
    }
    const int read_error = errno;
    const int close_result = closedir(directory);
    if (read_error != 0 || close_result != 0)
        return false;
    *count = observed;
    return true;
}

static bool no_remaining_linux_children() {
    int status = 0;
    errno = 0;
    const pid_t leftover = waitpid(-1, &status, WNOHANG);
    if (leftover == -1 && errno == ECHILD)
        return true;
    // A reaped zombie is a test failure, not a repair followed by success.
    std::fprintf(stderr, "FAIL: child remains after cleanup: pid=%ld errno=%d\n",
                 static_cast<long>(leftover), errno);
    return false;
}
#endif

static workerlet_result configured_spawn(const workerlet_worker_config* config,
                                         workerlet_worker** worker) {
    const bool carriage = g_configuration_case == ConfigurationCase::V4Carriage;
    const bool channels = g_configuration_case == ConfigurationCase::V4Channels ||
                          g_configuration_case == ConfigurationCase::SnapshotV4Channels;
    if (!carriage && !channels)
        return workerlet_worker_spawn_ex(config, NULL, worker);
    workerlet_protocol_options options;
    const workerlet_result initialized = workerlet_protocol_options_init(&options, sizeof(options));
    if (initialized != WORKERLET_OK)
        return initialized;
    options.wire_version = 4;
    if (channels) {
        options.capabilities =
            WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
            WORKERLET_PROTOCOL_CAP_HALF_CLOSE | WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 |
            WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM | WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL |
            WORKERLET_PROTOCOL_CAP_FETCH_UPGRADE | WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME;
    }
    return workerlet_worker_spawn_ex(config, &options, worker);
}

static workerlet_worker_config default_config(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    static const workerlet_egress_policy empty_egress = [] {
        workerlet_egress_policy policy;
        workerlet_egress_policy_init(&policy);
        return policy;
    }();
    static const std::array<workerlet_egress_rule, 2> egress_rules = [] {
        std::array<workerlet_egress_rule, 2> rules{};
        for (auto& rule : rules)
            workerlet_egress_rule_init(&rule);
        rules[0].action = WORKERLET_EGRESS_DENY;
        rules[0].target = "api.example.test";
        rules[0].port_start = rules[0].port_end = 443;
        rules[0].rule_id = 73;
        rules[1].action = WORKERLET_EGRESS_ALLOW;
        rules[1].target = "mirror.example.test";
        rules[1].port_start = rules[1].port_end = 8443;
        rules[1].rule_id = 74;
        return rules;
    }();
    static const workerlet_egress_policy nonempty_egress = [] {
        workerlet_egress_policy policy;
        workerlet_egress_policy_init(&policy);
        policy.rules = egress_rules.data();
        policy.rule_count = static_cast<uint32_t>(egress_rules.size());
        return policy;
    }();
    static const workerlet_capability_policy empty_capability = [] {
        workerlet_capability_policy policy;
        workerlet_capability_policy_init(&policy);
        policy.application_identity = "abi-guard";
        return policy;
    }();
    static const workerlet_permission_rule permission_rule = [] {
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.action = WORKERLET_PERMISSION_DENY;
        rule.permission = WORKERLET_PERMISSION_ENV;
        rule.resource = "WORKERLET_ABI_*";
        rule.rule_id = 23;
        return rule;
    }();
    static const workerlet_capability_policy single_rule_capability = [] {
        workerlet_capability_policy policy = empty_capability;
        policy.rules = &permission_rule;
        policy.rule_count = 1;
        return policy;
    }();
    static const char* const modules[] = {"workerlet:env", "workerlet:system"};
    static const std::array<workerlet_permission_rule, 2> snapshot_rules = [] {
        std::array<workerlet_permission_rule, 2> rules{};
        for (auto& rule : rules)
            workerlet_permission_rule_init(&rule);
        rules[0].action = WORKERLET_PERMISSION_ALLOW;
        rules[0].permission = WORKERLET_PERMISSION_ENV;
        rules[0].resource = "WORKERLET_ABI_*";
        rules[0].rule_id = 23;
        rules[1].action = WORKERLET_PERMISSION_DENY;
        rules[1].permission = WORKERLET_PERMISSION_SYS;
        rules[1].resource = "loadAvg";
        rules[1].rule_id = 24;
        return rules;
    }();
    static const std::array<workerlet_env_entry, 2> snapshot_entries = [] {
        std::array<workerlet_env_entry, 2> entries{};
        for (auto& entry : entries)
            workerlet_env_entry_init(&entry);
        entries[0].name = "WORKERLET_ABI_ONE";
        entries[0].value = "one";
        entries[1].name = "WORKERLET_ABI_TWO";
        entries[1].value = "two";
        return entries;
    }();
    static const workerlet_capability_policy snapshot_capability = [] {
        workerlet_capability_policy policy = empty_capability;
        policy.allowed_modules = modules;
        policy.allowed_module_count = 2;
        policy.rules = snapshot_rules.data();
        policy.rule_count = static_cast<uint32_t>(snapshot_rules.size());
        policy.env_entries = snapshot_entries.data();
        policy.env_entry_count = static_cast<uint32_t>(snapshot_entries.size());
        return policy;
    }();
    switch (g_configuration_case) {
    case ConfigurationCase::EgressEmpty:
        config.egress_policy = &empty_egress;
        break;
    case ConfigurationCase::EgressRules:
        config.egress_policy = &nonempty_egress;
        break;
    case ConfigurationCase::CapabilityEmpty:
        config.capability_policy = &empty_capability;
        break;
    case ConfigurationCase::PermissionRule:
        config.capability_policy = &single_rule_capability;
        break;
    case ConfigurationCase::CapabilitySnapshot:
    case ConfigurationCase::SnapshotV4Channels:
        config.capability_policy = &snapshot_capability;
        break;
    default:
        break;
    }

    return config;
}

static void arm_failure_at(long allocation_index) {
    g_fail_countdown = allocation_index;
    g_inject_runtime_error = false;
}

static void disarm_failures() {
    g_fail_countdown = -1;
    g_inject_runtime_error = false;
}

// Scenario 1 (§10.4): reject the first actual C++ allocation, whether
// platform setup allocates before child creation or the first allocation
// occurs while constructing the worker or its hello frame.
static int scenario_spawn_first_allocation_fails(const char* worker_path) {
    disarm_failures();
    CHECK(workerlet_last_error() == NULL);
    const workerlet_worker_config config = default_config(worker_path);
    arm_failure_at(0);
    workerlet_worker* worker = reinterpret_cast<workerlet_worker*>(1);
    const workerlet_result result = configured_spawn(&config, &worker);
    disarm_failures();
    CHECK(result == WORKERLET_OUT_OF_MEMORY);
    CHECK(worker == NULL);
    const char* detail = workerlet_last_error();
    CHECK(detail != NULL);
    CHECK(detail[0] != '\0');
    // Repeated destroy of an unused pointer is a no-op.
    workerlet_worker_destroy(NULL);
    workerlet_worker_destroy(NULL);
    return 0;
}

// Scenario 2 (§10.4): sweep every allocation site of spawn. Each point
// either fails cleanly (OOM, no worker) or succeeds (worker is destroyed).
static int scenario_spawn_allocation_sweep(const char* worker_path) {
    const workerlet_worker_config config = default_config(worker_path);
    // Measure the successful path, then fail every observed allocation
    // and require the first allocation beyond that path to succeed.
    disarm_failures();
    g_allocation_count = 0;
    g_count_allocations = true;
    workerlet_worker* baseline = NULL;
    const workerlet_result baseline_result = configured_spawn(&config, &baseline);
    g_count_allocations = false;
    const long allocation_sites = g_allocation_count;
    CHECK(baseline_result == WORKERLET_OK);
    CHECK(baseline != NULL);
    workerlet_worker_destroy(baseline);
    CHECK(allocation_sites > 0 && allocation_sites <= 512);
#if defined(_WIN32)
    DWORD baseline_handles = 0;
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &baseline_handles));
#elif defined(__linux__)
    std::size_t baseline_descriptors = 0;
    CHECK(open_descriptor_count(&baseline_descriptors));
    CHECK(no_remaining_linux_children());
#endif
    for (long fail_at = 0; fail_at <= allocation_sites; ++fail_at) {
        arm_failure_at(fail_at);
        workerlet_worker* worker = reinterpret_cast<workerlet_worker*>(1);
        const workerlet_result result = configured_spawn(&config, &worker);
        disarm_failures();
        if (fail_at < allocation_sites) {
            CHECK(result == WORKERLET_OUT_OF_MEMORY);
            CHECK(worker == NULL);
            CHECK(workerlet_last_error() != NULL);
        } else {
            CHECK(result == WORKERLET_OK);
            CHECK(worker != NULL);
            workerlet_worker_destroy(worker);
        }
#if defined(_WIN32)
        DWORD handles = 0;
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &handles));
        if (handles != baseline_handles) {
            std::fprintf(stderr, "allocation %ld leaked handles: before=%lu after=%lu\n", fail_at,
                         baseline_handles, handles);
        }
        CHECK(handles == baseline_handles);
#elif defined(__linux__)
        std::size_t descriptors = 0;
        CHECK(open_descriptor_count(&descriptors));
        if (descriptors != baseline_descriptors) {
            std::fprintf(stderr, "allocation %ld leaked descriptors: before=%zu after=%zu\n",
                         fail_at, baseline_descriptors, descriptors);
        }
        CHECK(descriptors == baseline_descriptors);
        CHECK(no_remaining_linux_children());
#endif
    }
    // Exercise the same measured sites with a non-bad_alloc exception.
    // The nothrow operator may swallow only the injected exception at its
    // own allocation; all other sites must reach the ABI internal-error guard.
    for (long fail_at = 0; fail_at < allocation_sites; ++fail_at) {
        arm_failure_at(fail_at);
        g_inject_runtime_error = true;
        g_runtime_error_raised = false;
        g_runtime_error_swallowed = false;
        workerlet_worker* worker = reinterpret_cast<workerlet_worker*>(1);
        const workerlet_result result = configured_spawn(&config, &worker);
        const bool injected = g_runtime_error_raised;
        const bool swallowed = g_runtime_error_swallowed;
        disarm_failures();
        if (!injected ||
            result != (swallowed ? WORKERLET_OUT_OF_MEMORY : WORKERLET_INTERNAL_ERROR)) {
            std::fprintf(stderr, "internal-error site %ld: injected=%d swallowed=%d result=%d\n",
                         fail_at, injected, swallowed, static_cast<int>(result));
        }
        CHECK(injected);
        CHECK(result == (swallowed ? WORKERLET_OUT_OF_MEMORY : WORKERLET_INTERNAL_ERROR));
        CHECK(worker == NULL);
        CHECK(workerlet_last_error() != NULL && workerlet_last_error()[0] != '\0');
#if defined(_WIN32)
        DWORD handles = 0;
        CHECK(GetProcessHandleCount(GetCurrentProcess(), &handles));
        if (handles != baseline_handles) {
            std::fprintf(stderr, "internal-error site %ld leaked handles: before=%lu after=%lu\n",
                         fail_at, baseline_handles, handles);
        }
        CHECK(handles == baseline_handles);
#elif defined(__linux__)
        std::size_t descriptors = 0;
        CHECK(open_descriptor_count(&descriptors));
        CHECK(descriptors == baseline_descriptors);
        CHECK(no_remaining_linux_children());
#endif
    }
    std::printf("PASS: internal-error allocation sweep (%ld failure points)\n", allocation_sites);
    std::printf("PASS: spawn allocation sweep (%ld failure points + success)\n", allocation_sites);
    return 0;
}

// Scenario 3 (§10.4): non-bad_alloc exceptions become
// WORKERLET_INTERNAL_ERROR with detail, never a crash. Injected on the
// request path: spawn's nothrow worker allocation would swallow the
// exception, so the guarded vector allocation of begin_request is the
// clean injection point.
static int scenario_internal_error_injection(const char* worker_path) {
    disarm_failures();
    // Clear any error slot left by a previous scenario through a guarded
    // call (INVALID_ARGUMENT is a return code, not an exception).
    workerlet_worker* scratch = NULL;
    configured_spawn(NULL, &scratch);
    CHECK(workerlet_last_error() == NULL);
    workerlet_worker* worker = NULL;
    if (worker_path) {
        const workerlet_worker_config spawn_config = default_config(worker_path);
        CHECK(configured_spawn(&spawn_config, &worker) == WORKERLET_OK);
        CHECK(worker != NULL);
        g_fail_countdown = 0;
        g_inject_runtime_error = true;
        const workerlet_result result =
            workerlet_worker_begin_request(worker, 7, "GET", "http://example.test/", NULL, 0);
        disarm_failures();
        CHECK(result == WORKERLET_INTERNAL_ERROR);
        CHECK(workerlet_last_error() != NULL);
        workerlet_worker_destroy(worker);
    } else {
        // An empty executable path guarantees no child can launch. Some
        // Debug libraries allocate metadata before reaching the OS call;
        // require the exact result corresponding to observed injection.
        const workerlet_worker_config config = default_config("");
        g_fail_countdown = 0;
        g_inject_runtime_error = true;
        workerlet_worker* failed_worker = reinterpret_cast<workerlet_worker*>(1);
        const workerlet_result result = configured_spawn(&config, &failed_worker);
        const bool injected = g_fail_countdown < 0;
        disarm_failures();
        CHECK(failed_worker == NULL);
        if (injected) {
            CHECK(result == WORKERLET_INTERNAL_ERROR);
            CHECK(workerlet_last_error() != NULL);
        } else {
            CHECK(result == WORKERLET_CHILD_ERROR);
            CHECK(workerlet_last_error() == NULL);
        }
    }
    return 0;
}

// FlatRequestMap starts with 32 slots and grows on insert 23. Reserving its
// next table is the first allocation in begin_request at that boundary.
static int scenario_request_map_growth_oom(const char* worker_path) {
    workerlet_worker_config config = default_config(worker_path);
    config.max_inflight_requests = 23;
    workerlet_worker* worker = nullptr;
    CHECK(configured_spawn(&config, &worker) == WORKERLET_OK);
    const auto begin = [&](uint64_t id) {
        return workerlet_worker_begin_request(worker, id, "GET", "http://example.test/", nullptr,
                                              0);
    };
    for (uint64_t id = 1; id <= 22; ++id) {
        CHECK(begin(id) == WORKERLET_OK);
    }
    arm_failure_at(0);
    const workerlet_result rejected = begin(23);
    disarm_failures();
    CHECK(rejected == WORKERLET_OUT_OF_MEMORY);
    for (uint64_t id = 1; id <= 22; ++id) {
        CHECK(begin(id) == WORKERLET_INVALID_ARGUMENT); // old key still present
    }
    CHECK(begin(23) == WORKERLET_OK);
    CHECK(begin(24) == WORKERLET_WOULD_BLOCK); // exactly 23 live keys
    CHECK(workerlet_worker_cancel(worker, 1) == WORKERLET_OK);
    CHECK(begin(24) == WORKERLET_OK);
    workerlet_worker_destroy(worker);
    return 0;
}

#ifdef WORKERLET_TEST_HOST_REHASH
static int scenario_executor_inflight_growth_oom() {
    using namespace workerlet::host;
    WorkerExecutor executor; // no worker thread drains the queued IDs
    const auto begin = [](uint64_t id) {
        Command cmd;
        cmd.type = CommandType::kBeginRequest;
        cmd.request_id = id;
        return cmd;
    };
    // The pre-reserved 256 slots hit the 70% growth threshold on ID 180.
    for (uint64_t id = 1; id < 180; ++id) {
        CHECK(executor.submit(begin(id)));
    }
    auto next = begin(180);
    bool rejected = false;
    arm_failure_at(0);
    try {
        executor.submit(std::move(next));
    } catch (const std::bad_alloc&) {
        rejected = true;
    }
    disarm_failures();
    CHECK(rejected);
    CHECK(executor.inflight() == 179 && executor.active_http_requests() == 179);
    CHECK(executor.submit(begin(180)));
    // Erasing each original key must release exactly its own claim.
    for (uint64_t id = 1; id <= 180; ++id) {
        executor.mark_canceled(id);
        CHECK(executor.inflight() == 180 - id && executor.active_http_requests() == 180 - id);
    }
    CHECK(executor.submit(begin(181)) && executor.inflight() == 1);
    return 0;
}
#endif

// Scenario 4 (§10.4): request-path entry points fail cleanly on OOM and
// destroy still reaps the child afterwards.
static int scenario_request_path_oom(const char* worker_path) {
    disarm_failures();
    const workerlet_worker_config config = default_config(worker_path);
    workerlet_worker* worker = NULL;
    CHECK(configured_spawn(&config, &worker) == WORKERLET_OK);
    CHECK(worker != NULL);
    CHECK(workerlet_last_error() == NULL);

    // begin_request: frame encode + payload allocation.
    arm_failure_at(0);
    const workerlet_result begin_result =
        workerlet_worker_begin_request(worker, 1, "GET", "http://example.test/", NULL, 0);
    disarm_failures();
    CHECK(begin_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    // begin_bodyless_request: same guard.
    arm_failure_at(0);
    const workerlet_result bodyless_result =
        workerlet_worker_begin_bodyless_request(worker, 2, "GET", "http://example.test/", NULL, 0);
    disarm_failures();
    CHECK(bodyless_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    // write_request: before the worker grants request-direction credit it
    // returns WOULD_BLOCK without allocating; the chunked allocation path
    // (same queue_chunked) is exercised by the load_bundle case below.
    CHECK(workerlet_worker_begin_request(worker, 3, "POST", "http://example.test/", NULL, 0) ==
          WORKERLET_OK);
    CHECK(workerlet_last_error() == NULL);
    const uint8_t body[] = "hello";
    CHECK(workerlet_worker_write_request(worker, 3, body, sizeof(body) - 1) ==
          WORKERLET_WOULD_BLOCK);
    CHECK(workerlet_last_error() == NULL);

    // end_request / grant_response_credit / cancel /
    // request_memory_metrics: queue_frame allocation.
    arm_failure_at(0);
    const workerlet_result end_result = workerlet_worker_end_request(worker, 3);
    disarm_failures();
    CHECK(end_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    arm_failure_at(0);
    const workerlet_result credit_result = workerlet_worker_grant_response_credit(worker, 3, 4096);
    disarm_failures();
    CHECK(credit_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    arm_failure_at(0);
    const workerlet_result cancel_result = workerlet_worker_cancel(worker, 3);
    disarm_failures();
    CHECK(cancel_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    arm_failure_at(0);
    const workerlet_result metrics_result = workerlet_worker_request_memory_metrics(worker);
    disarm_failures();
    CHECK(metrics_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    // load_bundle: chunked frame batch allocation.
    arm_failure_at(0);
    const workerlet_result bundle_result =
        workerlet_worker_load_bundle(worker, body, sizeof(body) - 1);
    disarm_failures();
    CHECK(bundle_result == WORKERLET_OUT_OF_MEMORY);
    CHECK(workerlet_last_error() != NULL);

    // next_event: parser may allocate while draining worker output; the
    // guard must contain that too.
    arm_failure_at(0);
    workerlet_event event;
    std::memset(&event, 0, sizeof(event));
    event.struct_size = sizeof(event);
    const workerlet_result event_result = workerlet_worker_next_event(worker, &event);
    disarm_failures();
    CHECK(event_result == WORKERLET_OUT_OF_MEMORY || event_result == WORKERLET_WOULD_BLOCK);
    if (event_result == WORKERLET_OUT_OF_MEMORY) {
        CHECK(workerlet_last_error() != NULL);
    }

    // destroy after failures: must reap the child, not leak it.
    workerlet_worker_destroy(worker);
    return 0;
}

// Scenario 5 (§10.4): shutdown OOM still reaps the child inside destroy.
static int scenario_destroy_reaps_after_shutdown_oom(const char* worker_path) {
    disarm_failures();
    const workerlet_worker_config config = default_config(worker_path);
    workerlet_worker* worker = NULL;
    CHECK(configured_spawn(&config, &worker) == WORKERLET_OK);
    CHECK(worker != NULL);
    // Everything inside destroy's graceful path fails to allocate; the
    // unconditional close/TERM/KILL/reap must still happen.
    arm_failure_at(0);
    workerlet_worker_destroy(worker);
    disarm_failures();
    return 0;
}

#if defined(__linux__)
// Scenario 6 (Linux, §10.4): after spawn failures and destroys there are
// no zombie children left for the test process.
static int scenario_no_zombie_children(const char* worker_path) {
    disarm_failures();
    const workerlet_worker_config config = default_config(worker_path ? worker_path : "");
    for (int round = 0; round < 8; ++round) {
        arm_failure_at(static_cast<long>(round));
        workerlet_worker* worker = reinterpret_cast<workerlet_worker*>(1);
        const workerlet_result result = configured_spawn(&config, &worker);
        disarm_failures();
        if (result == WORKERLET_OUT_OF_MEMORY) {
            CHECK(worker == NULL);
        } else if (worker_path) {
            CHECK(result == WORKERLET_OK);
            CHECK(worker != NULL);
            workerlet_worker_destroy(worker);
        } else {
            CHECK(result == WORKERLET_CHILD_ERROR);
            CHECK(worker == NULL);
        }
    }
    workerlet_worker_destroy(NULL);
    CHECK(no_remaining_linux_children());
    return 0;
}
#endif

// Scenario 7: workerlet_result_string covers the new enumerators and unknown
// values; workerlet_last_error semantics on success paths.
static int scenario_result_string_and_error_semantics(const char* worker_path) {
    disarm_failures();
    CHECK(std::strcmp(workerlet_result_string(WORKERLET_OUT_OF_MEMORY), "out of memory") == 0);
    CHECK(std::strcmp(workerlet_result_string(WORKERLET_INTERNAL_ERROR), "internal error") == 0);
    CHECK(std::strcmp(workerlet_result_string(static_cast<workerlet_result>(99)),
                      "unknown result") == 0);
    CHECK(workerlet_last_error() == NULL);

    // A successful guarded call clears the error slot.
    if (worker_path) {
        const workerlet_worker_config config = default_config(worker_path);
        workerlet_worker* worker = NULL;
        CHECK(configured_spawn(&config, &worker) == WORKERLET_OK);
        CHECK(workerlet_last_error() == NULL);
        workerlet_worker_destroy(worker);
        // destroy is not guarded: the slot keeps whatever the last
        // guarded call left (NULL here).
        CHECK(workerlet_last_error() == NULL);
    }

    // An invalid-argument failure is a return code, not an exception; the
    // guard clears the slot, so last_error stays NULL.
    workerlet_worker* null_worker = reinterpret_cast<workerlet_worker*>(1);
    CHECK(configured_spawn(NULL, &null_worker) == WORKERLET_INVALID_ARGUMENT);
    CHECK(workerlet_last_error() == NULL);
    return 0;
}

static int scenario_nothrow_injector_controls() {
    arm_failure_at(0);
    void* memory = ::operator new(8, std::nothrow);
    disarm_failures();
    const bool rejected_single = memory == NULL;
    ::operator delete(memory, std::nothrow);
    CHECK(rejected_single);
    arm_failure_at(0);
    memory = ::operator new[](8, std::nothrow);
    disarm_failures();
    const bool rejected_array = memory == NULL;
    ::operator delete[](memory, std::nothrow);
    CHECK(rejected_array);
    return 0;
}

#if defined(_WIN32)
static HANDLE g_child_lifetime_job = nullptr;

static bool own_child_lifetime() {
    // Keep this handle until process exit so an assertion or terminate
    // failure also closes the private test's complete worker tree.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job)
        return false;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
        CloseHandle(job);
        return false;
    }
    g_child_lifetime_job = job;
    return true;
}

static bool owned_process_count(DWORD* count) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION information = {};
    if (!g_child_lifetime_job ||
        !QueryInformationJobObject(g_child_lifetime_job, JobObjectBasicAccountingInformation,
                                   &information, sizeof(information), nullptr))
        return false;
    *count = information.ActiveProcesses;
    return true;
}

static bool no_remaining_child_processes(bool report = true) {
    // A system snapshot's parent PID can refer to an unrelated older process
    // after PID reuse. The private job tracks this test's complete child tree.
    DWORD count = 0;
    if (!owned_process_count(&count))
        return false;
    if (count != 1 && report)
        std::fprintf(stderr,
                     "private test job still contains %lu processes (expected only the test)\n",
                     count);
    return count == 1;
}

static bool wait_for_child_accounting(DWORD timeout_ms, bool report = true) {
    // Process exit has its own handle wait. Job accounting can publish the
    // resulting removal later; keep its bounded observation separate.
    const ULONGLONG started = GetTickCount64();
    for (;;) {
        DWORD count = 0;
        if (!owned_process_count(&count))
            return false;
        if (count == 1)
            return true;
        if (GetTickCount64() - started >= timeout_ms) {
            if (report)
                std::fprintf(stderr, "private test job still contains %lu processes after %lu ms\n",
                             count, timeout_ms);
            return false;
        }
        Sleep(1);
    }
}

static int scenario_child_lifetime_controls() {
    CHECK(no_remaining_child_processes());
    wchar_t executable[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
    CHECK(length > 0 && length < 32768);
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child = {};
    // Never run the child's main(): this real, suspended child exists only
    // to prove that the cleanup check rejects an actual owned live process.
    CHECK(CreateProcessW(executable, nullptr, nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                         nullptr, &startup, &child));
    BOOL member = FALSE;
    const BOOL membership_checked = IsProcessInJob(child.hProcess, g_child_lifetime_job, &member);
    DWORD count = 0;
    const bool counted = owned_process_count(&count);
    const bool rejected = !no_remaining_child_processes(false);
    const bool bounded_rejected = !wait_for_child_accounting(20, false);
    const BOOL terminated = TerminateProcess(child.hProcess, 0);
    const DWORD waited = terminated ? WaitForSingleObject(child.hProcess, 5000) : WAIT_FAILED;
    DWORD exit_code = STILL_ACTIVE;
    const BOOL exit_checked =
        waited == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &exit_code);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    CHECK(membership_checked && member);
    CHECK(counted && count == 2);
    CHECK(rejected);
    CHECK(bounded_rejected);
    CHECK(terminated && waited == WAIT_OBJECT_0);
    CHECK(exit_checked && exit_code == 0);
    CHECK(wait_for_child_accounting(5000));
    CHECK(no_remaining_child_processes());
    std::printf(
        "PASS: private-job child ownership controls (live child rejected; exited child released)\n");
    return 0;
}
#endif

int main(int argc, char** argv) {
    struct Mode {
        const char* name;
        ConfigurationCase configuration;
    };
    static const Mode modes[] = {{"default", ConfigurationCase::Default},
                                 {"egress-empty", ConfigurationCase::EgressEmpty},
                                 {"egress-rules", ConfigurationCase::EgressRules},
                                 {"capability-empty", ConfigurationCase::CapabilityEmpty},
                                 {"permission-rule", ConfigurationCase::PermissionRule},
                                 {"capability-snapshot", ConfigurationCase::CapabilitySnapshot},
                                 {"v4-carriage", ConfigurationCase::V4Carriage},
                                 {"v4-channels", ConfigurationCase::V4Channels},
                                 {"snapshot-v4-channels", ConfigurationCase::SnapshotV4Channels}};
    if (argc > 3) {
        std::fprintf(stderr, "FAIL: expected [worker_path [configuration]]\n");
        return 1;
    }
    const char* selected = argc > 2 ? argv[2] : "default";
    bool known = false;
    for (const auto& mode : modes) {
        if (std::strcmp(selected, mode.name) != 0)
            continue;
        g_configuration_case = mode.configuration;
        known = true;
        break;
    }
    if (!known) {
        std::fprintf(stderr, "FAIL: unknown allocation configuration: %s\n", selected);
        return 1;
    }
    std::printf("ABI allocation configuration: %s\n", selected);

    std::set_terminate([] {
        std::fprintf(
            stderr,
            "FAIL: allocation injection terminated instead of returning an ABI error (countdown=%ld)\n",
            g_fail_countdown);
        std::fflush(stderr);
        std::_Exit(1);
    });
#if defined(_WIN32)
    CHECK(own_child_lifetime());
#endif

    const char* worker_path = argc > 1 ? argv[1] : NULL;
    int failed = 0;
#if defined(_WIN32)
    failed += scenario_child_lifetime_controls();
#endif
    failed += scenario_nothrow_injector_controls();
    failed += scenario_result_string_and_error_semantics(worker_path);
    if (worker_path) {
        // The complete spawn allocation path includes the real child,
        // worker construction and hello frame. Without an explicit worker
        // path only the controlled missing-executable cases run.
        failed += scenario_spawn_first_allocation_fails(worker_path);
        failed += scenario_internal_error_injection(worker_path);
        failed += scenario_spawn_allocation_sweep(worker_path);
        failed += scenario_request_path_oom(worker_path);
        if (g_configuration_case == ConfigurationCase::Default) {
            failed += scenario_request_map_growth_oom(worker_path);
#ifdef WORKERLET_TEST_HOST_REHASH
            failed += scenario_executor_inflight_growth_oom();
#endif
        }
        failed += scenario_destroy_reaps_after_shutdown_oom(worker_path);
    } else {
        failed += scenario_internal_error_injection(NULL);
    }
#if defined(__linux__)
    failed += scenario_no_zombie_children(worker_path);
    CHECK(no_remaining_linux_children());
#endif
#if defined(_WIN32)
    CHECK(no_remaining_child_processes());
#endif
    if (failed != 0) {
        std::fprintf(stderr, "FAILED: %d scenario(s)\n", failed);
        return 1;
    }
    std::printf("PASS: abi_guard (%ld checks)\n", g_checks);
    return 0;
}
