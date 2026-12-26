#include "common/ipc_validation.h"
#include "common/protocol.h"
#include "workerlet/runtime.h"

#include <stdint.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

workerlet::protocol::Frame valid_hello(uint16_t version, uint32_t capabilities) {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kHello;
    frame.version = version;
    frame.flags = 0;
    frame.request_id = 0;
    workerlet::protocol::append_u32(&frame.payload, WORKERLET_ABI_VERSION);
    workerlet::protocol::append_u64(&frame.payload, UINT64_C(64) * 1024 * 1024);
    workerlet::protocol::append_u64(&frame.payload, 0);
    workerlet::protocol::append_u32(&frame.payload, 64);
    workerlet::protocol::append_u64(&frame.payload, 5000);
    workerlet::protocol::append_u32(&frame.payload, 1024 * 1024);
    workerlet::protocol::append_u32(&frame.payload, 4);
    workerlet::protocol::append_u32(&frame.payload, 1024);
    workerlet::protocol::append_u32(&frame.payload, 64 * 1024);
    workerlet::protocol::append_u32(&frame.payload, 4 * 1024 * 1024);
    frame.payload.push_back(0);
    workerlet::protocol::append_u32(&frame.payload, 0);
    workerlet::protocol::append_u32(&frame.payload, 0);
    workerlet::protocol::append_u16(&frame.payload, 0);
    workerlet::protocol::append_u64(&frame.payload, 0);
    workerlet::protocol::append_u64(&frame.payload, 0);
    workerlet::protocol::append_u32(&frame.payload, WORKERLET_EGRESS_DENY);
    workerlet::protocol::append_u32(&frame.payload, 0);
    frame.payload.push_back(0);
    workerlet::protocol::append_u32(&frame.payload, 0);
    workerlet::protocol::append_u16(&frame.payload, 0);
    workerlet::protocol::append_u16(&frame.payload, 0);
    workerlet::protocol::append_u16(&frame.payload, 0);
    workerlet::protocol::append_u32(&frame.payload, WORKERLET_EGRESS_DENY);
    workerlet::protocol::append_u32(&frame.payload, 0);
    if (version == workerlet::protocol::kVersion) {
        // The optional legacy environment section must end before the v4 tail.
        workerlet::protocol::append_u16(&frame.payload, 0);
        if ((capabilities & workerlet::protocol::kCapChannelLayoutA2) != 0 &&
            !workerlet::protocol::append_hello_a2_extension(&frame.payload,
                                                            workerlet::protocol::ChannelLimits())) {
            std::abort();
        }
        if ((capabilities & workerlet::protocol::kCapModuleWorker) != 0 &&
            !workerlet::protocol::append_hello_module_worker_extension(
                &frame.payload, workerlet::protocol::ModuleWorkerHelloExtension())) {
            std::abort();
        }
        if ((capabilities & workerlet::protocol::kCapWorkerMemory) != 0) {
            workerlet::protocol::append_u64(&frame.payload, UINT64_C(128) * 1024 * 1024);
        }
        workerlet::protocol::append_u32(&frame.payload, capabilities);
        workerlet::protocol::append_u32(&frame.payload, 0);
    }
    return frame;
}

void initialize(workerlet::WorkerStartupState* state, uint16_t version, uint32_t capabilities) {
    std::string error;
    if (!state->consume(valid_hello(version, capabilities), &error)) {
        std::abort();
    }
    if ((capabilities & workerlet::protocol::kCapInspector) != 0) {
        workerlet::protocol::Frame inspector_cfg;
        inspector_cfg.version = version;
        inspector_cfg.type = workerlet::protocol::kInspectorConfig;
        inspector_cfg.flags = 0;
        inspector_cfg.request_id = 0;
        workerlet::protocol::InspectorConfigPayload cfg;
        if (!workerlet::protocol::encode_inspector_config(cfg, &inspector_cfg.payload) ||
            !state->consume(inspector_cfg, &error)) {
            std::abort();
        }
    }
}

void assign_payload(workerlet::protocol::Frame* frame, const uint8_t* data, size_t size) {
    if (size != 0) {
        frame->payload.assign(data, data + size);
    }
}

void exercise_startup(const uint8_t* data, size_t size, uint16_t version, uint32_t capabilities) {
    std::string error;

    workerlet::protocol::Frame mutated_hello = valid_hello(version, capabilities);
    for (size_t index = 0; index < size && index < mutated_hello.payload.size(); ++index) {
        mutated_hello.payload[index] ^= data[index];
    }
    workerlet::WorkerStartupState hello_state;
    hello_state.consume(mutated_hello, &error);

    workerlet::protocol::Frame raw_hello;
    raw_hello.version = version;
    raw_hello.type = workerlet::protocol::kHello;
    raw_hello.flags = size == 0 ? 0 : data[0];
    raw_hello.request_id = size < 2 ? 0 : data[1];
    assign_payload(&raw_hello, data, size);
    workerlet::WorkerStartupState raw_hello_state;
    raw_hello_state.consume(raw_hello, &error);

    if ((capabilities & workerlet::protocol::kCapInspector) != 0) {
        workerlet::protocol::Frame fuzzed_inspector_cfg;
        fuzzed_inspector_cfg.version = version;
        fuzzed_inspector_cfg.type = workerlet::protocol::kInspectorConfig;
        fuzzed_inspector_cfg.flags = 0;
        fuzzed_inspector_cfg.request_id = 0;
        assign_payload(&fuzzed_inspector_cfg, data, size);
        workerlet::WorkerStartupState inspector_cfg_state;
        if (inspector_cfg_state.consume(valid_hello(version, capabilities), &error)) {
            inspector_cfg_state.consume(fuzzed_inspector_cfg, &error);
        }
    }

    workerlet::protocol::Frame bundle;
    bundle.version = version;
    bundle.type = workerlet::protocol::kLoadBundle;
    bundle.flags = size == 0
                       ? 0
                       : static_cast<uint32_t>(data[0] & (workerlet::protocol::kFlagStart |
                                                          workerlet::protocol::kFlagEnd |
                                                          workerlet::protocol::kFlagBundleName));
    bundle.request_id = size < 2 ? 0 : data[1];
    assign_payload(&bundle, data, size);
    workerlet::WorkerStartupState bundle_state;
    initialize(&bundle_state, version, capabilities);
    bundle_state.consume(bundle, &error);

    bundle.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd |
                   workerlet::protocol::kFlagBundleName;
    bundle.request_id = 0;
    workerlet::WorkerStartupState named_state;
    initialize(&named_state, version, capabilities);
    named_state.consume(bundle, &error);

    bundle.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    workerlet::WorkerStartupState raw_state;
    initialize(&raw_state, version, capabilities);
    if (!raw_state.consume(bundle, &error) || !raw_state.bundle_complete() ||
        raw_state.bundle().size() != size) {
        std::abort();
    }
}

void exercise_request(const uint8_t* data, size_t size) {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kRequestHead;
    frame.flags = 0;
    frame.request_id = 1;
    assign_payload(&frame, data, size);
    workerlet::WorkerRequestHead request;
    std::string error;
    workerlet::decode_worker_request_head(frame, workerlet::protocol::kMaxPayloadSize, &request,
                                          &error);

    workerlet::protocol::Frame structured;
    structured.type = workerlet::protocol::kRequestHead;
    structured.flags = 0;
    structured.request_id = 1;
    const char method[] = "POST";
    workerlet::protocol::append_u16(&structured.payload, sizeof(method) - 1);
    structured.payload.insert(structured.payload.end(), method, method + sizeof(method) - 1);
    const size_t url_size = size < 128 ? size : 128;
    workerlet::protocol::append_u32(&structured.payload, static_cast<uint32_t>(url_size + 1));
    structured.payload.push_back('/');
    for (size_t index = 0; index < url_size; ++index) {
        structured.payload.push_back(static_cast<uint8_t>('a' + data[index] % 26));
    }
    workerlet::protocol::append_u16(&structured.payload, 1);
    const char name[] = "x-fuzz";
    workerlet::protocol::append_u16(&structured.payload, sizeof(name) - 1);
    structured.payload.insert(structured.payload.end(), name, name + sizeof(name) - 1);
    workerlet::protocol::append_u32(&structured.payload, static_cast<uint32_t>(url_size));
    if (url_size != 0) {
        structured.payload.insert(structured.payload.end(), data, data + url_size);
    }
    if (!workerlet::decode_worker_request_head(structured, workerlet::protocol::kMaxPayloadSize,
                                               &request, &error)) {
        std::abort();
    }
}

void exercise_framing(const uint8_t* data, size_t size) {
    workerlet::protocol::Parser parser;
    workerlet::WorkerStartupState startup;
    size_t offset = 0;
    while (offset < size) {
        const size_t desired = 1 + static_cast<size_t>(data[offset] % 127);
        const size_t remaining = size - offset;
        const size_t chunk = desired < remaining ? desired : remaining;
        if (!parser.append(data + offset, chunk)) {
            return;
        }
        offset += chunk;
        for (;;) {
            workerlet::protocol::Frame frame;
            const workerlet::protocol::ParseResult result = parser.next(&frame);
            if (result == workerlet::protocol::kParseError) {
                return;
            }
            if (result == workerlet::protocol::kParseNeedMore) {
                break;
            }
            std::string error;
            if (!startup.bundle_complete()) {
                startup.consume(frame, &error);
            } else if (frame.type == workerlet::protocol::kRequestHead) {
                workerlet::WorkerRequestHead request;
                workerlet::decode_worker_request_head(frame, workerlet::protocol::kMaxPayloadSize,
                                                      &request, &error);
            }
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise_startup(data, size, workerlet::protocol::kVersion, 0);
    exercise_startup(data, size, workerlet::protocol::kVersion,
                     workerlet::protocol::kCapabilitiesKnownMask);
    exercise_request(data, size);
    exercise_framing(data, size);
    return 0;
}
