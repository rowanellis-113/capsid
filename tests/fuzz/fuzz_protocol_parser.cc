#include "common/protocol.h"

#include <stdint.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void check_round_trip(const workerlet::protocol::Frame& frame) {
    std::vector<uint8_t> encoded;
    if (!workerlet::protocol::encode_versioned(frame.version, frame, &encoded)) {
        std::abort();
    }
    workerlet::protocol::Parser parser;
    if (!parser.append(&encoded[0], encoded.size())) {
        std::abort();
    }
    workerlet::protocol::Frame decoded;
    if (parser.next(&decoded) != workerlet::protocol::kParseFrame ||
        decoded.version != frame.version || decoded.type != frame.type ||
        decoded.flags != frame.flags || decoded.request_id != frame.request_id ||
        decoded.payload != frame.payload ||
        parser.next(&decoded) != workerlet::protocol::kParseNeedMore) {
        std::abort();
    }
}

bool drain(workerlet::protocol::Parser* parser) {
    for (;;) {
        workerlet::protocol::Frame frame;
        const workerlet::protocol::ParseResult result = parser->next(&frame);
        if (result == workerlet::protocol::kParseFrame) {
            check_round_trip(frame);
            continue;
        }
        return result != workerlet::protocol::kParseError;
    }
}

void exercise_valid_frame(const uint8_t* data, size_t size, uint16_t version) {
    workerlet::protocol::Frame frame;
    frame.version = version;
    frame.type = workerlet::protocol::kRequestBody;
    frame.flags = 0;
    frame.request_id = size == 0 ? 1 : data[0];
    if (size != 0) {
        frame.payload.assign(data, data + size);
    }
    std::vector<uint8_t> encoded;
    if (!workerlet::protocol::encode_versioned(frame.version, frame, &encoded)) {
        std::abort();
    }

    workerlet::protocol::Parser parser;
    size_t offset = 0;
    while (offset < encoded.size()) {
        const size_t desired =
            1 + (offset < size ? static_cast<size_t>(data[offset] % 31) : offset % 31);
        const size_t remaining = encoded.size() - offset;
        const size_t chunk = desired < remaining ? desired : remaining;
        if (!parser.append(&encoded[offset], chunk)) {
            std::abort();
        }
        offset += chunk;
        if (!drain(&parser)) {
            std::abort();
        }
    }
}

} // namespace

void exercise_wire_version(const uint8_t* data, size_t size, uint16_t version) {
    workerlet::protocol::Parser parser;
    if (size == 0) {
        parser.append(NULL, 0);
        drain(&parser);
        exercise_valid_frame(data, size, version);
        return;
    }

    size_t offset = 0;
    while (offset < size) {
        const size_t chunk = 1 + static_cast<size_t>(data[offset] % 63);
        const size_t remaining = size - offset;
        const size_t actual = chunk < remaining ? chunk : remaining;
        if (!parser.append(data + offset, actual)) {
            break;
        }
        offset += actual;
        if (!drain(&parser)) {
            break;
        }
    }
    drain(&parser);
    exercise_valid_frame(data, size, version);
    return;
}

void exercise_inspector_codecs(const uint8_t* data, size_t size) {
    std::string err;

    workerlet::protocol::InspectorConfigPayload cfg;
    if (workerlet::protocol::decode_inspector_config(data, size, &cfg, &err)) {
        std::vector<uint8_t> reencoded;
        if (!workerlet::protocol::encode_inspector_config(cfg, &reencoded)) {
            std::abort();
        }
        workerlet::protocol::InspectorConfigPayload decoded2;
        if (!workerlet::protocol::decode_inspector_config(reencoded.data(), reencoded.size(),
                                                          &decoded2, &err) ||
            decoded2.app_mode != cfg.app_mode || decoded2.all_bindings != cfg.all_bindings ||
            decoded2.brk_binding_id != cfg.brk_binding_id ||
            decoded2.binding_filter != cfg.binding_filter) {
            std::abort();
        }
    }

    workerlet::protocol::InspectorControlPayload ctrl;
    if (workerlet::protocol::decode_inspector_control(data, size, &ctrl, &err)) {
        std::vector<uint8_t> reencoded;
        if (!workerlet::protocol::encode_inspector_control(ctrl, &reencoded)) {
            std::abort();
        }
        workerlet::protocol::InspectorControlPayload decoded2;
        if (!workerlet::protocol::decode_inspector_control(reencoded.data(), reencoded.size(),
                                                           &decoded2, &err) ||
            decoded2.op != ctrl.op || decoded2.conn_seq != ctrl.conn_seq ||
            decoded2.target_kind != ctrl.target_kind || decoded2.target_name != ctrl.target_name ||
            decoded2.target_uuid != ctrl.target_uuid || decoded2.pause_state != ctrl.pause_state ||
            decoded2.confirmed_capabilities != ctrl.confirmed_capabilities ||
            decoded2.ws_close_code != ctrl.ws_close_code ||
            decoded2.disconnect_reason != ctrl.disconnect_reason ||
            decoded2.cumulative_consumed_bytes != ctrl.cumulative_consumed_bytes ||
            decoded2.cumulative_consumed_frames != ctrl.cumulative_consumed_frames) {
            std::abort();
        }
    }

    uint32_t conn_seq = 0;
    const uint8_t* slice_data = NULL;
    size_t slice_size = 0;
    if (workerlet::protocol::decode_inspector_message_view(data, size, &conn_seq, &slice_data,
                                                           &slice_size, &err)) {
        std::vector<uint8_t> reencoded;
        if (!workerlet::protocol::encode_inspector_message(conn_seq, slice_data, slice_size,
                                                           &reencoded)) {
            std::abort();
        }
        uint32_t conn_seq2 = 0;
        const uint8_t* slice_data2 = NULL;
        size_t slice_size2 = 0;
        if (!workerlet::protocol::decode_inspector_message_view(
                reencoded.data(), reencoded.size(), &conn_seq2, &slice_data2, &slice_size2, &err) ||
            conn_seq2 != conn_seq || slice_size2 != slice_size ||
            (slice_size != 0 && std::memcmp(slice_data, slice_data2, slice_size) != 0)) {
            std::abort();
        }
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    // In particular, v4 seeds must reach payload validation before rejection.
    exercise_wire_version(data, size, workerlet::protocol::kVersion);
    exercise_inspector_codecs(data, size);
    return 0;
}
