// Frozen RED suite: the M1D managed host (modes registered as the frozen
// test names). Drives the real deploy pipeline: safe-read, attestation
// selection, policy/secret compilation, staging, worker warm-up with the
// real workerlet-core, active.json persistence, retire and recovery.

#include "ed25519_test_helpers.h"
#include "host/managed_fs.h"
#include "host/managed_host.h"
#include "managed_deploy_fixture.h"
#include "host/managed_admin_backend.h"
#include "host/bytecode_attestation.h"
#include "host/generation_pool.h"
#include "host/secret_snapshot.h"
#include "host/worker_executor.h"
#include "host/quarantine_dispatcher.h"
#include "host/managed_registry.h"
#include "host/structured_log.h"
#include "worker_exit_assertions.h"

#include "workerlet/runtime.h"

#include <openssl/evp.h>

#include <algorithm>
#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <barrier>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

#if defined(__SANITIZE_ADDRESS__)
#define WORKERLET_TEST_ASAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WORKERLET_TEST_ASAN_BUILD 1
#endif
#endif
#if !defined(WORKERLET_TEST_ASAN_BUILD)
#define WORKERLET_TEST_ASAN_BUILD 0
#endif

#include "build_identity.h"

namespace {

void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

void write_file(const std::string& path, const std::string& content) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require(fd >= 0, "cannot create fixture file: " + path);
    require(content.empty() ||
                write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()),
            "cannot write fixture file");
    close(fd);
}

std::string read_file(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY);
    require(fd >= 0, "cannot open file: " + path);
    std::string out;
    char buffer[4096];
    for (;;) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count <= 0) {
            break;
        }
        out.append(buffer, static_cast<std::size_t>(count));
    }
    close(fd);
    return out;
}

bool directory_has_entries(const std::string& path) {
    DIR* directory = opendir(path.c_str());
    require(directory != nullptr, "cannot open directory: " + path);
    bool found = false;
    for (;;) {
        errno = 0;
        dirent* entry = readdir(directory);
        if (entry == nullptr) {
            require(errno == 0, "cannot enumerate directory: " + path);
            break;
        }
        if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0) {
            found = true;
            break;
        }
    }
    closedir(directory);
    return found;
}

bool directory_files_contain(const std::string& path, const std::string& needle) {
    DIR* directory = opendir(path.c_str());
    require(directory != nullptr, "cannot open directory: " + path);
    bool found = false;
    for (;;) {
        errno = 0;
        dirent* entry = readdir(directory);
        if (entry == nullptr) {
            require(errno == 0, "cannot enumerate directory: " + path);
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        const std::string file = path + "/" + entry->d_name;
        struct stat metadata = {};
        require(lstat(file.c_str(), &metadata) == 0, "cannot inspect generation file: " + file);
        if (S_ISREG(metadata.st_mode) && read_file(file).find(needle) != std::string::npos) {
            found = true;
            break;
        }
    }
    closedir(directory);
    return found;
}

std::string run_command(const std::vector<std::string>& argv) {
    std::vector<char*> args;
    for (const std::string& argument : argv) {
        args.push_back(const_cast<char*>(argument.c_str()));
    }
    args.push_back(nullptr);
    int pipes[2];
    require(pipe(pipes) == 0, "cannot create pipe");
    const pid_t pid = fork();
    require(pid >= 0, "cannot fork");
    if (pid == 0) {
        dup2(pipes[1], STDOUT_FILENO);
        dup2(pipes[1], STDERR_FILENO);
        close(pipes[0]);
        close(pipes[1]);
        execv(args[0], args.data());
        _exit(127);
    }
    close(pipes[1]);
    std::string output;
    char buffer[4096];
    for (;;) {
        const ssize_t count = read(pipes[0], buffer, sizeof(buffer));
        if (count <= 0) {
            break;
        }
        output.append(buffer, static_cast<std::size_t>(count));
    }
    close(pipes[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "command failed: " + output);
    return output;
}

struct Fixtures {
    std::string apps_root;
    std::string state_root;
    std::string secret_root;
    workerlet::host::ManagedDir apps_dir;
    workerlet::host::ManagedDir secrets_dir;
    std::string worker_path;
    std::string compiler_tool;
    std::string fixture_source;
    std::string vdir;
};

Fixtures make_fixtures(const char* worker_path, const char* compiler_tool,
                       const char* fixture_source) {
    Fixtures f;
    f.apps_root = "/tmp/workerlet-managed-apps-XXXXXX";
    require(mkdtemp(&f.apps_root[0]) != nullptr, "cannot create apps root");
    f.state_root = "/tmp/workerlet-managed-state-XXXXXX";
    require(mkdtemp(&f.state_root[0]) != nullptr, "cannot create state root");
    f.secret_root = "/tmp/workerlet-managed-secrets-XXXXXX";
    require(mkdtemp(&f.secret_root[0]) != nullptr, "cannot create secret root");
    require(workerlet::host::ManagedDir::open_verified_root(f.apps_root, &f.apps_dir) &&
                workerlet::host::ManagedDir::open_verified_root(f.secret_root, &f.secrets_dir),
            "cannot open fixture roots");
    f.worker_path = worker_path;
    f.compiler_tool = compiler_tool;
    f.fixture_source = fixture_source;
    require(mkdirat(f.apps_dir.posix_fd(), "orders", 0700) == 0, "cannot create app dir");
    f.vdir = f.apps_root + "/orders/v1";
    require(mkdir(f.vdir.c_str(), 0700) == 0, "cannot create version dir");
    return f;
}

const char* kSourceBundle = "export default { fetch: () => new Response('managed-ok') };";

// Managed deployment consumes the authoritative workerlet/app-v4 document.
const char* kMinimalAppConfig =
    R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1}})json";

const char* kSecretAppConfig =
    R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"],"env":{"APP_TOKEN":{"valueFrom":"api-token"}}},"pool":{"workers":1}})json";

const char* kLiteralEnvAppConfig =
    R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"],"env":{"APP_MODE":{"value":"literal-managed"}}},"pool":{"workers":1}})json";

const char* kThreeWorkerAppConfig =
    R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":3}})json";

void create_version(const Fixtures& fixtures, const std::string& version, const std::string& config,
                    const std::string& bundle) {
    const std::string directory = fixtures.apps_root + "/orders/" + version;
    require(mkdir(directory.c_str(), 0700) == 0, "cannot create version directory");
    write_file(directory + "/workerlet.json", config);
    write_file(directory + "/bundle.mjs", bundle);
}

workerlet::host::HostPolicy default_host_policy() {
    workerlet::host::HostPolicy host;
    host.module_allowlist = {"workerlet:env"};
    host.env_patterns = {"APP_*"};
    host.max_workers = 1;
    host.max_requests_per_worker = 10000;
    host.max_worker_memory_bytes = 256U * 1024U * 1024U;
    return host;
}

workerlet::host::ManagedHostOptions make_options(Fixtures& f) {
    workerlet::host::ManagedHostOptions options;
    options.applications_root_dir = &f.apps_dir;
    options.secret_root_template_dir = &f.secrets_dir;
    options.state_root = f.state_root;
    options.application = "orders";
    options.worker_path = f.worker_path;
    options.host_policy = default_host_policy();
    options.runtime_compatibility_id = WORKERLET_BUILD_COMPATIBILITY_ID;
    return options;
}

// PR-10 §9.3: the activation/retire transactions live on the coordinator
// options (ManagedHostOptions prepare/commit/abort), never on the Async
// layer. This harness mirrors main.cc's wiring for tests without a data
// plane: the "route view" is a single observed pool, commit adopts it
// (drain signal on the old generation), retire drains it.

// Fast, deterministic recovery: 20ms initial backoff, no jitter, budget of
// two unexpected exits before quarantine, no stability reset during a test.
workerlet::host::WorkerRecoveryPolicy generation_recovery_policy() {
    workerlet::host::WorkerRecoveryPolicy policy;
    policy.max_events = 2;
    policy.window_ms = 60000;
    policy.backoff_initial_ms = 20;
    policy.backoff_maximum_ms = 1000;
    policy.jitter_basis_points = 0;
    policy.stable_reset_ms = 60000;
    policy.replacements_concurrent_per_app = 1;
    return policy;
}

// The pool's completed-drain callback runs while every executor still
// exists and after its sole reaper published the OS status. Copy results
// there; raw executor pointers must not be read after pool finalization.
struct ManagedPoolObservation {
    struct Started {
        const workerlet::host::WorkerExecutor* executor;
        std::int64_t pid;
    };
    struct Exit {
        std::int64_t pid;
        workerlet::WorkerExitStatus status;
    };

    std::mutex mutex;
    std::vector<Started> started;
    std::vector<Exit> exits;
    std::size_t drain_callbacks = 0;

    void wire(workerlet::host::GenerationPoolOptions* options) {
        options->on_worker_started = [this](const auto* executor) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto pid = executor->process_id();
            require(pid > 0, "started Managed Worker has no OS identity");
            for (const auto& prior : started) {
                require(prior.executor != executor && prior.pid != pid,
                        "Managed start must identify a distinct Worker");
            }
            started.push_back({executor, pid});
        };
        options->on_drain_complete = [this] {
            std::lock_guard<std::mutex> lock(mutex);
            ++drain_callbacks;
            for (const auto& child : started) {
                exits.push_back({child.pid, child.executor->exit_status()});
            }
        };
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(mutex);
        return started.size();
    }

    std::int64_t pid_of(const workerlet::host::WorkerExecutor* executor) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& child : started) {
            if (child.executor == executor)
                return child.pid;
        }
        fail("executor was not observed starting in this Managed pool");
        return -1;
    }

    void require_completed(std::size_t count, std::int64_t killed_pid = -1) {
        std::lock_guard<std::mutex> lock(mutex);
        require(drain_callbacks == 1 && started.size() == count && exits.size() == count,
                "exactly one Managed drain must retain every started Worker's status");
        std::size_t killed = 0;
        for (const auto& child : exits) {
            std::cout << "MANAGED_WORKER_EXIT {\"pid\":" << child.pid << ",\"status\":";
            workerlet_test::print_worker_exit(child.status);
            std::cout << '}' << std::endl;
            if (child.pid == killed_pid) {
                ++killed;
                require(child.status.observed && !child.status.destroy_forced &&
                            child.status.wait_error == 0 && child.status.signal == SIGKILL &&
                            !child.status.clean(),
                        "a killed Managed Worker must retain its actual signal");
            } else {
                require(child.status.clean(),
                        "natural Managed drain must retain actual OS exit zero");
            }
            // This probe runs after pool.wait() joined the sole reaper.
            // ECHILD proves the product already reaped it; a zombie that
            // this test itself reaps must fail, even if its exit was zero.
            int status = 0;
            pid_t waited;
            do {
                waited = waitpid(static_cast<pid_t>(child.pid), &status, WNOHANG);
            } while (waited < 0 && errno == EINTR);
            require(waited == -1 && errno == ECHILD,
                    "Managed product reaper must reclaim every owned child before return");
        }
        require(killed == (killed_pid > 0 ? 1U : 0U), "exact killed Worker identity");
    }
};

struct TransactionHarness {
    std::mutex mutex;
    std::condition_variable condition;
    // Keep observations alive until the active pool has drained.
    std::vector<std::shared_ptr<ManagedPoolObservation>> generations;
    std::shared_ptr<workerlet::host::GenerationPool> active_pool;
    bool activated = false;
    bool retired = false;
};

void wire_admin_transactions(workerlet::host::ManagedHostOptions* options,
                             TransactionHarness* harness,
                             std::function<void(const workerlet::host::DeployOutcome&,
                                                workerlet::host::GenerationPoolOptions&)>
                                 customize = {}) {
    options->prepare_activation =
        [options, harness,
         customize](const std::string& application, const workerlet::host::DeployOutcome& prepared,
                    std::string* error) -> std::unique_ptr<workerlet::host::ActivationPlan> {
        auto plan = std::make_unique<workerlet::host::ActivationPlan>();
        plan->application = application;
        plan->version = prepared.version;
        plan->generation_digest = prepared.generation_digest;
        plan->new_workers = prepared.workers.size();
        workerlet::host::GenerationPoolOptions pool_options;
        pool_options.application_id = application;
        pool_options.version = prepared.version;
        pool_options.generation_digest = prepared.generation_digest;
        pool_options.workers = static_cast<std::uint32_t>(prepared.workers.size());
        pool_options.factory = prepared.generation_factory;
        if (options->ledger)
            pool_options.capacity_lease =
                std::make_shared<workerlet::host::WorkerPoolCapacityLease>(
                    options->ledger, application, prepared.workers.size());
        // Fast deterministic recovery policy: create_adopted rejects a
        // zeroed policy, and this harness mirrors main.cc's wiring.
        pool_options.recovery = generation_recovery_policy();
        auto observation = std::make_shared<ManagedPoolObservation>();
        observation->wire(&pool_options);
        if (customize)
            customize(prepared, pool_options);
        {
            std::lock_guard<std::mutex> lock(harness->mutex);
            harness->generations.push_back(observation);
            plan->old_pool = harness->active_pool;
        }
        std::string pool_error;
        std::shared_ptr<workerlet::host::GenerationPool> pool =
            workerlet::host::GenerationPool::create_adopted(std::move(pool_options),
                                                            prepared.workers, &pool_error);
        if (pool == nullptr) {
            *error = "cannot adopt the warmed pool";
            return nullptr;
        }
        plan->new_pool = pool;
        return plan;
    };
    options->commit_activation = [harness](workerlet::host::ActivationPlan* plan) {
        std::lock_guard<std::mutex> lock(harness->mutex);
        if (plan->old_pool != nullptr) {
            plan->old_pool->request_drain();
        }
        harness->active_pool = plan->new_pool;
        harness->activated = true;
        harness->condition.notify_all();
    };
    options->abort_activation = [](workerlet::host::ActivationPlan* plan) {
        // the never-published pool dies with the plan
        (void)plan;
    };
    options->prepare_retire =
        [harness](const std::string& application,
                  std::string* error) -> std::unique_ptr<workerlet::host::RetirePlan> {
        (void)error;
        auto plan = std::make_unique<workerlet::host::RetirePlan>();
        plan->application = application;
        {
            std::lock_guard<std::mutex> lock(harness->mutex);
            plan->pool = harness->active_pool;
            plan->workers = plan->pool != nullptr ? plan->pool->configured_workers() : 0;
        }
        return plan;
    };
    options->commit_retire = [harness](workerlet::host::RetirePlan* plan) {
        std::lock_guard<std::mutex> lock(harness->mutex);
        if (plan->pool != nullptr) {
            plan->pool->request_drain();
        }
        harness->active_pool.reset();
        harness->retired = true;
        harness->condition.notify_all();
    };
    options->abort_retire = [](workerlet::host::RetirePlan* plan) { (void)plan; };
}

workerlet::host::OperationStatus wait_admin_operation(workerlet::host::AsyncAdminBackend* backend,
                                                      const std::string& operation_id) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20 * kTestWaitScale);
    for (;;) {
        const workerlet::host::OperationStatus status = backend->operation_status(operation_id);
        if (status.state == workerlet::host::OperationState::kActive ||
            status.state == workerlet::host::OperationState::kFailed) {
            return status;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "Admin managed operation did not become terminal");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// Keep the RED suite buildable before HostPolicy grows the exact resource
// sets required by the frozen design. Negative tests require these helpers
// to return true; on the old bool-only policy they therefore fail at runtime
// with a precise diagnostic instead of making the entire test target fail to
// compile. Positive tests call the same helpers opportunistically so they
// continue to represent an explicitly allowed resource after the API grows.
template <typename Policy>
bool set_host_storage_namespaces(Policy* policy, std::vector<std::string> namespaces) {
    if constexpr (requires(Policy& value) { value.storage_namespaces; }) {
        policy->storage_namespaces = std::move(namespaces);
        return true;
    }
    (void)policy;
    (void)namespaces;
    return false;
}

template <typename Policy>
bool set_host_stdio_streams(Policy* policy, std::vector<std::string> streams) {
    if constexpr (requires(Policy& value) { value.stdio_streams; }) {
        policy->stdio_streams = std::move(streams);
        return true;
    }
    (void)policy;
    (void)streams;
    return false;
}

// Recovery of hostile committed state is isolated in a child so the test
// can prove "fail promptly" without letting a blocking FIFO open hang the
// entire CTest process. A clean child exit means managed_recover returned a
// normal Failed result; timeout, signal, exception or successful recovery is
// a RED. The optional address-space ceiling makes the oversized sparse-file
// case deterministic without allowing the old unbounded reader to consume
// the machine's memory.
bool recovery_fails_promptly(workerlet::host::ManagedHostOptions* options,
                             std::chrono::milliseconds timeout, rlim_t address_space_ceiling = 0) {
    const pid_t child = fork();
    require(child >= 0, "cannot fork recovery boundary probe");
    if (child == 0) {
        if (address_space_ceiling != 0) {
            const struct rlimit limit = {address_space_ceiling, address_space_ceiling};
            if (setrlimit(RLIMIT_AS, &limit) != 0) {
                _exit(3);
            }
        }
        try {
            workerlet::host::OperationStatus status;
            const workerlet::host::DeployOutcome recovered =
                workerlet::host::managed_recover(options, &status);
            for (workerlet_worker* worker : recovered.workers) {
                workerlet_worker_destroy(worker);
            }
            _exit(!recovered.ok && status.state == workerlet::host::OperationState::kFailed ? 0
                                                                                            : 1);
        } catch (...) {
            _exit(2);
        }
    }

    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + timeout;
    int child_status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t waited = waitpid(child, &child_status, WNOHANG);
        require(waited >= 0, "cannot wait for recovery boundary probe");
        if (waited == child) {
            return WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(kill(child, SIGKILL) == 0, "cannot terminate blocked recovery boundary probe");
    require(waitpid(child, &child_status, 0) == child,
            "cannot reap blocked recovery boundary probe");
    return false;
}

// Worker request helper (same contract as the other worker tests).
std::string run_request(workerlet_worker* worker) {
    require(workerlet_worker_begin_bodyless_request(
                worker, 1, "GET", "https://example.test/managed", NULL, 0) == WORKERLET_OK,
            "begin bodyless request");
    bool head = false;
    std::string body;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10 * kTestWaitScale);
    for (;;) {
        workerlet_worker_flush(worker);
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                head = true;
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
                body.append(reinterpret_cast<const char*>(event.payload.data), event.payload.size);
                workerlet_worker_grant_response_credit(
                    worker, event.request_id, static_cast<std::uint32_t>(event.payload.size));
                continue;
            }
            if (event.type == WORKERLET_EVENT_RESPONSE_END) {
                require(head, "response end before head");
                return body;
            }
            if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                fail("worker failed during request");
            }
            continue;
        }
        if (result != WORKERLET_WOULD_BLOCK) {
            fail("worker event error");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("request timeout");
        }
        struct pollfd descriptor = {};
        descriptor.fd = workerlet_worker_fd(worker);
        descriptor.events = POLLIN;
        poll(&descriptor, 1, 50);
    }
}

void destroy_workers(const std::vector<workerlet_worker*>& workers) {
    std::set<workerlet_worker*> unique;
    for (workerlet_worker* worker : workers) {
        require(worker != nullptr, "pool contains a null worker");
        require(unique.insert(worker).second, "pool contains a duplicate owning worker pointer");
    }
    for (workerlet_worker* worker : workers) {
        workerlet_worker_destroy(worker);
    }
}

// Polls `predicate` until it holds or the deadline expires; returns whether
// it held. Never sleeps longer than 10ms per poll (same idiom as the
// generation pool suite).
bool wait_for(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

// A zero inflight count is also produced by worker exit. Observe the real
// response through the pool's event sink before accepting completion.
workerlet::host::WorkerExecutor*
generation_round_trip(workerlet::host::GenerationPool& pool, std::uint64_t request_id,
                      const std::string& expected_body = "managed-ok") {
    workerlet::host::WorkerExecutor* worker = pool.pick_worker();
    require(worker != nullptr, "generation round trip: no READY worker to serve the request");
    struct Response {
        std::mutex mutex;
        unsigned heads = 0, ends = 0;
        std::uint16_t status = 0;
        bool failed = false;
        std::string body;
    };
    auto response = std::make_shared<Response>();
    pool.set_event_sink([response, worker, request_id](const auto* executor, auto event) {
        if (executor != worker)
            return;
        std::lock_guard<std::mutex> lock(response->mutex);
        using Type = workerlet::host::WorkerEvent::Type;
        if (event.type == Type::kExit || event.type == Type::kError)
            response->failed = true;
        if (event.request_id != request_id)
            return;
        if (event.type == Type::kResponseHead) {
            ++response->heads;
            response->status = event.status;
        } else if (event.type == Type::kResponseBody) {
            if (response->heads != 1 || response->ends != 0 ||
                response->body.size() + event.body.size() > 4096)
                response->failed = true;
            else
                response->body.append(event.body.begin(), event.body.end());
        } else if (event.type == Type::kResponseEnd) {
            ++response->ends;
            if (response->heads != 1)
                response->failed = true;
        } else if (event.type == Type::kRequestTimeout || event.type == Type::kRequestFailure) {
            response->failed = true;
        }
    });
    workerlet::host::Command begin;
    begin.type = workerlet::host::CommandType::kBeginRequest;
    begin.request_id = request_id;
    begin.method = "GET";
    begin.url = "https://pool.invalid/generation";
    begin.end_request = true; // bodyless fusion: begin + end in one frame
    worker->submit(std::move(begin));
    workerlet::host::Command grant;
    grant.type = workerlet::host::CommandType::kGrantResponseCredit;
    grant.request_id = request_id;
    grant.credit = 4096; // covers the whole response body upfront
    worker->submit(std::move(grant));
    const bool terminal = wait_for(
        [&] {
            std::lock_guard<std::mutex> lock(response->mutex);
            return response->ends != 0 || response->failed;
        },
        std::chrono::seconds(15 * kTestWaitScale));
    pool.set_event_sink({});
    {
        std::lock_guard<std::mutex> lock(response->mutex);
        require(terminal && !response->failed && response->heads == 1 && response->ends == 1 &&
                    response->status == 200 && response->body == expected_body,
                "generation round trip requires its actual complete 200 response and exact body");
    }
    require(
        wait_for([&] { return pool.inflight() == 0; }, std::chrono::seconds(2 * kTestWaitScale)),
        "completed generation response did not release inflight");
    std::cout << "MANAGED_RESPONSE {\"requestId\":" << request_id << ",\"status\":200,\"body\":\""
              << expected_body << "\"}" << std::endl;
    return worker;
}

std::uint64_t percentile_us(std::vector<std::uint64_t> values, std::size_t percentile) {
    require(!values.empty(), "cannot compute a percentile without samples");
    std::sort(values.begin(), values.end());
    const std::size_t index = ((values.size() - 1) * percentile) / 100;
    return values[index];
}

// ---- attestation helpers ----

using TestKey = workerlet::test::Ed25519Keypair;

TestKey test_key() {
    TestKey key;
    const std::vector<std::uint8_t> seed(32, 0);
    std::string error;
    require(workerlet::test::ed25519_derive_keypair(seed, &key, &error),
            error.empty() ? "cannot create key" : error);
    return key;
}

std::vector<std::uint8_t> sign(const TestKey& key, const std::vector<std::uint8_t>& message) {
    std::vector<std::uint8_t> signature;
    std::string error;
    require(workerlet::test::ed25519_sign(key.private_key, message, &signature, &error),
            error.empty() ? "cannot sign" : error);
    return signature;
}

// Compiles kSourceBundle (the exact source in bundle.mjs) and returns
// {bytecode, attestation, signature} with the test key; also writes the
// files into the version dir.
void compile_and_sign(const Fixtures& f, const TestKey& key, std::vector<std::uint8_t>* bytecode,
                      std::string* attestation, std::vector<std::uint8_t>* signature) {
    const std::string out_dir = f.vdir;
    const std::string source_file = out_dir + "/compile-source.mjs";
    write_file(source_file, kSourceBundle);
    const std::string bytecode_out = out_dir + "/bundle.qjsb";
    const std::string attestation_out = out_dir + "/bytecode.json";
    const std::string message_out = out_dir + "/message.bin";
    run_command({
        f.compiler_tool,
        "--source",
        source_file,
        "--source-name",
        ("file://orders/v1/bundle.qjsb"),
        "--application",
        "orders",
        "--version",
        "v1",
        "--key-id",
        "test-key-1",
        "--bytecode-out",
        bytecode_out,
        "--attestation-out",
        attestation_out,
        "--signing-message-out",
        message_out,
    });
    const std::string message = read_file(message_out);
    const std::vector<std::uint8_t> message_bytes(message.begin(), message.end());
    *signature = sign(key, message_bytes);
    write_file(out_dir + "/bytecode.sig", std::string(signature->begin(), signature->end()));
    const std::string bytecode_text = read_file(bytecode_out);
    *bytecode = std::vector<std::uint8_t>(bytecode_text.begin(), bytecode_text.end());
    *attestation = read_file(attestation_out);
}

// Generalized compile+sign: the caller names the version directory and the
// key id, so a rotated or re-keyed deployment can be built in-place with a
// second key (compile_and_sign is the v1/test-key-1 specialization).
void compile_and_sign_version(const Fixtures& f, const std::string& version,
                              const std::string& key_id, const TestKey& key,
                              std::string* attestation, std::vector<std::uint8_t>* signature) {
    const std::string directory = f.apps_root + "/orders/" + version;
    const std::string source_file = directory + "/compile-source.mjs";
    write_file(source_file, kSourceBundle);
    const std::string bytecode_out = directory + "/bundle.qjsb";
    const std::string attestation_out = directory + "/bytecode.json";
    const std::string message_out = directory + "/message.bin";
    run_command({
        f.compiler_tool,
        "--source",
        source_file,
        "--source-name",
        ("file://orders/" + version + "/bundle.qjsb"),
        "--application",
        "orders",
        "--version",
        version,
        "--key-id",
        key_id,
        "--bytecode-out",
        bytecode_out,
        "--attestation-out",
        attestation_out,
        "--signing-message-out",
        message_out,
    });
    const std::string message = read_file(message_out);
    const std::vector<std::uint8_t> message_bytes(message.begin(), message.end());
    *signature = sign(key, message_bytes);
    write_file(directory + "/bytecode.sig", std::string(signature->begin(), signature->end()));
    *attestation = read_file(attestation_out);
}

std::string json_string_field(const std::string& json, const std::string& field) {
    const std::string prefix = "\"" + field + "\":\"";
    const std::string::size_type begin = json.find(prefix);
    require(begin != std::string::npos, "cannot find JSON field: " + field);
    const std::string::size_type value_begin = begin + prefix.size();
    const std::string::size_type end = json.find('"', value_begin);
    require(end != std::string::npos, "unterminated JSON field: " + field);
    return json.substr(value_begin, end - value_begin);
}

// M2 item 7: an optional JSON string field must be distinguished from a
// missing one (fallback reason is only written when a fallback happened).
bool json_has_string_field(const std::string& json, const std::string& field) {
    const std::string needle = "\"" + field + "\":\"";
    return json.find(needle) != std::string::npos;
}

void install_compatibility_mismatch(const Fixtures& fixtures, const TestKey& key,
                                    const std::string& attestation) {
    const std::string wrong_id =
        "sha256:0000000000000000000000000000000000000000000000000000000000000000";
    const std::string old_id = json_string_field(attestation, "compatibilityId");
    const std::string needle = "\"compatibilityId\":\"" + old_id + "\"";
    const std::string::size_type position = attestation.find(needle);
    require(position != std::string::npos, "cannot locate compatibilityId claim");
    std::string tampered = attestation;
    tampered.replace(position, needle.size(), "\"compatibilityId\":\"" + wrong_id + "\"");

    std::vector<std::uint8_t> message;
    const std::string fields[] = {
        "workerlet-bytecode-v1",
        "orders",
        "v1",
        "file://orders/v1/bundle.qjsb",
        json_string_field(attestation, "sourceSha256"),
        json_string_field(attestation, "bytecodeSha256"),
        wrong_id,
        "test-key-1",
    };
    static constexpr char kDomain[] = "workerlet-bytecode-attestation-v1\0";
    message.assign(reinterpret_cast<const std::uint8_t*>(kDomain),
                   reinterpret_cast<const std::uint8_t*>(kDomain) + sizeof(kDomain) - 1);
    for (const std::string& field : fields) {
        const std::uint32_t size = static_cast<std::uint32_t>(field.size());
        message.push_back(static_cast<std::uint8_t>(size >> 24));
        message.push_back(static_cast<std::uint8_t>(size >> 16));
        message.push_back(static_cast<std::uint8_t>(size >> 8));
        message.push_back(static_cast<std::uint8_t>(size));
        message.insert(message.end(), field.begin(), field.end());
    }
    write_file(fixtures.vdir + "/bytecode.json", tampered);
    const std::vector<std::uint8_t> signature = sign(key, message);
    write_file(fixtures.vdir + "/bytecode.sig", std::string(signature.begin(), signature.end()));
}

std::size_t open_directory_handles(const std::string& path) {
    struct stat expected{};
    require(stat(path.c_str(), &expected) == 0 && S_ISDIR(expected.st_mode),
            "stat observed App state directory");
    DIR* descriptors = opendir("/proc/self/fd");
    require(descriptors != nullptr, "open own descriptor inventory");
    std::size_t count = 0;
    while (const auto* entry = readdir(descriptors)) {
        char* end = nullptr;
        const long descriptor = std::strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || descriptor < 0)
            continue;
        struct stat actual{};
        if (fstat(static_cast<int>(descriptor), &actual) == 0 && actual.st_dev == expected.st_dev &&
            actual.st_ino == expected.st_ino)
            ++count;
    }
    require(closedir(descriptors) == 0, "close own descriptor inventory");
    return count;
}

void test_quarantine_ordering(const std::string& mode, Fixtures& fixtures) {
    using namespace workerlet::host;
    const std::string prefix = "host_managed_quarantine_";
    const std::string scenario = mode.substr(prefix.size());
    const bool aborted = scenario == "aborted_generation";
    const bool prepared = scenario == "prepared_generation_commits";
    const bool write_failure = scenario == "persist_failure";
    const bool replay = scenario == "same_generation_reactivation";
    const bool stale = scenario == "stale_generation" || replay;
    const bool retire = scenario == "retire_stale";
    require(stale || retire || aborted || prepared || write_failure ||
                scenario == "pending_shutdown" || scenario == "expired_notifications" ||
                scenario == "stale_handles",
            "known quarantine scenario");
    std::mutex log_mutex;
    std::vector<std::string> log_lines;
    StructuredLog log([&](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        log_lines.push_back(line);
    });
    auto options = make_options(fixtures);
    options.log = &log;
    TransactionHarness harness;
    QuarantineDispatcher dispatcher;
    auto box = std::make_shared<std::weak_ptr<GenerationPool>>();
    std::shared_ptr<QuarantineRequest> request;
    std::atomic<bool> posted{false};
    bool configure_async = write_failure, during_prepare = false, queue_old = false;
    wire_admin_transactions(&options, &harness, [&](const auto& outcome, auto& pool_options) {
        if (!configure_async)
            return;
        request =
            std::make_shared<QuarantineRequest>(&options, outcome.generation_digest, [&, box] {
                std::lock_guard<std::mutex> lock(harness.mutex);
                return harness.active_pool && !box->owner_before(harness.active_pool) &&
                       !harness.active_pool.owner_before(*box);
            });
        pool_options.recovery.max_events = 1;
        pool_options.quarantine_completion =
            std::shared_ptr<const std::atomic<bool>>(request, &request->completed);
        pool_options.on_quarantine = [&, task = request] {
            dispatcher.enqueue(task);
            posted.store(true);
        };
    });
    auto original_prepare = options.prepare_activation;
    std::string active_before;
    const auto active_path = fixtures.state_root + "/apps/orders/active.json";
    const auto exhaust = [&](const std::shared_ptr<GenerationPool>& pool,
                             const std::function<void()>& before_quarantine = {}) {
        {
            auto first = pool->current_worker_snapshot();
            require(first != nullptr, "active worker before first recycle");
            require(pool->recycle_worker(first.get()), "first actual recycle accepted");
            require(wait_for(
                        [&] {
                            return first->exited() && pool->ready_workers() == 1 &&
                                   pool->current_worker() != first.get();
                        },
                        std::chrono::seconds(20 * kTestWaitScale)),
                    "quarantine fixture replacement is READY and original reaped");
        }
        generation_round_trip(*pool, 17002, prepared || aborted ? "managed-v2" : "managed-ok");
        if (before_quarantine)
            before_quarantine();
        auto* second = pool->current_worker();
        require(pool->recycle_worker(second), "second actual recycle exhausts the budget");
        require(wait_for([&] { return posted.load(); }, std::chrono::seconds(10 * kTestWaitScale)),
                "pool queues its durable quarantine request");
        return second;
    };
    options.prepare_activation = [&](const std::string& application, const DeployOutcome& outcome,
                                     std::string* error) {
        auto plan = original_prepare(application, outcome, error);
        require(plan != nullptr, "prepare actual quarantine generation");
        if (configure_async) {
            std::lock_guard<std::mutex> lock(harness.mutex);
            *box = plan->new_pool;
        }
        if (queue_old)
            dispatcher.enqueue(request);
        if (during_prepare) {
            auto* target = exhaust(plan->new_pool);
            const bool exited_pending = wait_for([&] { return target->exited(); },
                                                 std::chrono::milliseconds(500 * kTestWaitScale));
            require(
                !request->completed.load() && !exited_pending && !target->exit_status().observed,
                "App lock holds persistence; quarantine must not shut down its live target yet");
            if (aborted) {
                require(remove(active_path.c_str()) == 0 && mkdir(active_path.c_str(), 0700) == 0,
                        "deny the actual activation rename after prepare");
            }
        }
        return plan;
    };
    write_file(fixtures.vdir + "/bundle.mjs",
               "export default {fetch(){return new Response('managed-ok');}};");
    create_version(fixtures, "v2", kMinimalAppConfig,
                   "export default {fetch(){return new Response('managed-v2');}};");
    OperationStatus status;
    const auto first = managed_deploy(&options, "v1", &status);
    require(first.ok && harness.active_pool, "initial real quarantine fixture deploy");
    auto old_pool = harness.active_pool;
    generation_round_trip(*old_pool, 17001);
    active_before = read_file(active_path);
    bool contract = true;
    if (scenario == "stale_handles") {
        const auto directory = fixtures.state_root + "/apps/orders";
        const auto before = open_directory_handles(directory);
        unsigned guard_calls = 0;
        for (unsigned i = 0; i < 100; ++i) {
            OperationStatus skipped_status;
            const auto skipped =
                managed_quarantine(&options, first.generation_digest, &skipped_status, [&] {
                    ++guard_calls;
                    return false;
                });
            contract = contract && skipped.ok;
        }
        const auto after = open_directory_handles(directory);
        std::cout << "QUARANTINE_DIRECTORY_HANDLES {\"attempts\":100,\"before\":" << before
                  << ",\"after\":" << after << ",\"guardCalls\":" << guard_calls << "}"
                  << std::endl;
        contract = contract && guard_calls == 100 && before == after &&
                   read_file(active_path) == active_before;
    } else if (stale || retire) {
        const std::weak_ptr<GenerationPool> identity = old_pool;
        request =
            std::make_shared<QuarantineRequest>(&options, first.generation_digest, [&, identity] {
                if (!replay && !retire)
                    return true; // isolate the digest guard for a different generation
                std::lock_guard<std::mutex> lock(harness.mutex);
                return harness.active_pool && !identity.owner_before(harness.active_pool) &&
                       !harness.active_pool.owner_before(identity);
            });
        if (retire) {
            auto original_retire = options.prepare_retire;
            options.prepare_retire = [&](const std::string& app, std::string* error) {
                auto plan = original_retire(app, error);
                dispatcher.enqueue(request);
                return plan;
            };
            require(managed_retire(&options, &status).ok,
                    "retire while old quarantine request is queued");
        } else {
            queue_old = true;
            const auto next = managed_deploy(&options, replay ? "v1" : "v2", &status);
            require(next.ok && harness.active_pool != old_pool,
                    "new activation owns a distinct actual pool");
            require((next.generation_digest == first.generation_digest) == replay,
                    "same/different generation fixture identity");
            generation_round_trip(*harness.active_pool, 17003,
                                  replay ? "managed-ok" : "managed-v2");
        }
        require(wait_for([&] { return request->completed.load(); },
                         std::chrono::seconds(10 * kTestWaitScale)),
                "queued old request completes");
        const auto lifecycle = managed_read_lifecycle(&options);
        contract = request->result().ok && lifecycle.ok &&
                   lifecycle.state.phase ==
                       (retire ? ServiceLifecyclePhase::kRetired : ServiceLifecyclePhase::kActive);
    } else if (aborted || prepared) {
        configure_async = during_prepare = true;
        const auto next = managed_deploy(&options, "v2", &status);
        require(next.ok != aborted,
                "prepared quarantine deploy has the expected actual persist result");
        // An aborted candidate must be joinable before this App operation
        // returns, even while its queued management write awaits that lock.
        if (aborted) {
            require(rmdir(active_path.c_str()) == 0, "remove persist-failure directory");
            write_file(active_path, active_before);
            generation_round_trip(*old_pool, 17003);
        }
        require(wait_for([&] { return request->completed.load(); },
                         std::chrono::seconds(10 * kTestWaitScale)),
                "prepared request settles after App lock release");
        const auto lifecycle = managed_read_lifecycle(&options);
        contract = request->result().ok && lifecycle.ok &&
                   lifecycle.state.phase == (aborted ? ServiceLifecyclePhase::kActive
                                                     : ServiceLifecyclePhase::kQuarantined);
        if (prepared) {
            require(
                wait_for(
                    [&] { return harness.active_pool->state() == GenerationPool::State::kDead; },
                    std::chrono::seconds(10 * kTestWaitScale)),
                "durable quarantine itself drains the committed pool");
            const auto recovered = managed_recover(&options, &status);
            contract = contract && recovered.ok && recovered.workers.empty();
        }
    } else if (write_failure) {
        // Fail the real write (EFBIG), while active.json remains readable.
        struct rlimit saved{};
        require(getrlimit(RLIMIT_FSIZE, &saved) == 0, "read file-size limit");
        const auto previous_handler = signal(SIGXFSZ, SIG_IGN);
        struct rlimit limited = saved;
        limited.rlim_cur = 0;
        exhaust(old_pool, [&] {
            require(setrlimit(RLIMIT_FSIZE, &limited) == 0,
                    "bound this test process's actual file writes");
        });
        const bool completed = wait_for([&] { return request->completed.load(); },
                                        std::chrono::seconds(10 * kTestWaitScale));
        require(setrlimit(RLIMIT_FSIZE, &saved) == 0,
                "restore this test process's file-size limit");
        signal(SIGXFSZ, previous_handler);
        require(completed, "failed durable write still completes its barrier");
        const auto outcome = request->result();
        contract = !outcome.ok && outcome.error.find("persist") != std::string::npos &&
                   read_file(active_path) == active_before;
        require(wait_for([&] { return old_pool->state() == GenerationPool::State::kDead; },
                         std::chrono::seconds(10 * kTestWaitScale)),
                "write failure stops in-memory quarantine without fabricating durable success");
        log.flush();
        std::lock_guard<std::mutex> lock(log_mutex);
        contract =
            contract && std::any_of(log_lines.begin(), log_lines.end(), [](const auto& line) {
                return line.find("\"event\":\"quarantine\"") != std::string::npos &&
                       line.find("\"result\":\"fail\"") != std::string::npos;
            });
    } else if (scenario == "pending_shutdown") {
        auto app_lock = std::make_unique<AppOperationLock>("orders");
        request = std::make_shared<QuarantineRequest>(&options, first.generation_digest,
                                                      [] { return true; });
        dispatcher.enqueue(request);
        std::atomic<bool> joined{false};
        std::thread stop([&] {
            dispatcher.stop_and_join();
            joined.store(true);
        });
        require(!request->completed.load(), "App lock keeps the real queued write pending");
        app_lock.reset();
        stop.join();
        contract =
            joined.load() && request->completed.load() && request->result().ok &&
            managed_read_lifecycle(&options).state.phase == ServiceLifecyclePhase::kQuarantined;
    } else {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool entered = false, release = false;
        request = std::make_shared<QuarantineRequest>(&options, first.generation_digest, [&] {
            std::unique_lock<std::mutex> lock(gate_mutex);
            entered = true;
            gate_cv.notify_all();
            gate_cv.wait(lock, [&] { return release; });
            return false;
        });
        dispatcher.enqueue(request);
        {
            std::unique_lock<std::mutex> lock(gate_mutex);
            require(gate_cv.wait_for(lock, std::chrono::seconds(10), [&] { return entered; }),
                    "management worker reaches its controlled pause");
        }
        for (unsigned i = 0; i < 100; ++i) {
            auto expired = std::make_shared<QuarantineRequest>(&options, first.generation_digest,
                                                               [] { return false; });
            const std::weak_ptr<QuarantineRequest> weak = expired;
            dispatcher.enqueue(expired);
            expired.reset();
            contract = contract && weak.expired();
        }
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            release = true;
        }
        gate_cv.notify_all();
        dispatcher.stop_and_join();
        contract = contract && request->completed.load() && read_file(active_path) == active_before;
    }
    if (harness.active_pool)
        harness.active_pool->stop_and_join();
    old_pool->stop_and_join();
    dispatcher.stop_and_join();
    for (const auto& observed : harness.generations)
        observed->require_completed(observed->count());
    require(contract, "scoped durable quarantine contract: " + scenario);
    std::cout << "PASS: scoped durable quarantine " << scenario << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        fail("expected mode, worker path, compiler tool and fixture");
    }
    const std::string mode = argv[1];
    const char* worker_path = argv[2];
    const char* compiler_tool = argv[3];
    const char* fixture_source = argv[4];
    Fixtures fixtures = make_fixtures(worker_path, compiler_tool, fixture_source);
    write_file(fixtures.vdir + "/workerlet.json", kMinimalAppConfig);
    write_file(fixtures.vdir + "/bundle.mjs", kSourceBundle);

    if (mode.rfind("host_managed_quarantine_", 0) == 0) {
        test_quarantine_ordering(mode, fixtures);
        return 0;
    }
    if (mode == "host_managed_prepare_failure_capacity" ||
        mode == "host_managed_misconfigured_activation_capacity") {
        const bool misconfigured = mode == "host_managed_misconfigured_activation_capacity";
        const auto pid_log = fixtures.vdir + "/prepare-owned-pids.log";
        const auto wrapper = fixtures.vdir + "/prepare-real-worker";
        write_file(wrapper, "#!/bin/sh\nprintf '%s\\n' \"$$\" >> '" + pid_log + "'\nexec '" +
                                fixtures.worker_path + "' \"$@\"\n");
        require(chmod(wrapper.c_str(), 0700) == 0,
                "make real Worker PID observation wrapper executable");
        auto options = make_options(fixtures);
        options.worker_path = wrapper;
        workerlet::host::WorkerCapacityLedger ledger(1, 1);
        options.ledger = &ledger;
        bool called = false;
        options.prepare_activation =
            [&](const std::string& app, const auto& prepared,
                std::string* error) -> std::unique_ptr<workerlet::host::ActivationPlan> {
            called = true;
            workerlet::host::GenerationPoolOptions pool_options;
            pool_options.application_id = app;
            pool_options.version = prepared.version;
            pool_options.generation_digest = prepared.generation_digest;
            pool_options.workers = 1;
            pool_options.factory = prepared.generation_factory;
            pool_options.recovery = generation_recovery_policy();
            ManagedPoolObservation observation;
            observation.wire(&pool_options);
            auto pool = workerlet::host::GenerationPool::create_adopted(std::move(pool_options),
                                                                        prepared.workers, error);
            require(pool != nullptr, "adopt real warmed worker before a refused prepare");
            pool->stop_and_join();
            observation.require_completed(1);
            require(ledger.steady_used() == 1,
                    "coordinator still owns the warm reservation until prepare returns");
            *error = "deliberately refused activation";
            return nullptr;
        };
        options.abort_activation = [](auto*) {};
        if (!misconfigured)
            options.commit_activation = [](auto*) {};
        workerlet::host::OperationStatus status;
        require(!workerlet::host::managed_deploy(&options, "v1", &status).ok,
                "failed prepare cannot activate the App");
        require(called != misconfigured,
                "misconfigured transaction must be rejected before prepare");
        require(ledger.steady_used() == 0 && ledger.surge_used() == 0,
                "failed prepare returns its held capacity after actual cleanup");
        if (misconfigured) {
            require(status.error == "activation transaction misconfigured" &&
                        access(pid_log.c_str(), F_OK) == -1 && errno == ENOENT,
                    "missing transaction callback must fail before spawning");
        } else {
            std::istringstream pids(read_file(pid_log));
            std::int64_t pid = -1;
            pids >> pid;
            require(pid > 0, "failed activation really spawned a Worker");
            int child_status = 0;
            pid_t child;
            do {
                child = waitpid(static_cast<pid_t>(pid), &child_status, WNOHANG);
            } while (child < 0 && errno == EINTR);
            require(child == -1 && errno == ECHILD,
                    "failed prepare's Worker was already collected by the product");
        }
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        const auto retried = workerlet::host::managed_deploy(&options, "v1", &status);
        require(retried.ok && retried.workers.empty() && harness.active_pool,
                "retry publishes the fleet and leaves ownership with the active pool");
        generation_round_trip(*harness.active_pool, 18001);
        harness.active_pool->stop_and_join();
        harness.generations.at(0)->require_completed(1);
        require(ledger.steady_used() == 0 && ledger.surge_used() == 0,
                "retry releases capacity after its own actual reap");
        std::cout << "PASS: activation preparation failure releases actual capacity" << std::endl;
        return 0;
    }

    if (mode == "host_managed_deploy_integration") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "source deploy failed: " + outcome.error);
        require(status.state == workerlet::host::OperationState::kActive, "deploy not Active");
        require(outcome.workers.size() == 1, "no warmed worker returned");
        // The warmed worker serves requests.
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "warmed worker did not serve the bundle");
        workerlet_worker_destroy(outcome.workers.at(0));
        // active.json persisted with the generation.
        const std::string active = read_file(fixtures.state_root + "/apps/orders/active.json");
        require(active.find("workerlet-active-v1") != std::string::npos &&
                    active.find("\"generation\"") != std::string::npos,
                "active.json missing generation");
        // Retire: tombstone persisted; recovery then starts no worker.
        workerlet::host::OperationStatus rejected_status;
        const auto rejected = workerlet::host::managed_retire(&options, &rejected_status);
        require(!rejected.ok && rejected_status.state == workerlet::host::OperationState::kFailed &&
                    rejected_status.error == "retire transaction misconfigured" &&
                    read_file(fixtures.state_root + "/apps/orders/active.json") == active,
                "retire without a route owner changed the active generation");
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        workerlet::host::OperationStatus retire_status;
        const workerlet::host::DeployOutcome retired =
            workerlet::host::managed_retire(&options, &retire_status);
        require(retired.ok, "retire failed");
        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok, "recovery failed after retire");
        require(recovered.workers.empty(), "retired recovery returned a worker");
        require(recover_status.state != workerlet::host::OperationState::kActive,
                "retired app must not start a worker");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_queue_config_deploy") {
        // E-1 admission queue fields (pool.queue*, §10.3) ride workerlet/app-v4
        // and must parse, compile and deploy like any other pool field.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1,"queueRequests":8,"queueTimeout":"250ms"}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "queue-config deploy failed: " + outcome.error);
        require(status.state == workerlet::host::OperationState::kActive,
                "queue-config deploy not Active");
        require(outcome.workers.size() == 1, "no warmed worker returned");
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "queue-config worker did not serve the bundle");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_sse_permit_config_deploy") {
        // In app-v2, legacy per-app streaming fields moved to host listeners[].limits;
        // verify retired app-v1 fields are rejected while valid app-v2 deploys cleanly.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"maxStreamingInflightPerWorker":3,"streamIdleTimeoutMs":90000}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome rejected =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : rejected.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!rejected.ok && status.state == workerlet::host::OperationState::kFailed,
                "app-v2 accepted retired request streaming fields");
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"timeout":"15s","maxInflight":16}})json");
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok && status.state == workerlet::host::OperationState::kActive &&
                    outcome.workers.size() == 1,
                "app-v2 request config deploy failed: " + outcome.error);
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "app-v2 worker did not serve the bundle");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_write_timeout_config_deploy") {
        // In app-v2, request.writeTimeoutMs moved to listeners[].limits.writeTimeout;
        // verify retired app-v1 writeTimeoutMs is rejected while app-v2 deploys cleanly.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"writeTimeoutMs":5000}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome rejected =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : rejected.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!rejected.ok && status.state == workerlet::host::OperationState::kFailed,
                "app-v2 accepted retired request.writeTimeoutMs");
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"pool":{"workers":1},"request":{"timeout":"5s"}})json");
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok && status.state == workerlet::host::OperationState::kActive &&
                    outcome.workers.size() == 1,
                "app-v2 timeout deploy failed: " + outcome.error);
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "app-v2 worker did not serve the bundle");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_fixed_pool_deploy_and_recover") {
        write_file(fixtures.vdir + "/workerlet.json", kThreeWorkerAppConfig);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = 3;

        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "fixed 3/3 deploy failed: " + deployed.error);
        require(status.state == workerlet::host::OperationState::kActive,
                "fixed pool deploy did not become Active");
        const std::vector<workerlet_worker*> deployed_workers = deployed.workers;
        require(deployed_workers.size() == 3,
                "fixed 3/3 deploy did not return three READY workers");
        std::set<std::int64_t> deployed_pids;
        for (workerlet_worker* worker : deployed_workers) {
            require(run_request(worker) == "managed-ok",
                    "a deployed pool worker could not serve the bundle");
            require(deployed_pids.insert(workerlet_worker_pid(worker)).second,
                    "fixed pool reused a worker process");
        }
        destroy_workers(deployed_workers);

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok, "fixed 3/3 recovery failed: " + recovered.error);
        require(recover_status.state == workerlet::host::OperationState::kActive,
                "fixed pool recovery did not become Active");
        const std::vector<workerlet_worker*> recovered_workers = recovered.workers;
        require(recovered_workers.size() == 3,
                "fixed 3/3 recovery did not return three READY workers");
        std::set<std::int64_t> recovered_pids;
        for (workerlet_worker* worker : recovered_workers) {
            require(run_request(worker) == "managed-ok",
                    "a recovered pool worker could not serve the bundle");
            require(recovered_pids.insert(workerlet_worker_pid(worker)).second,
                    "recovery reused a worker process inside the pool");
        }
        destroy_workers(recovered_workers);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // PR-09c (§9.3): the deploy outcome carries the generation's §8.3
    // replacement factory + identity; a data-plane pool adopted over the
    // warmed fleet respawns a SIGKILLed worker through that factory (same
    // artifact, same effective config) and serves again. RED gate: the
    // outcome fields do not exist on the PR-09b tree.
    if (mode == "host_managed_generation_factory_replacement") {
        write_file(fixtures.vdir + "/workerlet.json", kThreeWorkerAppConfig);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = 3;

        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "fixed 3/3 deploy failed: " + deployed.error);
        require(status.state == workerlet::host::OperationState::kActive,
                "fixed pool deploy did not become Active");
        const std::vector<workerlet_worker*> deployed_workers = deployed.workers;
        require(deployed_workers.size() == 3,
                "fixed 3/3 deploy did not return three READY workers");
        // PR-09c additive contract: the generation identity travels with
        // the outcome so a data-plane pool can be adopted in place.
        require(static_cast<bool>(deployed.generation_factory),
                "deploy outcome lost the generation replacement factory");
        require(deployed.version == "v1", "deploy outcome lost the generation version");
        require(deployed.generation_digest.rfind("sha256:", 0) == 0 &&
                    deployed.generation_digest.size() == 71,
                "deploy outcome lost the generation digest");

        ManagedPoolObservation observation;
        workerlet::host::GenerationPoolOptions pool_options;
        pool_options.application_id = "orders";
        pool_options.version = deployed.version;
        pool_options.generation_digest = deployed.generation_digest;
        pool_options.workers = static_cast<std::uint32_t>(deployed_workers.size());
        pool_options.factory = deployed.generation_factory;
        pool_options.recovery = generation_recovery_policy();
        observation.wire(&pool_options);
        std::string pool_error;
        std::shared_ptr<workerlet::host::GenerationPool> pool =
            workerlet::host::GenerationPool::create_adopted(std::move(pool_options),
                                                            deployed_workers, &pool_error);
        require(pool != nullptr, "cannot adopt the warmed pool: " + pool_error);
        require(pool->ready_workers() == 3, "adopted pool is not fully READY");

        auto* original = generation_round_trip(*pool, 1001);
        require(!original->exit_status().observed && !original->exit_status().clean(),
                "a live Managed Worker must not report an observed exit");
        std::int64_t killed_pid = -1;

#if defined(__linux__)
        // Kill one worker child: the pool must respawn it through the
        // GENERATION factory (the deploy's own artifact/config) and return
        // to full READY capacity.
        killed_pid = observation.pid_of(original);
        require(kill(static_cast<pid_t>(killed_pid), SIGKILL) == 0,
                "cannot stop the specifically observed Managed Worker");
        require(wait_for(
                    [&] {
                        return original->exited() && observation.count() == 4 &&
                               pool->ready_workers() == 3 && pool->current_worker() != original;
                    },
                    std::chrono::seconds(20 * kTestWaitScale)),
                "replacement through the generation factory did not restore "
                "full READY capacity with a distinct Worker after the original exit");
        require(generation_round_trip(*pool, 1002) != original,
                "the replacement response came from the original Worker");
#endif // __linux__

        pool->stop_and_join();
        observation.require_completed(4, killed_pid);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_admin_generation_replacement_exit_status" ||
        mode == "host_managed_admin_fixed_generation_replacement_exit_status") {
        const bool fixed = mode == "host_managed_admin_fixed_generation_replacement_exit_status";
        const std::size_t count = fixed ? 3 : 1;
        const char* config = fixed ? kThreeWorkerAppConfig : kMinimalAppConfig;
        write_file(fixtures.vdir + "/workerlet.json", config);
        create_version(fixtures, "v2", config,
                       "export default {fetch: () => new Response('managed-v2')};");
        auto options = make_options(fixtures);
        options.host_policy.max_workers = static_cast<std::uint32_t>(count);
        std::vector<workerlet::host::ManagedHostOptions*> applications{&options};
        workerlet::host::ManagedAdminBackend managed(applications);
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        workerlet::host::AsyncAdminBackendOptions async_options;
        async_options.max_pending_operations = 2;
        workerlet::host::AsyncAdminBackend backend(&managed, async_options);
        workerlet::host::OperationStatus submitted;
        const auto first = backend.deploy("orders", "v1", &submitted);
        require(first.ok && wait_admin_operation(&backend, first.operation_id).state ==
                                workerlet::host::OperationState::kActive,
                "initial Admin generation did not activate");
        std::shared_ptr<workerlet::host::GenerationPool> old_pool;
        {
            std::lock_guard<std::mutex> lock(harness.mutex);
            old_pool = harness.active_pool;
        }
        require(old_pool != nullptr && old_pool->ready_workers() == count,
                "initial full Managed fleet");
        generation_round_trip(*old_pool, 8001);
        const auto second = backend.deploy("orders", "v2", &submitted);
        require(second.ok && wait_admin_operation(&backend, second.operation_id).state ==
                                 workerlet::host::OperationState::kActive,
                "replacement Admin generation did not activate");
        std::shared_ptr<workerlet::host::GenerationPool> new_pool;
        {
            std::lock_guard<std::mutex> lock(harness.mutex);
            new_pool = harness.active_pool;
        }
        require(new_pool != nullptr && new_pool != old_pool && new_pool->version() == "v2" &&
                    new_pool->generation_digest() != old_pool->generation_digest(),
                "Admin replacement must publish the distinct new generation");
        require(
            wait_for(
                [&] { return old_pool->state() == workerlet::host::GenerationPool::State::kDead; },
                std::chrono::seconds(10 * kTestWaitScale)),
            "activation commit must itself drain the previous generation");
        std::string error;
        require(old_pool->wait(&error), "join old Managed generation");
        harness.generations.at(0)->require_completed(count);
        generation_round_trip(*new_pool, 8002, "managed-v2");
        const auto retired = backend.retire("orders", &submitted);
        require(retired.ok && wait_admin_operation(&backend, retired.operation_id).state ==
                                  workerlet::host::OperationState::kActive,
                "Admin retire of the replacement did not complete");
        require(
            wait_for(
                [&] { return new_pool->state() == workerlet::host::GenerationPool::State::kDead; },
                std::chrono::seconds(10 * kTestWaitScale)),
            "retire commit must itself drain the replacement generation");
        require(new_pool->wait(&error), "join retired Managed generation");
        require(harness.generations.size() == 2, "exactly two Admin generation preparations");
        harness.generations.at(1)->require_completed(count);
        require(workerlet::host::managed_read_lifecycle(&options).state.phase ==
                    workerlet::host::ServiceLifecyclePhase::kRetired,
                "Admin retire must retain the durable lifecycle tombstone");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_request_cancel_exit_status" ||
        mode == "host_managed_fixed_request_cancel_exit_status" ||
        mode == "host_managed_health_recycle_quarantine_exit_status") {
        const bool recycle = mode == "host_managed_health_recycle_quarantine_exit_status";
        const std::size_t count = mode == "host_managed_request_cancel_exit_status" ? 1 : 3;
        write_file(fixtures.vdir + "/workerlet.json",
                   count == 1 ? kMinimalAppConfig : kThreeWorkerAppConfig);
        write_file(fixtures.vdir + "/bundle.mjs",
                   "export default {fetch(request) {"
                   "if(new URL(request.url).pathname === '/held') {"
                   "console.log('managed-held'); return new Promise(() => {}); }"
                   "return new Response('managed-ok'); }};");
        auto options = make_options(fixtures);
        options.host_policy.max_workers = static_cast<std::uint32_t>(count);
        workerlet::host::OperationStatus status;
        const auto deployed = workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "deploy actual Managed lifecycle fixture: " + deployed.error);
        ManagedPoolObservation observation;
        workerlet::host::GenerationPoolOptions pool_options;
        pool_options.application_id = "orders";
        pool_options.version = deployed.version;
        pool_options.generation_digest = deployed.generation_digest;
        pool_options.workers = static_cast<std::uint32_t>(count);
        pool_options.factory = deployed.generation_factory;
        pool_options.recovery = generation_recovery_policy();
        pool_options.recovery.max_events = 1;
        observation.wire(&pool_options);
        std::atomic<unsigned> quarantines{0};
        std::atomic<bool> persisted{false};
        pool_options.on_quarantine = [&] {
            workerlet::host::OperationStatus quarantine_status;
            persisted = workerlet::host::managed_quarantine(&options, deployed.generation_digest,
                                                            &quarantine_status)
                            .ok;
            ++quarantines;
        };
        std::string error;
        auto pool = workerlet::host::GenerationPool::create_adopted(std::move(pool_options),
                                                                    deployed.workers, &error);
        require(pool != nullptr && observation.count() == count,
                "adopt actual Managed lifecycle fleet: " + error);
        auto* target = generation_round_trip(*pool, 9001);
        require(!target->exit_status().observed && !target->exit_status().clean(),
                "live Managed executor must retain unknown OS exit status");
        if (recycle) {
            require(pool->recycle_worker(target), "first active-health recycle was not recorded");
            require(wait_for(
                        [&] {
                            return target->exited() && observation.count() == count + 1 &&
                                   pool->ready_workers() == count &&
                                   pool->current_worker() != target;
                        },
                        std::chrono::seconds(20 * kTestWaitScale)),
                    "health recycle must replace its exact target and restore the fleet");
            require(target->exit_status().clean(),
                    "health recycle must preserve natural OS exit zero");
            require(generation_round_trip(*pool, 9002) != target,
                    "health replacement must actually serve");
            require(!pool->recycle_worker(target),
                    "stale health target must not charge the budget again");
            require(pool->recycle_worker(pool->current_worker()),
                    "second health recycle must exhaust the budget");
            require(
                wait_for(
                    [&] { return pool->state() == workerlet::host::GenerationPool::State::kDead; },
                    std::chrono::seconds(10 * kTestWaitScale)),
                "quarantine must itself stop the full Managed fleet");
            require(pool->wait(&error), "join quarantined Managed fleet");
            require(quarantines == 1 && persisted, "one durable Managed quarantine callback");
            const auto lifecycle = workerlet::host::managed_read_lifecycle(&options);
            require(lifecycle.ok &&
                        lifecycle.state.phase ==
                            workerlet::host::ServiceLifecyclePhase::kQuarantined &&
                        lifecycle.state.document.has_value() &&
                        lifecycle.state.document->generation == deployed.generation_digest,
                    "quarantine must retain the actual generation tombstone");
            observation.require_completed(count + 1);
            pool->stop_and_join();
            require(observation.count() == count + 1 && quarantines == 1,
                    "completed quarantine must not spawn or notify again");
        } else {
            auto entered = std::make_shared<std::atomic<bool>>(false);
            pool->set_event_sink([entered, target](const auto* executor, auto event) {
                if (executor == target && event.type == workerlet::host::WorkerEvent::Type::kLog &&
                    event.text.find("managed-held") != std::string::npos)
                    *entered = true;
            });
            workerlet::host::Command begin;
            begin.type = workerlet::host::CommandType::kBeginRequest;
            begin.request_id = 9003;
            begin.method = "GET";
            begin.url = "https://pool.invalid/held";
            begin.end_request = true;
            target->submit(std::move(begin));
            require(
                wait_for([&] { return entered->load(); }, std::chrono::seconds(5 * kTestWaitScale)),
                "held request must actually enter the Worker before cancel");
            require(target->inflight() == 1 && !target->exit_status().observed,
                    "cancel starts with one live, actually dispatched request");
            target->mark_canceled(9003);
            workerlet::host::Command cancel;
            cancel.type = workerlet::host::CommandType::kCancel;
            cancel.request_id = 9003;
            target->submit(std::move(cancel));
            require(wait_for([&] { return target->inflight() == 0; },
                             std::chrono::seconds(5 * kTestWaitScale)),
                    "canceled Module Worker request must release inflight via Path B1 terminal");
            require(generation_round_trip(*pool, 9004) == target,
                    "the same actual Worker must serve after request cancellation");
            require(
                pool->inflight() == 0 && pool->ready_workers() == count &&
                    observation.count() == count && !target->exit_status().observed &&
                    quarantines == 0,
                "request cancellation must not impersonate process exit, replacement or quarantine");
            pool->stop_and_join();
            observation.require_completed(count);
        }
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // Manual Release benchmark probe, intentionally not registered in
    // CTest. This isolates managed-pool + Runtime IPC scaling before the
    // later HTTP/shard router exists. It is not the final end-to-end Host
    // benchmark and must never be reported as one.
    if (mode == "host_managed_pool_benchmark_probe") {
        const char* worker_count_env = std::getenv("WORKERLET_POOL_BENCH_WORKERS");
        const char* duration_env = std::getenv("WORKERLET_POOL_BENCH_SECONDS");
        require(worker_count_env != nullptr && duration_env != nullptr,
                "benchmark requires WORKERLET_POOL_BENCH_WORKERS and "
                "WORKERLET_POOL_BENCH_SECONDS");
        const unsigned long parsed_workers = std::strtoul(worker_count_env, nullptr, 10);
        const unsigned long parsed_seconds = std::strtoul(duration_env, nullptr, 10);
        require(parsed_workers > 0 && parsed_workers <= 64 && parsed_seconds > 0 &&
                    parsed_seconds <= 300,
                "benchmark worker count or duration is out of range");
        const std::uint32_t worker_count = static_cast<std::uint32_t>(parsed_workers);
        const std::string config = "{\"apiVersion\":\"workerlet/app-v4\",\"entry\":\"bundle.mjs\","
                                   "\"permissions\":{\"modules\":[\"workerlet:env\"]},\"pool\":"
                                   "{\"workers\":" +
                                   std::to_string(worker_count) + "}}";
        write_file(fixtures.vdir + "/workerlet.json", config);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = worker_count;
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "benchmark pool deploy failed: " + deployed.error);
        const std::vector<workerlet_worker*> workers = deployed.workers;
        require(workers.size() == worker_count,
                "benchmark did not receive the requested pool size");

        // Warm every code path once before opening the measured barrier.
        for (workerlet_worker* worker : workers) {
            require(run_request(worker) == "managed-ok", "benchmark warm-up request failed");
        }
        std::barrier start(static_cast<std::ptrdiff_t>(workers.size() + 1));
        std::atomic<bool> stop{false};
        std::vector<std::vector<std::uint64_t>> latencies(workers.size());
        std::vector<std::thread> threads;
        threads.reserve(workers.size());
        for (std::size_t index = 0; index < workers.size(); ++index) {
            threads.emplace_back([&, index]() {
                start.arrive_and_wait();
                while (!stop.load(std::memory_order_relaxed)) {
                    const auto began = std::chrono::steady_clock::now();
                    require(run_request(workers[index]) == "managed-ok",
                            "benchmark measured request failed");
                    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - began);
                    latencies[index].push_back(static_cast<std::uint64_t>(elapsed.count()));
                }
            });
        }
        start.arrive_and_wait();
        const auto measured_start = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::seconds(parsed_seconds));
        stop.store(true, std::memory_order_relaxed);
        for (std::thread& thread : threads) {
            thread.join();
        }
        const double elapsed_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - measured_start)
                .count();
        std::vector<std::uint64_t> all_latencies;
        std::vector<std::int64_t> pids;
        for (std::size_t index = 0; index < workers.size(); ++index) {
            all_latencies.insert(all_latencies.end(), latencies[index].begin(),
                                 latencies[index].end());
            pids.push_back(workerlet_worker_pid(workers[index]));
        }
        require(!all_latencies.empty(), "benchmark completed no requests");
        std::cout << "{\"kind\":\"managed-pool-ipc-probe\",\"workers\":" << worker_count
                  << ",\"duration_s\":" << elapsed_seconds
                  << ",\"completed\":" << all_latencies.size()
                  << ",\"qps\":" << static_cast<double>(all_latencies.size()) / elapsed_seconds
                  << ",\"p50_us\":" << percentile_us(all_latencies, 50)
                  << ",\"p95_us\":" << percentile_us(all_latencies, 95)
                  << ",\"p99_us\":" << percentile_us(all_latencies, 99) << ",\"pids\":[";
        for (std::size_t index = 0; index < pids.size(); ++index) {
            if (index != 0) {
                std::cout << ',';
            }
            std::cout << pids[index];
        }
        std::cout << "]}" << std::endl;
        destroy_workers(workers);
        return 0;
    }

    if (mode == "host_managed_fixed_pool_warm_failure_is_atomic") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = 3;
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1, "cannot establish the old active worker");
        const std::string active_before =
            read_file(fixtures.state_root + "/apps/orders/active.json");

        create_version(fixtures, "v2", kThreeWorkerAppConfig, kSourceBundle);
        const std::string wrapper = fixtures.apps_root + "/fail-third-worker.sh";
        const std::string slots = fixtures.apps_root + "/worker-slots";
        require(mkdir(slots.c_str(), 0700) == 0, "cannot create worker wrapper state");
        const std::string pid_log = slots + "/pids";
        std::ostringstream script;
        script << "#!/bin/sh\n"
               << "if mkdir '" << slots << "/one' 2>/dev/null; then\n"
               << "  printf '%s\\n' \"$$\" >> '" << pid_log << "'\n"
               << "  exec '" << fixtures.worker_path << "' \"$@\"\n"
               << "elif mkdir '" << slots << "/two' 2>/dev/null; then\n"
               << "  printf '%s\\n' \"$$\" >> '" << pid_log << "'\n"
               << "  exec '" << fixtures.worker_path << "' \"$@\"\n"
               << "else\n"
               << "  printf '%s\\n' \"$$\" >> '" << pid_log << "'\n"
               << "  exit 42\n"
               << "fi\n";
        write_file(wrapper, script.str());
        require(chmod(wrapper.c_str(), 0700) == 0, "cannot make worker failure wrapper executable");
        options.worker_path = wrapper;

        workerlet::host::OperationStatus failed_status;
        const workerlet::host::DeployOutcome failed =
            workerlet::test::deploy_for_test(options, "v2", &failed_status);
        require(!failed.ok && failed_status.state == workerlet::host::OperationState::kFailed,
                "pool activated after one worker failed to warm");
        require(failed.workers.empty(), "failed pool returned partially warmed workers");
        require(read_file(fixtures.state_root + "/apps/orders/active.json") == active_before,
                "failed pool warm changed the old active generation");
        require(run_request(first.workers.at(0)) == "managed-ok",
                "failed replacement damaged the old active worker");

        std::istringstream pids(read_file(pid_log));
        std::int64_t pid = 0;
        std::size_t pid_count = 0;
        while (pids >> pid) {
            ++pid_count;
            errno = 0;
            require(kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH,
                    "failed pool leaked a worker process");
        }
        require(pid_count == 3, "failure probe did not reach the third worker warm-up");
        workerlet_worker_destroy(first.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_admin_fixed_pool_handoff") {
        write_file(fixtures.vdir + "/workerlet.json", kThreeWorkerAppConfig);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = 3;
        std::vector<workerlet::host::ManagedHostOptions*> applications = {
            &options,
        };
        workerlet::host::ManagedAdminBackend managed(applications);
        // §9.3: the ownership handoff runs INSIDE the coordinator's
        // transaction (prepare/commit/abort on the options), not on the
        // Async layer. The harness observes the committed pool.
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);

        workerlet::host::AsyncAdminBackendOptions async_options;
        async_options.max_pending_operations = 2;
        workerlet::host::AsyncAdminBackend backend(&managed, async_options);

        workerlet::host::OperationStatus submitted;
        const workerlet::host::DeployOutcome deployment =
            backend.deploy("orders", "v1", &submitted);
        require(deployment.ok, "fixed pool Admin deploy was not accepted");
        const workerlet::host::OperationStatus active =
            wait_admin_operation(&backend, deployment.operation_id);
        require(active.state == workerlet::host::OperationState::kActive,
                "fixed pool Admin deploy did not activate");
        std::shared_ptr<workerlet::host::GenerationPool> committed;
        {
            std::unique_lock<std::mutex> lock(harness.mutex);
            require(harness.condition.wait_for(lock, std::chrono::seconds(2 * kTestWaitScale),
                                               [&]() { return harness.activated; }),
                    "Admin deploy did not commit the whole pool");
            committed = harness.active_pool;
        }
        require(committed != nullptr, "Admin deploy committed no pool");
        require(committed->configured_workers() == 3 && committed->ready_workers() == 3 &&
                    committed->state() == workerlet::host::GenerationPool::State::kActive,
                "committed pool is not a live 3-worker fleet");
        require(committed->application_id() == "orders" && committed->version() == "v1",
                "committed pool lost the generation identity");

        workerlet::host::OperationStatus retire_submitted;
        const workerlet::host::DeployOutcome retired = backend.retire("orders", &retire_submitted);
        require(retired.ok, "fixed pool Admin retire was not accepted");
        const workerlet::host::OperationStatus retired_status =
            wait_admin_operation(&backend, retired.operation_id);
        require(retired_status.state == workerlet::host::OperationState::kActive,
                "fixed pool Admin retire did not settle");
        {
            std::unique_lock<std::mutex> lock(harness.mutex);
            require(harness.condition.wait_for(lock, std::chrono::seconds(2 * kTestWaitScale),
                                               [&]() { return harness.retired; }),
                    "Admin retire did not run the retire transaction");
        }
        std::string drain_error;
        require(committed->wait(&drain_error), "Admin retire did not drain the full pool");
        require(committed->state() == workerlet::host::GenerationPool::State::kDead,
                "retired pool did not reach kDead");
        harness.generations.at(0)->require_completed(3);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_admin_worker_lifecycle") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        std::vector<workerlet::host::ManagedHostOptions*> applications = {
            &options,
        };
        workerlet::host::ManagedAdminBackend managed(applications);
        // §9.3: the single-worker lifecycle is the same transaction — the
        // pool is a one-worker fleet, commit adopts it, retire drains it.
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);

        workerlet::host::AsyncAdminBackendOptions async_options;
        async_options.max_pending_operations = 2;
        workerlet::host::AsyncAdminBackend backend(&managed, async_options);

        workerlet::host::OperationStatus submitted;
        const workerlet::host::DeployOutcome deployed = backend.deploy("orders", "v1", &submitted);
        require(deployed.ok, "Admin-managed real worker deploy was not accepted");
        const workerlet::host::OperationStatus active =
            wait_admin_operation(&backend, deployed.operation_id);
        require(active.state == workerlet::host::OperationState::kActive,
                "Admin-managed real worker deploy did not activate");
        std::shared_ptr<workerlet::host::GenerationPool> committed;
        {
            std::unique_lock<std::mutex> lock(harness.mutex);
            require(harness.condition.wait_for(lock, std::chrono::seconds(2 * kTestWaitScale),
                                               [&]() { return harness.activated; }),
                    "active Admin worker was discarded instead of adopted");
            committed = harness.active_pool;
        }
        require(committed != nullptr && committed->configured_workers() == 1 &&
                    committed->ready_workers() == 1 &&
                    committed->state() == workerlet::host::GenerationPool::State::kActive,
                "Admin-owned active worker is not a live one-worker fleet");

        workerlet::host::OperationStatus retire_submitted;
        const workerlet::host::DeployOutcome retired = backend.retire("orders", &retire_submitted);
        require(retired.ok, "Admin-managed retire was not accepted");
        const workerlet::host::OperationStatus retired_status =
            wait_admin_operation(&backend, retired.operation_id);
        require(retired_status.state == workerlet::host::OperationState::kActive,
                "Admin-managed retire did not complete");
        {
            std::unique_lock<std::mutex> lock(harness.mutex);
            require(harness.condition.wait_for(lock, std::chrono::seconds(2 * kTestWaitScale),
                                               [&]() { return harness.retired; }),
                    "retire did not run the retire transaction");
        }
        std::string drain_error;
        require(committed->wait(&drain_error), "retire did not drain the active Admin worker");
        require(committed->state() == workerlet::host::GenerationPool::State::kDead,
                "retired Admin worker did not reach kDead");
        harness.generations.at(0)->require_completed(1);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    // A deployment needs an owner before it can warm or persist a generation.
    if (mode == "host_managed_admin_requires_activation_transaction") {
        write_file(fixtures.vdir + "/workerlet.json", kThreeWorkerAppConfig);
        const std::string pid_log = fixtures.vdir + "/deploy-pids.log";
        std::ostringstream wrapper;
        wrapper << "#!/bin/sh\n"
                << "printf '%s\\n' \"$$\" >> '" << pid_log << "'\n"
                << "exec '" << fixtures.worker_path << "' \"$@\"\n";
        const std::string wrapper_path = fixtures.vdir + "/deploy-worker";
        write_file(wrapper_path, wrapper.str());
        require(chmod(wrapper_path.c_str(), 0700) == 0, "cannot make worker wrapper executable");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_workers = 3;
        options.worker_path = wrapper_path;
        std::vector<workerlet::host::ManagedHostOptions*> applications = {
            &options,
        };
        workerlet::host::ManagedAdminBackend managed(applications);
        workerlet::host::AsyncAdminBackendOptions async_options;
        workerlet::host::AsyncAdminBackend backend(&managed, async_options);
        workerlet::host::OperationStatus submitted;
        const workerlet::host::DeployOutcome deployment =
            backend.deploy("orders", "v1", &submitted);
        require(deployment.ok, "async deploy was not queued");
        const workerlet::host::OperationStatus terminal =
            wait_admin_operation(&backend, deployment.operation_id);
        require(terminal.state == workerlet::host::OperationState::kFailed,
                "deployment without activation callbacks succeeded");
        require(access(pid_log.c_str(), F_OK) == -1 && errno == ENOENT,
                "deployment spawned a worker before validating its activation callbacks");
        require(access((fixtures.state_root + "/apps/orders/active.json").c_str(), F_OK) == -1 &&
                    errno == ENOENT,
                "deployment persisted active state without an activation owner");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_trusted_bytecode") {
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "trusted bytecode deploy failed: " + outcome.error);
        require(outcome.workers.size() == 1, "no worker for trusted bytecode");
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "trusted bytecode worker did not serve");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_compatibility_fallback") {
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        // Tamper the compatibilityId claim and re-sign: provenance-valid
        // but compatibility-mismatched -> source fallback.
        const std::string wrong_id =
            "sha256:0000000000000000000000000000000000000000000000000000000000000000";
        const std::string::size_type pos = attestation.find("\"compatibilityId\":\"");
        require(pos != std::string::npos, "cannot find compatibilityId");
        const std::string::size_type end =
            attestation.find('"', pos + std::strlen("\"compatibilityId\":\""));
        require(end != std::string::npos, "cannot find compatibilityId end");
        const std::string tampered =
            attestation.substr(0, pos + std::strlen("\"compatibilityId\":\"")) + wrong_id +
            attestation.substr(end);
        // The signing message must match the tampered attestation's
        // claims exactly: the real digests (unchanged by the tamper) and
        // the wrong compatibility id.
        std::string source_digest;
        std::string bytecode_digest;
        {
            const std::string::size_type source_pos = attestation.find("\"sourceSha256\":\"");
            const std::string::size_type source_end =
                attestation.find('"', source_pos + std::strlen("\"sourceSha256\":\""));
            source_digest =
                attestation.substr(source_pos + std::strlen("\"sourceSha256\":\""),
                                   source_end - source_pos - std::strlen("\"sourceSha256\":\""));
            const std::string::size_type bytecode_pos = attestation.find("\"bytecodeSha256\":\"");
            const std::string::size_type bytecode_end =
                attestation.find('"', bytecode_pos + std::strlen("\"bytecodeSha256\":\""));
            bytecode_digest = attestation.substr(
                bytecode_pos + std::strlen("\"bytecodeSha256\":\""),
                bytecode_end - bytecode_pos - std::strlen("\"bytecodeSha256\":\""));
        }
        std::vector<std::uint8_t> message;
        const std::string fields[] = {
            "workerlet-bytecode-v1", "orders",        "v1",     "file://orders/v1/bundle.qjsb",
            source_digest,           bytecode_digest, wrong_id, "test-key-1",
        };
        static constexpr char kDomain[] = "workerlet-bytecode-attestation-v1\0";
        message.assign(reinterpret_cast<const std::uint8_t*>(kDomain),
                       reinterpret_cast<const std::uint8_t*>(kDomain) + sizeof(kDomain) - 1);
        for (const std::string& field : fields) {
            const std::uint32_t size = static_cast<std::uint32_t>(field.size());
            message.push_back(static_cast<std::uint8_t>(size >> 24));
            message.push_back(static_cast<std::uint8_t>(size >> 16));
            message.push_back(static_cast<std::uint8_t>(size >> 8));
            message.push_back(static_cast<std::uint8_t>(size));
            message.insert(message.end(), field.begin(), field.end());
        }
        write_file(fixtures.vdir + "/bytecode.json", tampered);
        const std::vector<std::uint8_t> re_signed = sign(key, message);
        write_file(fixtures.vdir + "/bytecode.sig",
                   std::string(re_signed.begin(), re_signed.end()));
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "compatibility fallback deploy failed: " + outcome.error);
        require(outcome.workers.size() == 1, "no worker for fallback");
        require(run_request(outcome.workers.at(0)) == "managed-ok",
                "fallback worker did not serve source");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_fallback_identity_retains_attestation") {
        // A provenance-valid compatibility fallback still carries verified
        // attestation metadata. It must not collapse to the same generation
        // identity as an otherwise identical source-only deployment.
        Fixtures source_only = make_fixtures(worker_path, compiler_tool, fixture_source);
        write_file(source_only.vdir + "/workerlet.json", kMinimalAppConfig);
        write_file(source_only.vdir + "/bundle.mjs", kSourceBundle);
        workerlet::host::ManagedHostOptions source_options = make_options(source_only);
        workerlet::host::OperationStatus source_status;
        const workerlet::host::DeployOutcome source =
            workerlet::test::deploy_for_test(source_options, "v1", &source_status);
        require(source.ok && source.workers.size() == 1,
                "source-only baseline deploy failed: " + source.error);
        workerlet_worker_destroy(source.workers.at(0));
        const std::string source_generation = json_string_field(
            read_file(source_only.state_root + "/apps/orders/active.json"), "generation");

        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        install_compatibility_mismatch(fixtures, key, attestation);
        workerlet::host::ManagedHostOptions fallback_options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        fallback_options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus fallback_status;
        const workerlet::host::DeployOutcome fallback =
            workerlet::test::deploy_for_test(fallback_options, "v1", &fallback_status);
        require(fallback.ok && fallback.workers.size() == 1,
                "compatibility fallback deploy failed: " + fallback.error);
        workerlet_worker_destroy(fallback.workers.at(0));
        const std::string fallback_generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(fallback_generation != source_generation,
                "compatibility fallback discarded verified attestation from "
                "generation identity");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_fallback_records_reason") {
        // M2 item 7 (design §13:682): a compatibility fallback records the
        // verified attestation, the fallback reason AND the actual selected
        // artifact in artifact.json. The reason is written only when a
        // fallback actually happened: a trusted-bytecode deployment has no
        // reason field at all, so the committed document stays byte-stable
        // for the non-fallback path (restart_identity_stable).
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        install_compatibility_mismatch(fixtures, key, attestation);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "compatibility fallback deploy failed: " + outcome.error);
        require(outcome.workers.size() == 1, "no worker for fallback");
        workerlet_worker_destroy(outcome.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string artifact =
            read_file(fixtures.state_root + "/apps/orders/generations/" +
                      workerlet::host::generation_storage_dir_name(generation) + "/artifact.json");
        require(json_string_field(artifact, "selected") == "source",
                "fallback artifact did not select source");
        require(json_string_field(artifact, "reason") == "compatibility-mismatch",
                "fallback artifact omits the fallback reason");
        require(json_string_field(artifact, "attestationDigest") != "",
                "fallback artifact omits the verified attestation");
        // Positive control: the non-fallback path never records a reason.
        Fixtures trusted_only = make_fixtures(worker_path, compiler_tool, fixture_source);
        write_file(trusted_only.vdir + "/workerlet.json", kMinimalAppConfig);
        write_file(trusted_only.vdir + "/bundle.mjs", kSourceBundle);
        std::vector<std::uint8_t> trusted_bytecode;
        std::string trusted_attestation;
        std::vector<std::uint8_t> trusted_signature;
        compile_and_sign(trusted_only, key, &trusted_bytecode, &trusted_attestation,
                         &trusted_signature);
        workerlet::host::ManagedHostOptions trusted_options = make_options(trusted_only);
        workerlet::host::TrustedBytecodeKey trusted_key;
        trusted_key.key_id = "test-key-1";
        trusted_key.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        trusted_options.trusted_keys.push_back(trusted_key);
        workerlet::host::OperationStatus trusted_status;
        const workerlet::host::DeployOutcome trusted_outcome =
            workerlet::test::deploy_for_test(trusted_options, "v1", &trusted_status);
        require(trusted_outcome.ok && trusted_outcome.workers.size() == 1,
                "trusted control deploy failed: " + trusted_outcome.error);
        workerlet_worker_destroy(trusted_outcome.workers.at(0));
        const std::string trusted_generation = json_string_field(
            read_file(trusted_only.state_root + "/apps/orders/active.json"), "generation");
        const std::string trusted_artifact = read_file(
            trusted_only.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(trusted_generation) + "/artifact.json");
        require(json_string_field(trusted_artifact, "selected") == "trusted-bytecode",
                "trusted control deploy did not select trusted bytecode");
        require(!json_has_string_field(trusted_artifact, "reason"),
                "trusted deployment unexpectedly records a fallback reason");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_bytecode_key_rotation_deploys") {
        // M2 item 4 row 1. A key rotation replaces the trusted key: the old
        // key leaves trusted_keys, the new key enters it, and the next
        // deployment — signed with the new key — verifies and deploys as
        // trusted bytecode. Rotation rides a new Version ID (the frozen
        // version contract rejects same-Version-ID republishes).
        const TestKey first_key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, first_key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(first_key.public_key.data(), first_key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(first.ok && first.workers.size() == 1,
                "initial trusted deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string generation_before = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        // Rotate: a NEW key id and key replace the trusted set.
        const TestKey rotated_key = test_key();
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        compile_and_sign_version(fixtures, "v2", "test-key-2", rotated_key, &attestation,
                                 &signature);
        options.trusted_keys.clear();
        workerlet::host::TrustedBytecodeKey rotated_trusted;
        rotated_trusted.key_id = "test-key-2";
        rotated_trusted.public_key = std::span<const std::uint8_t>(rotated_key.public_key.data(),
                                                                   rotated_key.public_key.size());
        options.trusted_keys.push_back(rotated_trusted);
        const workerlet::host::DeployOutcome rotated =
            workerlet::test::deploy_for_test(options, "v2", &status);
        require(rotated.ok && rotated.workers.size() == 1,
                "rotated-key deploy failed: " + rotated.error);
        require(run_request(rotated.workers.at(0)) == "managed-ok",
                "rotated-key worker did not serve trusted bytecode");
        workerlet_worker_destroy(rotated.workers.at(0));
        const std::string generation_after = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(generation_after != generation_before,
                "key rotation did not change the generation digest");
        // The rotated deployment is trusted bytecode, not a silent source
        // fallback: the generation doc records the selection.
        const std::string rotated_artifact = read_file(
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation_after) + "/artifact.json");
        require(json_string_field(rotated_artifact, "selected") == "trusted-bytecode",
                "rotated-key deploy fell back to source");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_revoked_key_deploy_rejected") {
        // M2 item 4 row 2. A deployment signed by a key that is no longer
        // in trusted_keys must be REJECTED (kUnknownKey -> kReject), never
        // silently downgraded: the deploy fails and the previously active
        // generation stays active.
        const TestKey revoked_key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, revoked_key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key = std::span<const std::uint8_t>(revoked_key.public_key.data(),
                                                           revoked_key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(first.ok && first.workers.size() == 1,
                "initial trusted deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string active_before =
            read_file(fixtures.state_root + "/apps/orders/active.json");

        // Revoke: the deployment key leaves trusted_keys. A later deploy
        // still signed with it must be rejected at the attestation gate.
        const TestKey replacement_key = test_key();
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        compile_and_sign_version(fixtures, "v2", "test-key-1", revoked_key, &attestation,
                                 &signature);
        options.trusted_keys.clear();
        workerlet::host::TrustedBytecodeKey replacement;
        replacement.key_id = "test-key-2";
        replacement.public_key = std::span<const std::uint8_t>(replacement_key.public_key.data(),
                                                               replacement_key.public_key.size());
        options.trusted_keys.push_back(replacement);
        workerlet::host::OperationStatus revoked_status;
        const workerlet::host::DeployOutcome revoked =
            workerlet::test::deploy_for_test(options, "v2", &revoked_status);
        require(!revoked.ok, "deploy signed by a revoked key was accepted");
        require(revoked.workers.empty(), "revoked-key deploy returned a worker");
        require(revoked.error.find("bytecode attestation rejected") != std::string::npos,
                "revoked-key deploy failed outside the attestation gate: " + revoked.error);
        require(revoked_status.state == workerlet::host::OperationState::kFailed,
                "revoked-key deploy did not fail the operation");
        const std::string active_after =
            read_file(fixtures.state_root + "/apps/orders/active.json");
        require(active_after == active_before, "revoked-key rejection changed the old active");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_revoked_key_recovery_fail_closed") {
        // M2 item 4 row 3 (§13:210). Key revocation affects restart
        // recovery: a committed trusted generation is re-verified against
        // the CURRENT trusted_keys, so once the signing key is revoked the
        // generation must be REFUSED at recovery — fail-closed, never a
        // silent fallback to the source bundle.
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "trusted baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        // Revoke the key, then restart. Recovery re-verifies the committed
        // attestation against the current trusted set: kUnknownKey must
        // REJECT the generation, not fall it back to source.
        const TestKey new_key = test_key();
        workerlet::host::ManagedHostOptions restarted = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey new_trusted;
        new_trusted.key_id = "test-key-2";
        new_trusted.public_key =
            std::span<const std::uint8_t>(new_key.public_key.data(), new_key.public_key.size());
        restarted.trusted_keys.push_back(new_trusted);
        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&restarted, &recover_status);
        require(!recovered.ok, "recovery re-verified a revoked-key generation as trusted");
        require(recovered.workers.empty(), "revoked-key recovery returned a worker");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "revoked-key recovery did not fail closed");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_restart_identity_stable") {
        // M2 item 4 row 4. Provenance is frozen into the committed
        // generation: the generation document binds attestationDigest and
        // the selected artifact kind. A restart that re-verifies with the
        // SAME trusted keys must recover the SAME generation identity —
        // same generation id, same attestation document, same trusted
        // selection — with no drift.
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "trusted baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation_before = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string artifact_before = read_file(
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation_before) + "/artifact.json");
        require(json_string_field(artifact_before, "selected") == "trusted-bytecode",
                "baseline generation was not trusted bytecode");
        require(json_string_field(artifact_before, "attestationDigest") != "",
                "trusted generation omitted its attestation digest");

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok && recovered.workers.size() == 1,
                "trusted restart failed: " + recovered.error);
        require(run_request(recovered.workers.at(0)) == "managed-ok",
                "trusted restart served the wrong bundle");
        workerlet_worker_destroy(recovered.workers.at(0));
        const std::string generation_after = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(generation_after == generation_before,
                "restart changed the committed generation identity");
        const std::string artifact_after = read_file(
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation_after) + "/artifact.json");
        require(artifact_after == artifact_before,
                "restart drifted the generation's provenance document");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_deploy_fail_closed") {
        // Deploy source-only first (old active), then a version with an
        // invalid signature: the new deploy fails and the old active
        // remains.
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(first.ok, "initial deploy failed");
        workerlet_worker_destroy(first.workers.at(0));
        const std::string active_before =
            read_file(fixtures.state_root + "/apps/orders/active.json");
        // Corrupt the bundle.qjsb (a version with broken bytecode).
        write_file(fixtures.vdir + "/bundle.qjsb", "broken-bytecode");
        write_file(fixtures.vdir + "/bytecode.json", "{}");
        write_file(fixtures.vdir + "/bytecode.sig", "short-sig");
        workerlet::host::OperationStatus fail_status;
        const workerlet::host::DeployOutcome failed =
            workerlet::test::deploy_for_test(options, "v1", &fail_status);
        require(!failed.ok, "corrupt bytecode deploy accepted");
        require(failed.workers.empty(), "failed deploy returned a worker");
        const std::string active_after =
            read_file(fixtures.state_root + "/apps/orders/active.json");
        require(active_after == active_before, "failed deploy changed the old active");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_deploy_persist_failure_aborts") {
        // §9.6-2 through the §9.3 transaction: the new generation reaches
        // READY, the persist fails — abort recycles the new pool and the
        // old generation keeps serving with its active.json untouched.
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        const std::string pid_log = fixtures.vdir + "/abort-pids.log";
        std::ostringstream wrapper;
        wrapper << "#!/bin/sh\n"
                << "printf '%s\\n' \"$$\" >> '" << pid_log << "'\n"
                << "exec '" << fixtures.worker_path << "' \"$@\"\n";
        const std::string wrapper_path = fixtures.vdir + "/abort-worker";
        write_file(wrapper_path, wrapper.str());
        require(chmod(wrapper_path.c_str(), 0700) == 0,
                "cannot make abort worker wrapper executable");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.worker_path = wrapper_path;
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::host::managed_deploy(&options, "v1", &first_status);
        require(first.ok, "initial v1 deploy failed");
        std::shared_ptr<workerlet::host::GenerationPool> v1_pool;
        {
            std::unique_lock<std::mutex> lock(harness.mutex);
            require(harness.condition.wait_for(lock, std::chrono::seconds(2 * kTestWaitScale),
                                               [&]() { return harness.activated; }),
                    "v1 deploy did not commit its pool");
            v1_pool = harness.active_pool;
        }
        generation_round_trip(*v1_pool, 7001);
        // The persist's renameat(tmp, active.json) cannot overwrite a
        // directory: the write path stays exactly as far as a real storage
        // failure would take it (temp written, rename denied).
        require(remove((fixtures.state_root + "/apps/orders/active.json").c_str()) == 0,
                "cannot remove active.json for the failure injection");
        require(mkdir((fixtures.state_root + "/apps/orders/active.json").c_str(), 0700) == 0,
                "cannot replace active.json with a directory");
        workerlet::host::OperationStatus fail_status;
        const workerlet::host::DeployOutcome failed =
            workerlet::host::managed_deploy(&options, "v2", &fail_status);
        require(!failed.ok, "deploy with a failing persist was accepted");
        require(failed.workers.empty(), "aborted deploy returned a worker");
        require(fail_status.error.find("persist") != std::string::npos,
                "aborted deploy lost its persist diagnostic");
        // The v1 fleet survives the failed v2, exactly as §9.6-2 requires.
        generation_round_trip(*v1_pool, 7002);
        // The v2 worker warmed up (second spawn) but the abort must have
        // recycled it: every worker of the aborted pool is destroyed.
        std::vector<std::int64_t> pids;
        std::istringstream first_pids(read_file(pid_log));
        std::int64_t pid = 0;
        while (first_pids >> pid) {
            pids.push_back(pid);
        }
        require(pids.size() == 2, "aborted deploy did not spawn its own pool");
        errno = 0;
        require(kill(static_cast<pid_t>(pids[0]), 0) == 0,
                "v1 worker died with the aborted v2 deploy");
        // The pool's drain is a signal; give the worker a bounded moment
        // to exit, then require it is GONE (a live process after the drain
        // is a leak). A zombie (kill 0 succeeds on a reaped-pending pid)
        // counts as not-gone: it is still a process table entry.
        bool v2_gone = false;
        for (int attempt = 0; attempt < 100 && !v2_gone; ++attempt) {
            errno = 0;
            if (kill(static_cast<pid_t>(pids[1]), 0) == -1 && errno == ESRCH) {
                v2_gone = true;
            }
            if (!v2_gone) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        require(v2_gone, "aborted v2 pool leaked a worker process");
        // Restore the state directory and prove the old active survives:
        // an idempotent v1 redeploy revalidates and re-persists it.
        require(rmdir((fixtures.state_root + "/apps/orders/active.json").c_str()) == 0,
                "cannot restore the active state directory");
        workerlet::host::OperationStatus replay_status;
        const workerlet::host::DeployOutcome replay =
            workerlet::host::managed_deploy(&options, "v1", &replay_status);
        require(replay.ok, "idempotent v1 redeploy failed after the aborted v2: " + replay.error);
        std::shared_ptr<workerlet::host::GenerationPool> replay_pool;
        {
            std::lock_guard<std::mutex> lock(harness.mutex);
            replay_pool = harness.active_pool;
        }
        require(replay_pool != nullptr && replay_pool != v1_pool,
                "idempotent redeploy must reactivate its own warmed pool");
        generation_round_trip(*replay_pool, 7003);
        require(
            wait_for(
                [&] { return v1_pool->state() == workerlet::host::GenerationPool::State::kDead; },
                std::chrono::seconds(10 * kTestWaitScale)),
            "idempotent reactivation must drain its preceding pool");
        std::string drain_error;
        require(v1_pool->wait(&drain_error), "join previous v1 pool after reactivation");
        replay_pool->stop_and_join();
        require(harness.generations.size() == 3,
                "persist failure and reactivation must prepare exactly three pools");
        harness.generations.at(0)->require_completed(1);
        harness.generations.at(1)->require_completed(1);
        harness.generations.at(2)->require_completed(1);
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_secret_snapshot") {
        // A secret file + an env request; the warmed worker receives the
        // value via workerlet:env and serves it.
        require(mkdirat(fixtures.secrets_dir.posix_fd(), "orders", 0700) == 0,
                "cannot create secret app dir");
        write_file(fixtures.secret_root + "/orders/api-token", "secret-value-managed-1");
        write_file(fixtures.vdir + "/workerlet.json", kSecretAppConfig);
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { env } from 'workerlet:env';\n"
                   "export default { fetch: () => new Response(env.get('APP_TOKEN')) };");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "secret deploy failed: " + outcome.error);
        require(outcome.workers.size() == 1, "no worker for secret deploy");
        require(run_request(outcome.workers.at(0)) == "secret-value-managed-1",
                "secret value did not reach the worker");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_secret_snapshot_limit_precedes_staging") {
        const std::string value(13U * 1024U, 'x');
        const std::string config = "{\"apiVersion\":\"workerlet/app-v4\",\"entry\":\"bundle.mjs\","
                                   "\"permissions\":{\"modules\":[\"workerlet:env\"],\"env\":{"
                                   "\"APP_A\":{\"value\":\"" +
                                   value +
                                   "\"},"
                                   "\"APP_B\":{\"value\":\"" +
                                   value +
                                   "\"},"
                                   "\"APP_C\":{\"value\":\"" +
                                   value +
                                   "\"},"
                                   "\"APP_D\":{\"value\":\"" +
                                   value +
                                   "\"}}},"
                                   "\"pool\":{\"workers\":1}}";
        write_file(fixtures.vdir + "/workerlet.json", config);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "oversized environment snapshot was accepted");
        require(outcome.workers.empty(), "oversized environment snapshot returned a worker");
        require(outcome.error.find("/permissions/env") != std::string::npos,
                "secret snapshot compiler diagnostic lost its JSON Pointer");
        struct stat mapping = {};
        require(lstat((fixtures.state_root + "/apps/orders/versions/v1").c_str(), &mapping) != 0 &&
                    errno == ENOENT,
                "invalid environment froze a Version mapping before compile");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_secret_app_symlink_rejected") {
        std::string escape_root = "/tmp/workerlet-managed-secret-escape-XXXXXX";
        require(mkdtemp(&escape_root[0]) != nullptr, "cannot create secret escape fixture");
        write_file(escape_root + "/api-token", "escaped-secret-value");
        require(symlink(escape_root.c_str(), (fixtures.secret_root + "/orders").c_str()) == 0,
                "cannot create secret App symlink");
        write_file(fixtures.vdir + "/workerlet.json", kSecretAppConfig);

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "managed deploy followed the secret App directory symlink");
        require(outcome.workers.empty(), "secret App symlink rejection returned a worker");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_secret_value_not_persisted") {
        const std::string secret_value = "secret-value-must-never-enter-generation-metadata";
        require(mkdirat(fixtures.secrets_dir.posix_fd(), "orders", 0700) == 0,
                "cannot create secret App directory");
        write_file(fixtures.secret_root + "/orders/api-token", secret_value);
        write_file(fixtures.vdir + "/workerlet.json", kSecretAppConfig);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok && deployed.workers.size() == 1,
                "secret deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string generation_dir = fixtures.state_root + "/apps/orders/generations/" +
                                           workerlet::host::generation_storage_dir_name(generation);
        require(!directory_files_contain(generation_dir, secret_value),
                "secret value was persisted in the committed generation");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_secret_rotation_generates_new_pool") {
        // M2 item 3 rows 1-2. A rotated secret file (new content → new
        // file-v1: dev/ino/size/ctime revision → new aggregate revision →
        // new generation digest) must drive a NEW worker pool on redeploy;
        // the pre-rotation worker keeps its env snapshot frozen at spawn
        // and stays healthy through the redeploy; a redeploy with an
        // unchanged secret is idempotent and reuses the committed
        // generation (same digest, no new pool).
        require(mkdirat(fixtures.secrets_dir.posix_fd(), "orders", 0700) == 0,
                "cannot create secret app dir");
        const std::string secret_file = fixtures.secret_root + "/orders/api-token";
        write_file(secret_file, "secret-rotation-v1");
        const std::string bundle = "import { env } from 'workerlet:env';\n"
                                   "export default { fetch: () => "
                                   "new Response(env.get('APP_TOKEN')) };";
        write_file(fixtures.vdir + "/workerlet.json", kSecretAppConfig);
        write_file(fixtures.vdir + "/bundle.mjs", bundle);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;

        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(first.ok && first.workers.size() == 1,
                "initial secret deploy failed: " + first.error);
        require(run_request(first.workers.at(0)) == "secret-rotation-v1",
                "initial snapshot missing from the first worker");
        const std::string generation_before = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        // No rotation: the same version and secret resolve to the same
        // generation — idempotent redeploy reuses the committed snapshot.
        const workerlet::host::DeployOutcome reused =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(reused.ok && reused.workers.size() == 1,
                "idempotent redeploy failed: " + reused.error);
        require(run_request(reused.workers.at(0)) == "secret-rotation-v1",
                "idempotent redeploy lost the snapshot");
        const std::string generation_reused = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(generation_reused == generation_before,
                "an unchanged secret produced a new generation");

        // Rotation: rewriting the file in place changes its size and ctime,
        // so the provider's file-v1: revision (and therefore the aggregate
        // revision and the generation digest) changes. Same-Version-ID
        // republish is rejected by the frozen version contract (asserted
        // by host_managed_version_immutability), so rotation flows through
        // a new Version ID carrying the same bundle.
        write_file(secret_file, "secret-rotation-v2-different-length");
        create_version(fixtures, "v2", kSecretAppConfig, bundle);
        const workerlet::host::DeployOutcome rotated =
            workerlet::test::deploy_for_test(options, "v2", &status);
        require(rotated.ok && rotated.workers.size() == 1,
                "rotated redeploy failed: " + rotated.error);
        require(run_request(rotated.workers.at(0)) == "secret-rotation-v2-different-length",
                "rotated value did not reach the new worker");
        const std::string generation_after = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(generation_after != generation_before,
                "secret rotation did not change the generation digest");

        // The old worker keeps its frozen snapshot and stays healthy.
        require(run_request(first.workers.at(0)) == "secret-rotation-v1",
                "old worker lost its pre-rotation env snapshot");

        // Row 5: the provider's file-v1: revision also changes when the
        // file is replaced outright — a NEW device/inode, not just a
        // rewritten ctime/size. That must drive another rotation.
        require(unlink(secret_file.c_str()) == 0, "cannot remove the secret file for replacement");
        write_file(secret_file, "secret-rotation-v3-replaced-inode");
        create_version(fixtures, "v3", kSecretAppConfig, bundle);
        const workerlet::host::DeployOutcome replaced =
            workerlet::test::deploy_for_test(options, "v3", &status);
        require(replaced.ok && replaced.workers.size() == 1,
                "inode-replaced redeploy failed: " + replaced.error);
        require(run_request(replaced.workers.at(0)) == "secret-rotation-v3-replaced-inode",
                "replaced value did not reach the new worker");
        const std::string generation_third = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(generation_third != generation_after,
                "replaced secret file (new device/inode) did not change "
                "the generation digest");

        // Every prior worker is still healthy with its frozen snapshot.
        require(run_request(rotated.workers.at(0)) == "secret-rotation-v2-different-length",
                "v2 worker lost its mid-rotation env snapshot");

        // All three generations stay committed: content-addressed
        // generations are immutable history, never cleaned up by redeploy.
        const std::string generations_root = fixtures.state_root + "/apps/orders/generations/";
        const std::string generation_ids[] = {
            generation_before,
            generation_after,
            generation_third,
        };
        for (const std::string& generation_id : generation_ids) {
            require(
                access((generations_root +
                        workerlet::host::generation_storage_dir_name(generation_id) + "/COMPLETE")
                           .c_str(),
                       F_OK) == 0,
                "a committed generation was cleaned up by redeploy");
        }

        workerlet_worker_destroy(first.workers.at(0));
        workerlet_worker_destroy(reused.workers.at(0));
        workerlet_worker_destroy(rotated.workers.at(0));
        workerlet_worker_destroy(replaced.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_accepts_large_valid_env_metadata") {
        require(mkdirat(fixtures.secrets_dir.posix_fd(), "orders", 0700) == 0,
                "cannot create large-metadata secret directory");
        std::string config = "{\"apiVersion\":\"workerlet/app-v4\",\"entry\":\"bundle.mjs\","
                             "\"permissions\":{\"modules\":[\"workerlet:env\"],\"env\":{";
        constexpr std::size_t kEntryCount = 256;
        for (std::size_t index = 0; index < kEntryCount; ++index) {
            std::string decimal = std::to_string(index);
            decimal.insert(decimal.begin(), 3 - decimal.size(), '0');
            const std::string env_name = "APP_SECRET_" + decimal;
            std::string key_id = "key-" + decimal + "-";
            key_id.append(128 - key_id.size(), 'x');
            if (index > 0) {
                config += ',';
            }
            config += "\"" + env_name + "\":{\"valueFrom\":\"" + key_id + "\"}";
            write_file(fixtures.secret_root + "/orders/" + key_id, "x");
        }
        config += "}},\"pool\":{\"workers\":1}}";
        write_file(fixtures.vdir + "/workerlet.json", config);

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "large valid metadata deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string env_json =
            read_file(fixtures.state_root + "/apps/orders/generations/" +
                      workerlet::host::generation_storage_dir_name(generation) + "/env.json");
        require(env_json.size() > workerlet::host::kMaxEnvironmentSnapshotBytes,
                "large-metadata fixture did not exceed the value budget");

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok && recovered.workers.size() == 1,
                "recovery rejected metadata produced by the compiler: " + recovered.error);
        workerlet_worker_destroy(recovered.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_retire_and_recovery") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "deploy failed");
        workerlet_worker_destroy(deployed.workers.at(0));
        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        workerlet::host::OperationStatus retire_status;
        const workerlet::host::DeployOutcome retired =
            workerlet::host::managed_retire(&options, &retire_status);
        require(retired.ok, "retire failed");
        // Recovery after retire: no worker started, ok.
        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok, "recovery failed");
        // Re-deploy a new version reactivates.
        const std::string v2 = fixtures.apps_root + "/orders/v2";
        require(mkdir(v2.c_str(), 0700) == 0, "cannot create v2");
        write_file(v2 + "/workerlet.json", kMinimalAppConfig);
        write_file(v2 + "/bundle.mjs", kSourceBundle);
        workerlet::host::OperationStatus deploy2_status;
        const workerlet::host::DeployOutcome redeployed =
            workerlet::test::deploy_for_test(options, "v2", &deploy2_status);
        require(redeployed.ok, "re-deploy failed: " + redeployed.error);
        workerlet_worker_destroy(redeployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_retire_is_idempotent") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        TransactionHarness harness;
        wire_admin_transactions(&options, &harness);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::host::managed_retire(&options, &first_status);
        require(first.ok && !first.operation_id.empty(), "first retire failed: " + first.error);
        const std::string tombstone = read_file(fixtures.state_root + "/apps/orders/active.json");
        const workerlet::host::AppStatus inactive{.active = false, .app = "orders"};
        require(workerlet::host::managed_app_status(options) == inactive,
                "retired App status must omit empty active identity fields");

        workerlet::host::OperationStatus second_status;
        const workerlet::host::DeployOutcome second =
            workerlet::host::managed_retire(&options, &second_status);
        require(second.ok && !second.operation_id.empty(),
                "repeated retire was not idempotent: " + second.error);
        require(second.operation_id != first.operation_id,
                "separate retire operations reused an operation id");
        require(read_file(fixtures.state_root + "/apps/orders/active.json") == tombstone,
                "idempotent retire changed the canonical tombstone");
        require(workerlet::host::managed_app_status(options) == inactive,
                "idempotent retire must preserve canonical inactive status");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_warms_worker") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok, "active recovery failed: " + recovered.error);
        require(recover_status.state == workerlet::host::OperationState::kActive,
                "active recovery did not report Active");
        require(recovered.workers.size() == 1,
                "active recovery reported Active without a READY worker");
        require(run_request(recovered.workers.at(0)) == "managed-ok",
                "recovered worker did not serve the committed bundle");
        workerlet_worker_destroy(recovered.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_version_immutability") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1,
                "initial version deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string active_before =
            read_file(fixtures.state_root + "/apps/orders/active.json");

        // Exact same App/Version content is idempotent and may either reuse
        // the active worker or return a newly warmed equivalent worker.
        workerlet::host::OperationStatus repeat_status;
        const workerlet::host::DeployOutcome repeated =
            workerlet::test::deploy_for_test(options, "v1", &repeat_status);
        require(repeated.ok, "identical version redeploy was not idempotent");
        for (workerlet_worker* worker : repeated.workers) {
            workerlet_worker_destroy(worker);
        }
        require(read_file(fixtures.state_root + "/apps/orders/active.json") == active_before,
                "identical version redeploy changed active identity");

        write_file(fixtures.vdir + "/bundle.mjs",
                   "export default { fetch: () => new Response('mutated') };");
        workerlet::host::OperationStatus conflict_status;
        const workerlet::host::DeployOutcome conflict =
            workerlet::test::deploy_for_test(options, "v1", &conflict_status);
        require(!conflict.ok, "same Version ID accepted different immutable content");
        require(conflict.workers.empty(), "version immutability conflict returned a worker");
        require(read_file(fixtures.state_root + "/apps/orders/active.json") == active_before,
                "version immutability conflict changed old active state");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_version_mapping_canonical_path") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok && deployed.workers.size() == 1, "deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        struct stat canonical = {};
        require(lstat((fixtures.state_root + "/apps/orders/versions/v1.json").c_str(),
                      &canonical) == 0 &&
                    S_ISREG(canonical.st_mode),
                "immutable Version mapping is not versions/<version>.json");
        struct stat legacy = {};
        require(lstat((fixtures.state_root + "/apps/orders/versions/v1").c_str(), &legacy) != 0 &&
                    errno == ENOENT,
                "legacy non-canonical Version mapping was published");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_resource_config_affects_identity") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1, "baseline deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string first_generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        create_version(
            fixtures, "v2",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"]},"worker":{"memoryMax":"64MiB"},"pool":{"workers":1}})json",
            kSourceBundle);
        workerlet::host::OperationStatus second_status;
        const workerlet::host::DeployOutcome second =
            workerlet::test::deploy_for_test(options, "v2", &second_status);
        require(second.ok && second.workers.size() == 1,
                "resource-bearing deploy failed: " + second.error);
        workerlet_worker_destroy(second.workers.at(0));
        const std::string second_generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        require(second_generation != first_generation,
                "worker resource config was omitted from generation identity");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_applies_worker_memory_limit") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"memoryMax":"1"},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "worker.memoryMax changed identity but was not enforced");
        require(status.state == workerlet::host::OperationState::kFailed,
                "invalid worker memory limit did not fail deployment");
        struct stat active = {};
        require(stat((fixtures.state_root + "/apps/orders/active.json").c_str(), &active) != 0 &&
                    errno == ENOENT,
                "unenforced worker memory limit published active.json");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_rejects_request_limit_over_host") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","request":{"maxInflight":10001},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.max_requests_per_worker = 10000;
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "App request limit above the Host maximum was ignored");
        require(status.state == workerlet::host::OperationState::kFailed,
                "request limit overreach did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_host_policy_affects_identity") {
        workerlet::host::ManagedHostOptions first_options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(first_options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1, "baseline deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string first_generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        Fixtures changed = make_fixtures(worker_path, compiler_tool, fixture_source);
        write_file(changed.vdir + "/workerlet.json", kMinimalAppConfig);
        write_file(changed.vdir + "/bundle.mjs", kSourceBundle);
        workerlet::host::ManagedHostOptions changed_options = make_options(changed);
        changed_options.host_policy.max_worker_memory_bytes = 512U * 1024U * 1024U;
        workerlet::host::OperationStatus changed_status;
        const workerlet::host::DeployOutcome changed_outcome =
            workerlet::test::deploy_for_test(changed_options, "v1", &changed_status);
        require(changed_outcome.ok && changed_outcome.workers.size() == 1,
                "changed Host policy deploy failed: " + changed_outcome.error);
        workerlet_worker_destroy(changed_outcome.workers.at(0));
        const std::string changed_generation = json_string_field(
            read_file(changed.state_root + "/apps/orders/active.json"), "generation");
        require(changed_generation != first_generation,
                "Host policy was replaced by a constant generation digest");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_fetch_policy_warms_worker") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"fetch":{"allow":["api.example:443"]}},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.fetch_targets = {{"api.example", {443}}};
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok, "valid fetch policy could not warm a worker: " + deployed.error);
        require(deployed.workers.size() == 1, "valid fetch policy returned no READY worker");
        require(run_request(deployed.workers.at(0)) == "managed-ok",
                "fetch policy worker did not serve the bundle");
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_multiple_rules_stable") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"fs":{"read":{"allow":["/tmp/workerlet-managed-a","/tmp/workerlet-managed-b"]}}},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.fs_read_roots = {"/tmp/workerlet-managed-a",
                                             "/tmp/workerlet-managed-b"};
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok,
                "multiple effective rules corrupted the Runtime descriptor: " + deployed.error);
        require(deployed.workers.size() == 1, "multiple effective rules returned no READY worker");
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_multiple_env_entries_stable") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:env"],"env":{"APP_A":{"value":"one"},"APP_B":{"value":"two"}}},"pool":{"workers":1}})json");
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { env } from 'workerlet:env';\n"
                   "export default { fetch: () => new Response("
                   "env.get('APP_A') + ':' + env.get('APP_B')) };\n");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok,
                "multiple env entries corrupted the Runtime descriptor: " + deployed.error);
        require(deployed.workers.size() == 1, "multiple env entries returned no READY worker");
        require(run_request(deployed.workers.at(0)) == "one:two",
                "multiple env entries reached the worker incorrectly");
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_rejects_unknown_config") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1, "initial deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        const std::string active_before =
            read_file(fixtures.state_root + "/apps/orders/active.json");

        create_version(
            fixtures, "v2",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{},"pool":{"workers":1},"mystery":true})json",
            "export default { fetch: () => new Response('v2-ok') };");
        workerlet::host::OperationStatus invalid_status;
        const workerlet::host::DeployOutcome invalid =
            workerlet::test::deploy_for_test(options, "v2", &invalid_status);
        require(!invalid.ok, "managed deploy accepted an unknown config field");
        require(invalid.workers.empty(), "invalid config returned a warmed worker");
        require(invalid.error.find("/mystery") != std::string::npos,
                "unknown config diagnostic omitted its JSON Pointer");
        require(read_file(fixtures.state_root + "/apps/orders/active.json") == active_before,
                "invalid config changed old active state");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_literal_env_without_secret_root") {
        write_file(fixtures.vdir + "/workerlet.json", kLiteralEnvAppConfig);
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { env } from 'workerlet:env';\n"
                   "export default { fetch: () => new Response(env.get('APP_MODE')) };");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.secret_root_template_dir = nullptr;
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(outcome.ok, "literal env required a secret root: " + outcome.error);
        require(outcome.workers.size() == 1, "literal env deploy returned no worker");
        require(run_request(outcome.workers.at(0)) == "literal-managed",
                "literal env value did not reach the worker");
        workerlet_worker_destroy(outcome.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_runtime_identity_fail_closed") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.runtime_compatibility_id =
            "sha256:0000000000000000000000000000000000000000000000000000000000000000";
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "worker compatibility mismatch was accepted");
        require(outcome.workers.empty(), "worker compatibility mismatch returned a worker");
        require(status.state == workerlet::host::OperationState::kFailed,
                "worker compatibility mismatch did not fail the operation");
        struct stat active = {};
        require(stat((fixtures.state_root + "/apps/orders/active.json").c_str(), &active) != 0 &&
                    errno == ENOENT,
                "worker compatibility mismatch published active.json");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_state_root_symlink_rejected") {
        std::string escape_root = "/tmp/workerlet-managed-state-escape-XXXXXX";
        require(mkdtemp(&escape_root[0]) != nullptr, "cannot create state escape fixture");
        require(symlink(escape_root.c_str(), (fixtures.state_root + "/apps").c_str()) == 0,
                "cannot create state apps symlink");

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "managed deploy followed stateRoot/apps symlink");
        require(outcome.workers.empty(), "stateRoot symlink rejection returned a worker");
        struct stat escaped = {};
        require(stat((escape_root + "/orders/active.json").c_str(), &escaped) != 0 &&
                    errno == ENOENT,
                "managed deploy published active state outside stateRoot");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_staging_symlink_rejected") {
        std::string escape_root = "/tmp/workerlet-managed-staging-escape-XXXXXX";
        require(mkdtemp(&escape_root[0]) != nullptr, "cannot create staging escape fixture");
        require(symlink(escape_root.c_str(), (fixtures.state_root + "/staging").c_str()) == 0,
                "cannot create staging symlink");

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "managed deploy followed the stateRoot/staging symlink");
        require(outcome.workers.empty(), "staging symlink rejection returned a worker");
        struct stat active = {};
        require(stat((fixtures.state_root + "/apps/orders/active.json").c_str(), &active) != 0 &&
                    errno == ENOENT,
                "staging symlink deploy published active.json");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_generations_symlink_rejected") {
        std::string escape_root = "/tmp/workerlet-managed-generations-escape-XXXXXX";
        require(mkdtemp(&escape_root[0]) != nullptr, "cannot create generations escape fixture");
        require(mkdir((fixtures.state_root + "/apps").c_str(), 0700) == 0,
                "cannot create state apps directory");
        require(mkdir((fixtures.state_root + "/apps/orders").c_str(), 0700) == 0,
                "cannot create App state directory");
        require(symlink(escape_root.c_str(),
                        (fixtures.state_root + "/apps/orders/generations").c_str()) == 0,
                "cannot create generations symlink");

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(!outcome.ok, "managed deploy accepted a symlinked generations directory");
        require(outcome.workers.empty(), "generations symlink rejection returned a worker");
        require(!directory_has_entries(escape_root),
                "managed deploy published a generation outside stateRoot");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_complete_symlink_rejected") {
        const std::string app_state = fixtures.state_root + "/apps/orders";
        const std::string generation =
            "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        require(mkdir((fixtures.state_root + "/apps").c_str(), 0700) == 0,
                "cannot create state apps directory");
        require(mkdir(app_state.c_str(), 0700) == 0, "cannot create App state directory");
        require(mkdir((app_state + "/generations").c_str(), 0700) == 0,
                "cannot create generations directory");
        const std::string generation_dir_name =
            workerlet::host::generation_storage_dir_name(generation);
        require(mkdir((app_state + "/generations/" + generation_dir_name).c_str(), 0700) == 0,
                "cannot create generation directory");
        const std::string outside_marker = fixtures.state_root + "/outside";
        write_file(outside_marker, "not-a-generation-marker");
        require(
            symlink(outside_marker.c_str(),
                    (app_state + "/generations/" + generation_dir_name + "/COMPLETE").c_str()) == 0,
            "cannot create COMPLETE symlink");
        write_file(app_state + "/active.json",
                   "{\"schema\":\"workerlet-active-v1\",\"app\":\"orders\","
                   "\"state\":\"active\",\"version\":\"v1\",\"generation\":\"" +
                       generation + "\"}");

        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome outcome =
            workerlet::host::managed_recover(&options, &status);
        require(!outcome.ok, "recovery accepted a symlink as the COMPLETE marker");
        require(outcome.workers.empty(), "invalid COMPLETE marker returned a worker");
        require(status.state == workerlet::host::OperationState::kFailed,
                "invalid COMPLETE marker did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_concurrent_operation_ids") {
        constexpr std::size_t kThreadCount = 32;
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        std::barrier start(static_cast<std::ptrdiff_t>(kThreadCount));
        std::vector<std::string> operation_ids(kThreadCount);
        std::vector<std::thread> threads;
        threads.reserve(kThreadCount);
        for (std::size_t index = 0; index < kThreadCount; ++index) {
            threads.emplace_back([&, index]() {
                start.arrive_and_wait();
                workerlet::host::OperationStatus status;
                const workerlet::host::DeployOutcome outcome = workerlet::test::deploy_for_test(
                    options, "missing-" + std::to_string(index), &status);
                require(!outcome.ok, "missing concurrent version unexpectedly deployed");
                operation_ids[index] = outcome.operation_id;
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        const std::set<std::string> unique_ids(operation_ids.begin(), operation_ids.end());
        require(unique_ids.size() == kThreadCount, "concurrent operations received duplicate IDs");
        require(unique_ids.find("") == unique_ids.end(),
                "concurrent operation received an empty ID");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_uses_committed_generation") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        // applicationsRoot is an upload boundary, not the recovery source.
        // Once active.json points at a complete internal generation, restart
        // must be able to rebuild exclusively from that committed snapshot.
        const std::string detached = fixtures.vdir + ".detached";
        require(rename(fixtures.vdir.c_str(), detached.c_str()) == 0,
                "cannot detach uploaded version after commit");

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok, "recovery depended on mutable applicationsRoot: " + recovered.error);
        require(recovered.workers.size() == 1,
                "committed generation recovery returned no READY worker");
        require(run_request(recovered.workers.at(0)) == "managed-ok",
                "committed generation recovery served the wrong bundle");
        workerlet_worker_destroy(recovered.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_cleans_stale_temp") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        const std::string stale =
            fixtures.state_root + "/apps/orders/active.json.tmp.interrupted-operation";
        write_file(stale, "partial-active-state");
        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok && recovered.workers.size() == 1,
                "valid active state did not recover with a stale temp");
        workerlet_worker_destroy(recovered.workers.at(0));
        struct stat stale_stat = {};
        require(stat(stale.c_str(), &stale_stat) != 0 && errno == ENOENT,
                "startup recovery did not clean active.json.tmp.*");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_generation_tamper") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        write_file(fixtures.state_root + "/apps/orders/generations/" +
                       workerlet::host::generation_storage_dir_name(generation) + "/bundle.bin",
                   "export default { fetch: () => new Response('tampered') };");

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "recovery activated a tampered committed bundle");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "generation tamper did not fail the recovery operation");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_snapshot_fifo_promptly") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "snapshot FIFO baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string effective_path =
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation) + "/effective.json";
        require(unlink(effective_path.c_str()) == 0, "cannot remove committed effective snapshot");
        require(mkfifo(effective_path.c_str(), 0600) == 0,
                "cannot install committed snapshot FIFO");

        require(recovery_fails_promptly(&options, std::chrono::milliseconds(1500)),
                "recovery blocked on a committed snapshot FIFO");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_optional_snapshot_fifo") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "optional FIFO baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string bytecode_path = fixtures.state_root + "/apps/orders/generations/" +
                                          workerlet::host::generation_storage_dir_name(generation) +
                                          "/bytecode.bin";
        require(mkfifo(bytecode_path.c_str(), 0600) == 0, "cannot install optional snapshot FIFO");

        require(recovery_fails_promptly(&options, std::chrono::milliseconds(1500)),
                "recovery ignored or blocked on an invalid optional snapshot");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_oversized_snapshot") {
#if defined(__SANITIZE_ADDRESS__) || WORKERLET_TEST_TSAN_BUILD
        // This oracle constrains its child with a finite RLIMIT_AS. Keep
        // the existing GCC ASan exemption and handle TSan's shadow allocator
        // explicitly: it can fail before recovery under that ceiling.
        // Report unavailable coverage rather than PASS. Release, UBSan and
        // the supported Clang ASan path retain the original bounded probe.
        std::cout << "SKIP: finite RLIMIT_AS recovery probe is unavailable "
                     "with this sanitizer runtime"
                  << std::endl;
        return 77;
#else
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "snapshot-size baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string effective_path =
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation) + "/effective.json";
        const int fd = open(effective_path.c_str(), O_WRONLY | O_TRUNC);
        require(fd >= 0, "cannot open committed snapshot for size probe");
        constexpr off_t kOversizedSnapshotBytes = static_cast<off_t>(512) * 1024 * 1024;
        require(ftruncate(fd, kOversizedSnapshotBytes) == 0,
                "cannot create oversized sparse snapshot");
        close(fd);

        constexpr rlim_t kProbeAddressSpace = static_cast<rlim_t>(256) * 1024 * 1024;
        require(
            recovery_fails_promptly(&options, std::chrono::milliseconds(3000), kProbeAddressSpace),
            "recovery did not reject an oversized snapshot before reading it");
        std::cout << "PASS" << std::endl;
        return 0;
#endif
    }

    if (mode == "host_managed_recovery_revalidates_host_policy") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));

        // Restart uses the current Host authority. Revoking a module must
        // not resurrect the effective policy stored by an older generation.
        options.host_policy.module_allowlist.clear();
        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "recovery bypassed the current Host module policy");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "Host policy revocation did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_never_reuses_stale_secret") {
        require(mkdirat(fixtures.secrets_dir.posix_fd(), "orders", 0700) == 0,
                "cannot create secret App directory");
        write_file(fixtures.secret_root + "/orders/api-token", "secret-v1");
        write_file(fixtures.vdir + "/workerlet.json", kSecretAppConfig);
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { env } from 'workerlet:env';\n"
                   "export default { fetch: () => new Response(env.get('APP_TOKEN')) };");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial secret deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string old_active = read_file(fixtures.state_root + "/apps/orders/active.json");
        write_file(fixtures.secret_root + "/orders/api-token", "secret-v2");

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        if (!recovered.ok) {
            require(recovered.workers.empty(), "failed secret revalidation returned a worker");
        } else {
            require(recovered.workers.size() == 1, "successful secret rotation returned no worker");
            require(run_request(recovered.workers.at(0)) == "secret-v2",
                    "recovery reused the stale committed secret value");
            workerlet_worker_destroy(recovered.workers.at(0));
            require(read_file(fixtures.state_root + "/apps/orders/active.json") != old_active,
                    "secret rotation did not publish a new generation");
        }
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_trusted_bundle_swap") {
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);

        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "trusted baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");

        // Produce a second, valid QuickJS bytecode bundle with the same
        // sourceName but different code. Recovery must bind the bytes it
        // actually loads (bundle.bin) to the bytecode bytes covered by the
        // committed attestation (bytecode.bin).
        const std::string altered_source = fixtures.vdir + "/altered.mjs";
        const std::string altered_bytecode = fixtures.vdir + "/altered.qjsb";
        write_file(altered_source, "export default { fetch: () => new Response('swapped') };");
        run_command({
            fixtures.compiler_tool,
            "--source",
            altered_source,
            "--source-name",
            "file://orders/v1/bundle.qjsb",
            "--application",
            "orders",
            "--version",
            "v1",
            "--key-id",
            "unused-key",
            "--bytecode-out",
            altered_bytecode,
            "--attestation-out",
            fixtures.vdir + "/altered.json",
            "--signing-message-out",
            fixtures.vdir + "/altered-message.bin",
        });
        write_file(fixtures.state_root + "/apps/orders/generations/" +
                       workerlet::host::generation_storage_dir_name(generation) + "/bundle.bin",
                   read_file(altered_bytecode));

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "recovery loaded bytecode not covered by the attestation");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "trusted bundle swap did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_trusted_attestation_drift") {
        const TestKey key = test_key();
        std::vector<std::uint8_t> bytecode;
        std::string attestation;
        std::vector<std::uint8_t> signature;
        compile_and_sign(fixtures, key, &bytecode, &attestation, &signature);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::TrustedBytecodeKey trusted;
        trusted.key_id = "test-key-1";
        trusted.public_key =
            std::span<const std::uint8_t>(key.public_key.data(), key.public_key.size());
        options.trusted_keys.push_back(trusted);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "trusted baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string attestation_path =
            fixtures.state_root + "/apps/orders/generations/" +
            workerlet::host::generation_storage_dir_name(generation) + "/attestation.json";
        std::string drifted = read_file(attestation_path);
        require(!drifted.empty() && drifted.front() == '{',
                "trusted snapshot has no JSON attestation");
        // Whitespace changes the file digest without changing any signed
        // claim. Verification still succeeds, so recovery must separately
        // compare the exact attestation digest bound into the generation.
        drifted.insert(1, " ");
        write_file(attestation_path, drifted);

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "trusted recovery ignored attestation document drift");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "trusted attestation drift did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_source_name_tamper") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "source baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string artifact_path = fixtures.state_root + "/apps/orders/generations/" +
                                          workerlet::host::generation_storage_dir_name(generation) +
                                          "/artifact.json";
        std::string artifact = read_file(artifact_path);
        const std::string committed_source_name = json_string_field(artifact, "sourceName");
        const std::string original = "\"sourceName\":\"" + committed_source_name + "\"";
        const std::string::size_type position = artifact.find(original);
        require(position != std::string::npos, "source snapshot omitted its sourceName");
        artifact.replace(position, original.size(), "\"sourceName\":\"tampered-source-name.mjs\"");
        write_file(artifact_path, artifact);

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "recovery accepted a sourceName outside generation identity");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "sourceName tamper did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_source_name_separator_tamper") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "source baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string artifact_path = fixtures.state_root + "/apps/orders/generations/" +
                                          workerlet::host::generation_storage_dir_name(generation) +
                                          "/artifact.json";
        std::string artifact = read_file(artifact_path);
        const std::string committed_source_name = json_string_field(artifact, "sourceName");
        const std::string::size_type separator = committed_source_name.rfind('/');
        require(separator != std::string::npos, "sourceName has no version/name separator");
        std::string malformed_source_name = committed_source_name;
        malformed_source_name[separator] = 'X';
        const std::string original = "\"sourceName\":\"" + committed_source_name + "\"";
        const std::string::size_type position = artifact.find(original);
        require(position != std::string::npos, "artifact snapshot omitted sourceName");
        artifact.replace(position, original.size(),
                         "\"sourceName\":\"" + malformed_source_name + "\"");
        write_file(artifact_path, artifact);

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "sourceName parser accepted a non-slash path separator");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "malformed sourceName separator did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_recovery_rejects_source_name_segment_tamper") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "source baseline deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string generation = json_string_field(
            read_file(fixtures.state_root + "/apps/orders/active.json"), "generation");
        const std::string artifact_path = fixtures.state_root + "/apps/orders/generations/" +
                                          workerlet::host::generation_storage_dir_name(generation) +
                                          "/artifact.json";
        std::string artifact = read_file(artifact_path);
        const std::string committed_source_name = json_string_field(artifact, "sourceName");
        const std::string prefix = "file://orders/";
        const std::string::size_type final_separator = committed_source_name.rfind('/');
        require(committed_source_name.rfind(prefix, 0) == 0 && final_separator > prefix.size(),
                "sourceName has no bound middle segment");
        std::string tampered_source_name = committed_source_name;
        const std::string::size_type segment_offset = prefix.size();
        tampered_source_name[segment_offset] =
            tampered_source_name[segment_offset] == 'x' ? 'y' : 'x';
        const std::string original = "\"sourceName\":\"" + committed_source_name + "\"";
        const std::string::size_type position = artifact.find(original);
        require(position != std::string::npos, "artifact snapshot omitted sourceName");
        artifact.replace(position, original.size(),
                         "\"sourceName\":\"" + tampered_source_name + "\"");
        write_file(artifact_path, artifact);

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        for (workerlet_worker* worker : recovered.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!recovered.ok, "recovery accepted a different valid sourceName segment");
        require(recover_status.state == workerlet::host::OperationState::kFailed,
                "sourceName segment tamper did not fail recovery");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_idempotent_rejects_corrupt_generation") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string active_path = fixtures.state_root + "/apps/orders/active.json";
        const std::string active_before = read_file(active_path);
        const std::string generation = json_string_field(active_before, "generation");
        // COMPLETE alone is not proof that a content-addressed generation
        // still contains the bytes/configuration named by its digest.
        // Keep the marker but corrupt the committed artifact; an idempotent
        // Version mapping must validate the object before reusing it.
        write_file(fixtures.state_root + "/apps/orders/generations/" +
                       workerlet::host::generation_storage_dir_name(generation) + "/bundle.bin",
                   "export default { fetch: () => new Response('corrupt') };");

        workerlet::host::OperationStatus repeat_status;
        const workerlet::host::DeployOutcome repeated =
            workerlet::test::deploy_for_test(options, "v1", &repeat_status);
        for (workerlet_worker* worker : repeated.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!repeated.ok, "idempotent deploy reused a corrupt generation");
        require(repeat_status.state == workerlet::host::OperationState::kFailed,
                "corrupt mapped generation did not fail redeploy");
        require(read_file(active_path) == active_before,
                "failed idempotent redeploy changed active state");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_shared_generation_cleans_staging") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1,
                "first shared-generation deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        workerlet::host::OperationStatus second_status;
        const workerlet::host::DeployOutcome second =
            workerlet::test::deploy_for_test(options, "v2", &second_status);
        require(second.ok && second.workers.size() == 1,
                "second shared-generation deploy failed: " + second.error);
        workerlet_worker_destroy(second.workers.at(0));
        require(!directory_has_entries(fixtures.state_root + "/staging"),
                "shared generation left its complete staging tree behind");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_shared_generation_redeploys") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1,
                "first shared-generation deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        workerlet::host::OperationStatus second_status;
        const workerlet::host::DeployOutcome second =
            workerlet::test::deploy_for_test(options, "v2", &second_status);
        require(second.ok && second.workers.size() == 1,
                "second shared-generation deploy failed: " + second.error);
        workerlet_worker_destroy(second.workers.at(0));

        // versions/v2.json now legitimately points at a generation first
        // published by v1. Repeating v2 must validate and reuse that object;
        // the first-publisher sourceName is not evidence of corruption.
        workerlet::host::OperationStatus repeat_status;
        const workerlet::host::DeployOutcome repeated =
            workerlet::test::deploy_for_test(options, "v2", &repeat_status);
        require(repeated.ok && repeated.workers.size() == 1,
                "idempotent v2 rejected its shared generation: " + repeated.error);
        require(run_request(repeated.workers.at(0)) == "managed-ok",
                "reused shared generation served the wrong source");
        workerlet_worker_destroy(repeated.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_shared_generation_recovers") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus first_status;
        const workerlet::host::DeployOutcome first =
            workerlet::test::deploy_for_test(options, "v1", &first_status);
        require(first.ok && first.workers.size() == 1,
                "first shared-generation deploy failed: " + first.error);
        workerlet_worker_destroy(first.workers.at(0));
        create_version(fixtures, "v2", kMinimalAppConfig, kSourceBundle);
        workerlet::host::OperationStatus second_status;
        const workerlet::host::DeployOutcome second =
            workerlet::test::deploy_for_test(options, "v2", &second_status);
        require(second.ok && second.workers.size() == 1,
                "second shared-generation deploy failed: " + second.error);
        workerlet_worker_destroy(second.workers.at(0));

        workerlet::host::OperationStatus recover_status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(&options, &recover_status);
        require(recovered.ok && recovered.workers.size() == 1,
                "active v2 could not recover its shared generation: " + recovered.error);
        require(run_request(recovered.workers.at(0)) == "managed-ok",
                "recovered shared generation served the wrong source");
        workerlet_worker_destroy(recovered.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_storage_namespace_reaches_worker") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:storage"],"storage":{"namespaces":["tenant-a"]}},"pool":{"workers":1}})json");
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { storage } from 'workerlet:storage';\n"
                   "export default { fetch() { storage.set('tenant-a', 'k', "
                   "'storage-ok'); return new Response(storage.get('tenant-a', "
                   "'k')); } };\n");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.module_allowlist = {"workerlet:storage"};
        options.host_policy.storage_allowed = true;
        (void)set_host_storage_namespaces(&options.host_policy, {"tenant-a"});
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok && deployed.workers.size() == 1,
                "storage deploy failed: " + deployed.error);
        require(run_request(deployed.workers.at(0)) == "storage-ok",
                "compiled storage namespace did not reach the worker");
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_stdio_stream_reaches_worker") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:stdio"],"stdio":["stdout"]},"pool":{"workers":1}})json");
        write_file(fixtures.vdir + "/bundle.mjs",
                   "import { stdio } from 'workerlet:stdio';\n"
                   "export default { fetch() { stdio.write('stdout', "
                   "'managed-log'); return new Response('stdio-ok'); } };\n");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.module_allowlist = {"workerlet:stdio"};
        options.host_policy.stdio_allowed = true;
        (void)set_host_stdio_streams(&options.host_policy, {"stdout"});
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok && deployed.workers.size() == 1,
                "stdio deploy failed: " + deployed.error);
        require(run_request(deployed.workers.at(0)) == "stdio-ok",
                "compiled stdio stream did not reach the worker");
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_rejects_storage_namespace_over_host") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:storage"],"storage":{"namespaces":["tenant-a"]}},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.module_allowlist = {"workerlet:storage"};
        options.host_policy.storage_allowed = true;
        require(set_host_storage_namespaces(&options.host_policy, {"tenant-b"}),
                "HostPolicy cannot express exact storage namespaces");
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "Host bool-only storage permission widened tenant-a");
        require(status.state == workerlet::host::OperationState::kFailed,
                "storage namespace overreach did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_rejects_stdio_stream_over_host") {
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","permissions":{"modules":["workerlet:stdio"],"stdio":["stderr"]},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        options.host_policy.module_allowlist = {"workerlet:stdio"};
        options.host_policy.stdio_allowed = true;
        require(set_host_stdio_streams(&options.host_policy, {"stdout"}),
                "HostPolicy cannot express exact stdio streams");
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "Host bool-only stdio permission widened stderr");
        require(status.state == workerlet::host::OperationState::kFailed,
                "stdio stream overreach did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_resource_fields_affect_identity") {
        const std::string config_v1 =
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"jsHeap":"64MiB","memoryMax":"256MiB","fileDescriptors":64},"pool":{"workers":1}})json";
        write_file(fixtures.vdir + "/workerlet.json", config_v1);
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        const auto deploy_generation = [&](const std::string& version) {
            workerlet::host::OperationStatus status;
            const workerlet::host::DeployOutcome deployed =
                workerlet::test::deploy_for_test(options, version, &status);
            require(deployed.ok && deployed.workers.size() == 1,
                    "resource identity deploy failed for " + version + ": " + deployed.error);
            workerlet_worker_destroy(deployed.workers.at(0));
            return json_string_field(read_file(fixtures.state_root + "/apps/orders/active.json"),
                                     "generation");
        };
        const std::string first_generation = deploy_generation("v1");
        create_version(
            fixtures, "v2",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"jsHeap":"32MiB","memoryMax":"256MiB","fileDescriptors":64},"pool":{"workers":1}})json",
            kSourceBundle);
        const std::string heap_generation = deploy_generation("v2");
        require(heap_generation != first_generation,
                "worker.jsHeap was omitted from generation identity");
        create_version(
            fixtures, "v3",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"jsHeap":"32MiB","memoryMax":"192MiB","fileDescriptors":64},"pool":{"workers":1}})json",
            kSourceBundle);
        const std::string memory_generation = deploy_generation("v3");
        require(memory_generation != heap_generation,
                "worker.memoryMax was omitted from generation identity");
        create_version(
            fixtures, "v4",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"jsHeap":"32MiB","memoryMax":"192MiB","fileDescriptors":32},"pool":{"workers":1}})json",
            kSourceBundle);
        const std::string descriptor_generation = deploy_generation("v4");
        require(descriptor_generation != memory_generation,
                "worker.fileDescriptors was omitted from generation identity");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_resource_limits_reach_worker") {
        // The compiler rejects worker.memoryMax < worker.jsHeap in app-v2.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"jsHeap":"128MiB","memoryMax":"64MiB"},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "managed Host ignored distinct JS/memoryMax limits");
        require(status.state == workerlet::host::OperationState::kFailed,
                "invalid worker resource relation did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_process_address_space_reaches_release_runtime") {
        // In app-v2, worker.processAddressSpace is removed from workerlet.json;
        // verify it is rejected fail-closed at schema validation.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"processAddressSpace":"1MiB"},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "managed Host accepted removed worker.processAddressSpace");
        require(status.state == workerlet::host::OperationState::kFailed,
                "removed worker.processAddressSpace did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_process_address_space_skipped_under_tsan") {
        // In app-v2, worker.memoryMax does not impose RLIMIT_AS, so a worker
        // with memoryMax deploys cleanly under both Release and TSan/ASan.
        write_file(
            fixtures.vdir + "/workerlet.json",
            R"json({"apiVersion":"workerlet/app-v4","entry":"bundle.mjs","worker":{"memoryMax":"64MiB"},"pool":{"workers":1}})json");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        require(deployed.ok && deployed.workers.size() == 1,
                "managed Host failed to deploy app-v2 worker.memoryMax: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_failed_deploy_cleans_staging") {
        std::string escape = "/tmp/workerlet-managed-cleanup-escape-XXXXXX";
        require(mkdtemp(&escape[0]) != nullptr, "cannot create failed-cleanup escape fixture");
        const std::string apps = fixtures.state_root + "/apps";
        const std::string app = apps + "/orders";
        require(mkdir(apps.c_str(), 0700) == 0, "cannot create state apps fixture");
        require(mkdir(app.c_str(), 0700) == 0, "cannot create state App fixture");
        require(symlink(escape.c_str(), (app + "/generations").c_str()) == 0,
                "cannot create generations failure fixture");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "generations symlink did not trigger staging failure");
        require(!directory_has_entries(fixtures.state_root + "/staging"),
                "failed deploy leaked its non-empty staging tree");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_staging_mode_rejected") {
        const std::string staging = fixtures.state_root + "/staging";
        require(mkdir(staging.c_str(), 0700) == 0, "cannot create staging mode fixture");
        require(chmod(staging.c_str(), 0777) == 0, "cannot make staging mode unsafe");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "managed deploy accepted group/other-writable staging");
        require(status.state == workerlet::host::OperationState::kFailed,
                "unsafe staging mode did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_generations_mode_rejected") {
        const std::string apps = fixtures.state_root + "/apps";
        const std::string app = apps + "/orders";
        const std::string generations = app + "/generations";
        require(mkdir(apps.c_str(), 0700) == 0, "cannot create state apps fixture");
        require(mkdir(app.c_str(), 0700) == 0, "cannot create state App fixture");
        require(mkdir(generations.c_str(), 0700) == 0, "cannot create generations mode fixture");
        require(chmod(generations.c_str(), 0777) == 0, "cannot make generations mode unsafe");
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &status);
        for (workerlet_worker* worker : deployed.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!deployed.ok, "managed deploy accepted group/other-writable generations");
        require(status.state == workerlet::host::OperationState::kFailed,
                "unsafe generations mode did not fail deployment");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_rejects_corrupt_version_mapping") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome deployed =
            workerlet::test::deploy_for_test(options, "v1", &deploy_status);
        require(deployed.ok && deployed.workers.size() == 1,
                "initial deploy failed: " + deployed.error);
        workerlet_worker_destroy(deployed.workers.at(0));
        const std::string mapping = fixtures.state_root + "/apps/orders/versions/v1.json";
        const std::string generation = json_string_field(read_file(mapping), "generation");
        write_file(mapping, "{\"generation\":\"" + generation + "\",\"mystery\":true}");

        workerlet::host::OperationStatus repeat_status;
        const workerlet::host::DeployOutcome repeated =
            workerlet::test::deploy_for_test(options, "v1", &repeat_status);
        for (workerlet_worker* worker : repeated.workers) {
            workerlet_worker_destroy(worker);
        }
        require(!repeated.ok, "managed deploy accepted a corrupt Version mapping");
        require(repeat_status.state == workerlet::host::OperationState::kFailed,
                "corrupt Version mapping did not fail the operation");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    if (mode == "host_managed_failed_operation_status") {
        workerlet::host::ManagedHostOptions options = make_options(fixtures);
        workerlet::host::OperationStatus deploy_status;
        const workerlet::host::DeployOutcome failed =
            workerlet::test::deploy_for_test(options, "missing", &deploy_status);
        require(!failed.ok && !failed.operation_id.empty(),
                "failed deploy did not return an operation id");
        require(deploy_status.state == workerlet::host::OperationState::kFailed,
                "failed deploy did not enter Failed state");

        const workerlet::host::OperationStatus queried =
            workerlet::host::managed_operation_status(options, failed.operation_id);
        require(queried.state == workerlet::host::OperationState::kFailed,
                "failed operation query returned the wrong state");
        require(queried.error == deploy_status.error,
                "failed operation was not retained for status queries");
        std::cout << "PASS" << std::endl;
        return 0;
    }

    fail("unknown mode: " + mode);
}
