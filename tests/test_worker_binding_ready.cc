// Compare the Host's READY expectation with a real Binding Worker under
// explicit zero/nonzero process-memory limits, independently of build defaults.
#include "workerlet/runtime.h"
#include "host/binding_compile.h"
#include "common/win32_compat.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void require_result(workerlet_result result, const char* operation) {
    require(result == WORKERLET_OK,
            std::string(operation) + ": " + workerlet_result_string(result));
}

template <class Consume> void receive_until(workerlet_worker* worker, Consume consume) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        require(flush == WORKERLET_OK || flush == WORKERLET_WOULD_BLOCK, "Worker flush failed");
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            require(event.type != WORKERLET_EVENT_EXIT, "Worker exited early");
            if (event.type == WORKERLET_EVENT_ERROR) {
                require(false, "Worker error: " +
                                   std::string(reinterpret_cast<const char*>(event.payload.data),
                                               event.payload.size));
            }
            if (consume(event)) {
                return;
            }
            continue;
        }
        require(result == WORKERLET_WOULD_BLOCK, "Worker event read failed");
        workerlet_pollfd fd = {};
        fd.fd = workerlet_worker_fd(worker);
        fd.events = POLLIN | (flush == WORKERLET_WOULD_BLOCK ? POLLOUT : 0);
        require(workerlet::win32::workerlet_poll(&fd, 1, 50) >= 0, "Worker poll failed");
    }
    require(false, "Worker event deadline");
}

} // namespace

int main(int argc, char** argv) {
    require(argc == 3, "usage: test-worker-binding-ready <worker> <zero|finite>");
    const std::string mode = argv[2];
    require(mode == "zero" || mode == "finite", "unknown limit mode");
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = argv[1];
    config.process_memory_limit = mode == "zero" ? 0 : UINT64_C(2147483648);
    config.strict_sandbox = 0;

    workerlet::host::EffectiveBinding binding;
    binding.id = "echo";
    binding.package.source = "export default () => ({ echo(value) { return 'ready:' + value; } });";
    binding.request.config_json = "{}";
    const std::vector<workerlet::host::EffectiveBinding> bindings = {binding};
    workerlet_worker* worker = nullptr;
    require_result(workerlet_worker_spawn_ex(&config, NULL, &worker), "spawn");
    std::string error;
    const bool loaded =
        workerlet::host::load_effective_bindings_into_worker(worker, bindings, &error);
    require(loaded, "load Binding: " + error);
    const std::string source = "import echo from 'workerlet:binding/echo';"
                               "export default { async fetch() {"
                               " return new Response(await echo.echo('ok')); } };";
    require_result(workerlet_worker_load_bundle_named(
                       worker, reinterpret_cast<const std::uint8_t*>(source.data()), source.size(),
                       "file:///binding-ready.js"),
                   "load application");

    std::vector<std::uint8_t> payload;
    receive_until(worker, [&payload](const workerlet_event& event) {
        if (event.type != WORKERLET_EVENT_READY) {
            return false;
        }
        payload.assign(event.payload.data, event.payload.data + event.payload.size);
        return true;
    });
    workerlet_build_info info;
    workerlet_build_info_init(&info);
    require_result(workerlet_runtime_build_info(&info), "build identity");
    workerlet::WorkerReadyProof actual;
    std::string compatibility;
    require(workerlet::parse_ready_proof(payload, &compatibility, &actual, &error),
            "parse real READY");
    auto expected = workerlet::host::expected_worker_ready_proof(bindings, config);
    std::cout << "memoryLimit=" << config.process_memory_limit
              << " actualFeatures=" << actual.applied_feature_bits
              << " expectedFeatures=" << expected.applied_feature_bits << std::endl;
    const bool verified =
        workerlet::host::verify_worker_ready(payload, info.compatibility_id, expected, &error);
    require(verified, "actual READY rejected: " + error);

    // The opposite memory-limit feature remains a mismatch, including when
    // the expected feature mask is zero. Other proof fields stay exact.
    expected.applied_feature_bits ^= WORKERLET_SANDBOX_FEATURE_RLIMITS;
    const bool accepted_mismatch =
        workerlet::host::verify_worker_ready(payload, info.compatibility_id, expected, &error);
    require(!accepted_mismatch && error.find("features") != std::string::npos,
            "opposite resource-feature proof was accepted");

    require_result(workerlet_worker_begin_bodyless_request(worker, 1, "GET",
                                                           "https://example.test/", nullptr, 0),
                   "request");
    std::string body;
    receive_until(worker, [worker, &body](const workerlet_event& event) {
        if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
            body.append(reinterpret_cast<const char*>(event.payload.data), event.payload.size);
            require(event.payload.size <= UINT32_MAX, "response credit overflow");
            require_result(
                workerlet_worker_grant_response_credit(
                    worker, event.request_id, static_cast<std::uint32_t>(event.payload.size)),
                "response credit");
        }
        return event.type == WORKERLET_EVENT_RESPONSE_END;
    });
    require(body == "ready:ok", "actual Binding response differs: " + body);
    require_result(workerlet_worker_shutdown(worker), "shutdown");
    workerlet_worker_destroy(worker);
    std::cout << "PASS binding READY " << mode << std::endl;
    return 0;
}
