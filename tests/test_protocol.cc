#include "common/protocol.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <type_traits>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void test_default_frame_is_empty() {
    // Debug STL may allocate bookkeeping. Construction must allow that
    // failure to propagate to the existing C ABI exception guards.
    static_assert(!std::is_nothrow_default_constructible<workerlet::protocol::Frame>::value,
                  "frame construction must preserve throwable allocation");
    workerlet::protocol::Frame frame;
    workerlet::protocol::Frame value_initialized{};
    require(frame.payload.empty() && value_initialized.payload.empty(),
            "both default construction forms produce an empty payload");
    require(frame.type == 0 && frame.flags == 0 && frame.request_id == 0 &&
                frame.version == workerlet::protocol::kVersion,
            "default frame uses the current wire version with empty metadata");
    frame.type = workerlet::protocol::kShutdown;
    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(frame, &wire), "empty frame encodes");
    require(wire.size() == workerlet::protocol::kHeaderSize, "empty frame adds no payload byte");
    workerlet::protocol::Parser parser;
    require(parser.append(wire.data(), wire.size()), "empty frame buffers");
    require(parser.next(&value_initialized) == workerlet::protocol::kParseFrame &&
                value_initialized.payload.empty(),
            "empty frame parses without a phantom byte");
}

void test_round_trip_one_byte_at_a_time() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kResponseBody;
    input.flags = 0;
    input.request_id = 0x0102030405060708ull;
    input.payload.assign(513, 0x5au);

    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(input, &wire), "frame encodes");
    require(wire.size() == workerlet::protocol::kHeaderSize + input.payload.size(), "wire size");
    require(wire[0] == 'W' && wire[1] == 'R' && wire[2] == 'T' && wire[3] == 'C', "wire magic");

    workerlet::protocol::Parser parser;
    workerlet::protocol::Frame output;
    for (size_t i = 0; i < wire.size(); ++i) {
        require(parser.append(&wire[i], 1), "parser accepts byte");
        const workerlet::protocol::ParseResult result = parser.next(&output);
        if (i + 1 < wire.size()) {
            require(result == workerlet::protocol::kParseNeedMore, "partial frame waits");
        } else {
            require(result == workerlet::protocol::kParseFrame, "complete frame emitted");
        }
    }

    require(output.type == input.type, "type round trips");
    require(output.flags == input.flags, "flags round trip");
    require(output.request_id == input.request_id, "request id round trips");
    require(output.payload == input.payload, "payload round trips");
}

void test_rejects_bad_magic() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kHello;
    input.flags = 0;
    input.request_id = 0;

    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(input, &wire), "hello encodes");
    wire[0] = 0;

    workerlet::protocol::Parser parser;
    workerlet::protocol::Frame output;
    require(parser.append(&wire[0], wire.size()), "bad wire accepted into buffer");
    require(parser.next(&output) == workerlet::protocol::kParseError, "bad magic rejected");
}

void test_rejects_oversized_payload_before_allocation() {
    std::vector<uint8_t> wire(workerlet::protocol::kHeaderSize, 0);
    wire[0] = 'W';
    wire[1] = 'R';
    wire[2] = 'T';
    wire[3] = 'C';
    wire[4] = 1;
    wire[6] = workerlet::protocol::kRequestBody;
    const uint32_t size = workerlet::protocol::kMaxPayloadSize + 1;
    wire[20] = static_cast<uint8_t>(size);
    wire[21] = static_cast<uint8_t>(size >> 8);
    wire[22] = static_cast<uint8_t>(size >> 16);
    wire[23] = static_cast<uint8_t>(size >> 24);

    workerlet::protocol::Parser parser;
    workerlet::protocol::Frame output;
    require(parser.append(&wire[0], wire.size()), "oversized header buffered");
    require(parser.next(&output) == workerlet::protocol::kParseError, "oversized payload rejected");
}

void test_accepts_multiple_coalesced_frames() {
    workerlet::protocol::Frame first;
    first.type = workerlet::protocol::kRequestBody;
    first.flags = 0;
    first.request_id = 41;
    first.payload.assign(workerlet::protocol::kMaxPayloadSize, 0x41);

    workerlet::protocol::Frame second = first;
    second.request_id = 42;
    second.payload.assign(workerlet::protocol::kMaxPayloadSize, 0x42);

    std::vector<uint8_t> first_wire;
    std::vector<uint8_t> second_wire;
    require(workerlet::protocol::encode(first, &first_wire), "first frame encodes");
    require(workerlet::protocol::encode(second, &second_wire), "second frame encodes");
    first_wire.insert(first_wire.end(), second_wire.begin(), second_wire.end());

    workerlet::protocol::Parser parser;
    require(parser.append(&first_wire[0], first_wire.size()), "coalesced frames buffered");

    workerlet::protocol::Frame output;
    require(parser.next(&output) == workerlet::protocol::kParseFrame, "first frame emitted");
    require(output.request_id == 41 && output.payload == first.payload, "first frame intact");
    require(parser.next(&output) == workerlet::protocol::kParseFrame, "second frame emitted");
    require(output.request_id == 42 && output.payload == second.payload, "second frame intact");
    require(parser.next(&output) == workerlet::protocol::kParseNeedMore, "parser drained");
}

void test_append_encoded_preserves_prefix_and_rejects_transactionally() {
    const uint8_t payload[] = {0x10, 0x20, 0x30, 0x40};
    std::vector<uint8_t> wire(3, 0xa5);
    require(workerlet::protocol::append_encoded(workerlet::protocol::kResponseBody, 0, 73, payload,
                                                sizeof(payload), &wire),
            "frame appends directly");
    require(wire.size() == 3 + workerlet::protocol::kHeaderSize + sizeof(payload),
            "direct append size");
    require(wire[0] == 0xa5 && wire[1] == 0xa5 && wire[2] == 0xa5,
            "direct append preserves prefix");

    workerlet::protocol::Parser parser;
    require(parser.append(&wire[3], wire.size() - 3), "directly appended frame buffered");
    workerlet::protocol::Frame decoded;
    require(parser.next(&decoded) == workerlet::protocol::kParseFrame,
            "directly appended frame parses");
    require(decoded.request_id == 73 &&
                decoded.payload == std::vector<uint8_t>(payload, payload + sizeof(payload)),
            "directly appended frame is intact");

    const size_t before = wire.size();
    require(!workerlet::protocol::append_encoded(workerlet::protocol::kResponseBody, 1, 73, payload,
                                                 sizeof(payload), &wire),
            "invalid direct append rejected");
    require(wire.size() == before, "rejected append does not mutate output");
}

void test_parser_can_decode_into_reusable_payload_storage() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kResponseBody;
    input.flags = 0;
    input.request_id = 91;
    input.payload.assign(4096, 0x6b);
    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(input, &wire), "reusable payload frame encodes");

    workerlet::protocol::Parser parser;
    require(parser.append(&wire[0], wire.size()), "reusable payload frame buffered");
    workerlet::protocol::Frame metadata;
    std::vector<uint8_t> payload;
    payload.reserve(8192);
    const size_t capacity = payload.capacity();
    require(parser.next(&metadata, &payload) == workerlet::protocol::kParseFrame,
            "parser emits into reusable payload");
    require(metadata.payload.empty(), "metadata frame does not duplicate payload");
    require(payload == input.payload, "reusable payload is intact");
    require(payload.capacity() == capacity, "reusable payload capacity is retained");
}

void test_u64_wire_value_round_trips() {
    const uint64_t expected = 0xfedcba9876543210ull;
    std::vector<uint8_t> wire;
    workerlet::protocol::append_u64(&wire, expected);
    require(wire.size() == 8, "u64 wire size");

    const uint8_t* cursor = &wire[0];
    const uint8_t* end = cursor + wire.size();
    uint64_t actual = 0;
    require(workerlet::protocol::read_u64(&cursor, end, &actual), "u64 decodes");
    require(actual == expected && cursor == end, "u64 round trips");
}

void test_rejects_unknown_flags() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kRequestHead;
    input.flags = 0x80000000u;
    input.request_id = 1;

    std::vector<uint8_t> wire;
    require(!workerlet::protocol::encode(input, &wire), "unknown frame flags rejected");
}

void test_fixed_response_head_flag() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kResponseHead;
    input.flags = workerlet::protocol::kFlagResponseFixedBody;
    input.request_id = 17;
    workerlet::protocol::append_u16(&input.payload, 200);
    workerlet::protocol::append_u32(&input.payload, 4096);

    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(input, &wire), "fixed response-head flag accepted");
    input.flags |= 2u;
    require(!workerlet::protocol::encode(input, &wire), "unknown response-head flag rejected");
}

void test_ready_sandbox_feature_flags() {
    workerlet::protocol::Frame ready;
    ready.type = workerlet::protocol::kReady;
    ready.flags = workerlet::protocol::kReadySandboxFeatureMask;
    ready.request_id = 0;

    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(ready, &wire),
            "known READY sandbox feature flags accepted");
    ready.flags |= (workerlet::protocol::kReadySandboxFeatureMask + 1u);
    require(!workerlet::protocol::encode(ready, &wire),
            "unknown READY sandbox feature flags rejected");
}

void test_bundle_name_flag_requires_start() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kLoadBundle;
    input.flags = workerlet::protocol::kFlagBundleName;
    input.request_id = 0;

    std::vector<uint8_t> wire;
    require(!workerlet::protocol::encode(input, &wire), "bundle name flag without start rejected");
    input.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagBundleName;
    require(workerlet::protocol::encode(input, &wire), "bundle name flag with start accepted");
}

void test_trusted_bytecode_flag_requires_start() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kLoadBundle;
    input.flags = workerlet::protocol::kFlagTrustedBytecode;
    input.request_id = 0;

    std::vector<uint8_t> wire;
    require(!workerlet::protocol::encode(input, &wire),
            "trusted bytecode flag without start rejected");
    input.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd |
                  workerlet::protocol::kFlagTrustedBytecode;
    require(workerlet::protocol::encode(input, &wire), "trusted bytecode flag with start accepted");
}

void test_load_binding_frame_type() {
    workerlet::protocol::Frame input;
    input.type = workerlet::protocol::kLoadBinding;
    input.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    input.request_id = 0;
    input.payload.assign(100, 0x5a);

    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(input, &wire), "LOAD_BINDING frame encodes");

    workerlet::protocol::Parser parser;
    workerlet::protocol::Frame output;
    require(parser.append(wire.data(), wire.size()), "parser accepts LOAD_BINDING wire");
    require(parser.next(&output) == workerlet::protocol::kParseFrame, "LOAD_BINDING frame parses");
    require(output.type == workerlet::protocol::kLoadBinding && output.flags == input.flags &&
                output.request_id == 0 && output.payload == input.payload,
            "LOAD_BINDING frame round-trips");

    // LOAD_BINDING frames carry only the start/end chunk flags; the bundle
    // name and trusted-bytecode flags stay bundle-only.
    workerlet::protocol::Frame bad = input;
    bad.flags = workerlet::protocol::kFlagBundleName;
    require(!workerlet::protocol::encode(bad, &wire),
            "LOAD_BINDING with a bundle name flag rejected");
    bad.flags = workerlet::protocol::kFlagTrustedBytecode;
    require(!workerlet::protocol::encode(bad, &wire),
            "LOAD_BINDING with a trusted-bytecode flag rejected");
    bad.flags = 0;
    require(workerlet::protocol::encode(bad, &wire), "mid-sequence LOAD_BINDING frame encodes");
}

void test_rejects_null_append() {
    workerlet::protocol::Parser parser;
    require(!parser.append(NULL, 1), "null parser input rejected");
}

void test_rejects_unknown_type_and_version() {
    workerlet::protocol::Frame frame;
    frame.type = 999;
    frame.flags = 0;
    frame.request_id = 0;
    std::vector<uint8_t> wire;
    require(!workerlet::protocol::encode(frame, &wire), "unknown type does not encode");

    frame.type = workerlet::protocol::kHello;
    require(workerlet::protocol::encode(frame, &wire), "hello encodes");
    const uint16_t unknown_version = static_cast<uint16_t>(workerlet::protocol::kVersion + 1);
    wire[4] = static_cast<uint8_t>(unknown_version);
    wire[5] = static_cast<uint8_t>(unknown_version >> 8);
    workerlet::protocol::Parser parser;
    require(parser.append(&wire[0], wire.size()), "bad version buffered");
    require(parser.next(&frame) == workerlet::protocol::kParseError,
            "unknown protocol version rejected");
}

void test_memory_metrics_frame_types() {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kMemoryMetricsRequest;
    frame.flags = 0;
    frame.request_id = 0;
    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(frame, &wire), "memory metrics request encodes");
    frame.type = workerlet::protocol::kMemoryMetricsResponse;
    workerlet::protocol::append_u32(&frame.payload, 1);
    require(workerlet::protocol::encode(frame, &wire), "memory metrics response encodes");
    frame.flags = 1;
    require(!workerlet::protocol::encode(frame, &wire), "memory metrics flags rejected");
}

void test_enforces_total_parser_buffer_limit() {
    std::vector<uint8_t> oversized(workerlet::protocol::kMaxBufferedBytes + 1, 0);
    workerlet::protocol::Parser parser;
    require(!parser.append(&oversized[0], oversized.size()), "total parser buffer limit enforced");
}

void test_connection_lifetime_wire() {
    namespace p = workerlet::protocol;
    require(p::capabilities_satisfy_closure(127), "previous capability closure remains valid");
    require(p::capabilities_satisfy_closure(155) && p::capabilities_satisfy_closure(251),
            "lifetime capability closure");
    require(
        p::capabilities_satisfy_closure(p::kCapNodejsCompat) &&
            p::capabilities_satisfy_closure(p::kCapModuleWorker | p::kCapServiceWorker) &&
            !p::capabilities_satisfy_closure(p::kCapServiceWorker),
        "v0.7.0 compatibility capability bits enforce Module Worker dependency for service_worker");
    require(!p::capabilities_satisfy_closure(128) && !p::capabilities_satisfy_closure(139) &&
                !p::capabilities_satisfy_closure(153) && !p::capabilities_satisfy_closure(8192),
            "lifetime dependencies and unknown bit rejected");
    p::ConnectionLifetimePayload value;
    value.channel_id = 0x04030201;
    value.retained = 1;
    std::vector<uint8_t> bytes;
    require(p::encode_connection_lifetime(value, &bytes), "lifetime payload encodes");
    require(bytes == std::vector<uint8_t>({1, 2, 3, 4, 1, 0, 0, 0}),
            "literal lifetime payload bytes");
    p::ConnectionLifetimePayload decoded;
    std::string error;
    require(p::decode_connection_lifetime(bytes.data(), bytes.size(), &decoded, &error) &&
                decoded.channel_id == value.channel_id && decoded.retained == 1,
            "lifetime payload decodes");
    for (size_t size = 0; size < 8; ++size)
        require(!p::decode_connection_lifetime(bytes.data(), size, &decoded, &error),
                "every truncated lifetime payload rejected");
    bytes.push_back(0);
    require(!p::decode_connection_lifetime(bytes.data(), bytes.size(), &decoded, &error),
            "extra lifetime byte rejected");
    bytes.pop_back();
    bytes[4] = 2;
    require(!p::decode_connection_lifetime(bytes.data(), bytes.size(), &decoded, &error),
            "non-boolean lifetime state rejected");
    value.channel_id = 0;
    require(!p::encode_connection_lifetime(value, &bytes), "zero lifetime channel refused");
    value.channel_id = 1;
    value.retained = 2;
    require(!p::encode_connection_lifetime(value, &bytes), "invalid lifetime state refused");
    value.retained = 0;
    require(p::encode_connection_lifetime(value, &bytes), "release payload encodes");
    p::Frame frame;
    frame.version = 4;
    frame.type = p::kConnectionLifetime;
    frame.payload = bytes;
    std::vector<uint8_t> wire;
    require(p::encode_versioned(4, frame, &wire), "v4 lifetime frame encodes");
    p::Parser v4;
    p::Frame output;
    require(v4.append(wire.data(), wire.size()) && v4.next(&output) == p::kParseFrame &&
                output.type == 28,
            "v4 lifetime frame parses");
    require(p::encode(frame, &wire), "default encoder emits lifetime frames");
    require(!p::encode_versioned(3, frame, &wire), "v3 never encodes lifetime frame");
    frame.flags = 1;
    require(!p::encode_versioned(4, frame, &wire), "lifetime flags rejected");
    frame.flags = 0;
    frame.request_id = 1;
    require(!p::encode_versioned(4, frame, &wire),
            "lifetime cannot borrow request header identity");
}

void test_append_encoded_scatter() {
    namespace p = workerlet::protocol;
    const std::vector<uint8_t> kPrefix = {0x2a, 0x7f};

    // Multi-span v4 equivalence with append_encoded_versioned across lengths and step sizes.
    {
        const uint16_t version = p::kVersion;
        for (size_t length :
             {size_t{0}, size_t{1}, size_t{31}, size_t{257}, size_t{8192}, size_t{65536}}) {
            std::vector<uint8_t> body(length);
            for (size_t i = 0; i < length; ++i) {
                body[i] = static_cast<uint8_t>(i * 13);
            }
            for (size_t step : {size_t{1}, size_t{17}, size_t{4096}, size_t{65536}}) {
                std::vector<p::PayloadSpan> parts;
                parts.push_back(p::PayloadSpan{NULL, 0});
                for (size_t i = 0; i < length; i += step) {
                    parts.push_back(p::PayloadSpan{body.data() + i, std::min(step, length - i)});
                }
                parts.push_back(p::PayloadSpan{NULL, 0});

                std::vector<uint8_t> contiguous = kPrefix;
                std::vector<uint8_t> scatter = kPrefix;
                require(p::append_encoded_versioned(version, p::kResponseBody, 0, 7, body.data(),
                                                    length, &contiguous),
                        "contiguous reference frame encodes");
                require(p::append_encoded_scatter_versioned(version, p::kResponseBody, 0, 7,
                                                            parts.data(), parts.size(), length,
                                                            &scatter),
                        "scatter frame encodes");
                require(contiguous == scatter, "scatter output matches contiguous frame bytes");
            }
        }
    }

    // Null spans with span_count == 0 and total_payload_size == 0 encodes a valid 0-byte frame.
    {
        std::vector<uint8_t> contiguous = kPrefix;
        std::vector<uint8_t> scatter = kPrefix;
        require(
            p::append_encoded_versioned(p::kVersion, p::kResponseBody, 0, 7, NULL, 0, &contiguous),
            "contiguous 0-byte frame encodes");
        require(p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7, NULL, 0, 0,
                                                    &scatter),
                "null 0-span 0-byte scatter frame encodes");
        require(contiguous == scatter, "null 0-span matches contiguous 0-byte frame");
    }

    // F3 regression: spans == nullptr with span_count > 0 and total_payload_size == 0 must reject
    // transactionally without dereferencing spans or mutating output.
    {
        const uint16_t version = p::kVersion;
        std::vector<uint8_t> wire = kPrefix;
        require(!p::append_encoded_scatter_versioned(version, p::kResponseBody, 0, 7, NULL, 2, 0,
                                                     &wire),
                "null spans with non-zero span_count rejected");
        require(wire == kPrefix, "null spans rejection preserves prefix");
    }

    const uint8_t sample[4] = {1, 2, 3, 4};
    {
        std::vector<uint8_t> wire = kPrefix;
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7, NULL, 1,
                                                     4, &wire) &&
                    wire == kPrefix,
                "null spans with non-zero payload rejected");
        const p::PayloadSpan empty_span{sample, 4};
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7,
                                                     &empty_span, 0, 4, &wire) &&
                    wire == kPrefix,
                "zero span_count with non-zero payload rejected");
    }
    {
        std::vector<uint8_t> wire = kPrefix;
        const p::PayloadSpan bad_data{NULL, 3};
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7, &bad_data,
                                                     1, 3, &wire) &&
                    wire == kPrefix,
                "null span data with non-zero size rejected");
    }
    {
        std::vector<uint8_t> wire = kPrefix;
        const p::PayloadSpan two_bytes{sample, 2};
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7,
                                                     &two_bytes, 1, 4, &wire) &&
                    wire == kPrefix,
                "under-summed spans rejected");
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7,
                                                     &two_bytes, 1, 1, &wire) &&
                    wire == kPrefix,
                "over-summed spans rejected");
    }
    {
        std::vector<uint8_t> wire = kPrefix;
        const p::PayloadSpan overflow_spans[2] = {
            {sample, 4},
            {sample, std::numeric_limits<size_t>::max()},
        };
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7,
                                                     overflow_spans, 2, 4, &wire) &&
                    wire == kPrefix,
                "size_t overflow in span sum rejected");
    }
    {
        std::vector<uint8_t> wire = kPrefix;
        const p::PayloadSpan one_span{sample, 4};
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7, &one_span,
                                                     1, p::kMaxPayloadSize + 1, &wire) &&
                    wire == kPrefix,
                "oversized total_payload_size rejected");
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0, 7, &one_span,
                                                     1, 4, NULL),
                "null output rejected");
        require(!p::append_encoded_scatter_versioned(p::kVersion + 10, p::kResponseBody, 0, 7,
                                                     &one_span, 1, 4, &wire) &&
                    wire == kPrefix,
                "invalid version rejected");
        require(
            !p::append_encoded_scatter_versioned(p::kVersion, 999, 0, 7, &one_span, 1, 4, &wire) &&
                wire == kPrefix,
            "invalid type rejected");
        require(!p::append_encoded_scatter_versioned(p::kVersion, p::kResponseBody, 0xffu, 7,
                                                     &one_span, 1, 4, &wire) &&
                    wire == kPrefix,
                "invalid flags rejected");
    }
}

void test_bulk_little_endian_store_and_append() {
    namespace p = workerlet::protocol;
    std::vector<uint8_t> buf = {0xaa, 0xbb};
    p::append_u16(&buf, 0x0102u);
    p::append_u32(&buf, 0x03040506u);
    p::append_u64(&buf, 0x0708090a0b0c0d0eULL);
    p::append_u16(&buf, std::numeric_limits<uint16_t>::max());
    p::append_u32(&buf, std::numeric_limits<uint32_t>::max());
    p::append_u64(&buf, std::numeric_limits<uint64_t>::max());
    const uint8_t expected_bytes[] = {
        0xaa, 0xbb,                                     // preserved prefix
        0x02, 0x01,                                     // u16 LE
        0x06, 0x05, 0x04, 0x03,                         // u32 LE
        0x0e, 0x0d, 0x0c, 0x0b, 0x0a, 0x09, 0x08, 0x07, // u64 LE
        0xff, 0xff,                                     // u16 max
        0xff, 0xff, 0xff, 0xff,                         // u32 max
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // u64 max
    };
    require(buf.size() == sizeof(expected_bytes) &&
                std::memcmp(buf.data(), expected_bytes, sizeof(expected_bytes)) == 0,
            "append_u16/u32/u64 exact little-endian wire layout");

    const uint8_t* cursor = buf.data() + 2;
    const uint8_t* end = buf.data() + buf.size();
    uint16_t v16 = 0, m16 = 0;
    uint32_t v32 = 0, m32 = 0;
    uint64_t v64 = 0, m64 = 0;
    require(p::read_u16(&cursor, end, &v16) && v16 == 0x0102u && p::read_u32(&cursor, end, &v32) &&
                v32 == 0x03040506u && p::read_u64(&cursor, end, &v64) &&
                v64 == 0x0708090a0b0c0d0eULL && p::read_u16(&cursor, end, &m16) &&
                m16 == std::numeric_limits<uint16_t>::max() && p::read_u32(&cursor, end, &m32) &&
                m32 == std::numeric_limits<uint32_t>::max() && p::read_u64(&cursor, end, &m64) &&
                m64 == std::numeric_limits<uint64_t>::max() && cursor == end,
            "bulk append_u* round-trips through read_u*");

    // Verify store_frame_header matches append_encoded_versioned byte-for-byte.
    uint8_t hdr[p::kHeaderSize];
    p::store_frame_header(hdr, p::kVersion, p::kResponseBody, 0, 0x1122334455667788ULL, 5u);
    const uint8_t payload[5] = {'h', 'e', 'l', 'l', 'o'};
    std::vector<uint8_t> encoded;
    require(p::append_encoded_versioned(p::kVersion, p::kResponseBody, 0, 0x1122334455667788ULL,
                                        payload, sizeof(payload), &encoded),
            "append_encoded_versioned succeeds");
    require(encoded.size() == p::kHeaderSize + sizeof(payload) &&
                std::memcmp(encoded.data(), hdr, p::kHeaderSize) == 0 &&
                std::memcmp(encoded.data() + p::kHeaderSize, payload, sizeof(payload)) == 0,
            "store_frame_header matches append_encoded_versioned wire header");
    p::Parser parser;
    p::Frame parsed;
    require(parser.append(encoded.data(), encoded.size()) && parser.next(&parsed) == p::kParseFrame,
            "encoded frame parses");
    require(parsed.type == p::kResponseBody && parsed.request_id == 0x1122334455667788ULL &&
                parsed.payload.size() == 5 && std::memcmp(parsed.payload.data(), payload, 5) == 0,
            "encoded frame round-trips exact request_id and payload");
}

void test_inspector_wire_vectors_and_codecs() {
    namespace p = workerlet::protocol;
    require(p::kCapInspector == 256u, "kCapInspector is bit 8");
    require(p::capabilities_satisfy_closure(p::kCapInspector),
            "kCapInspector satisfies capability closure standalone");
    require(p::capabilities_satisfy_closure(p::kCapabilitiesKnownMask),
            "full known capability mask satisfies closure");

    // Vector 1 (single-worker-cdp.md §7.3.3): kInspectorMessage = 31, flags = 3,
    // target_id = 0, conn_seq = 1, JSON '{"id":1,"method":"Debugger.resume"}' (35 bytes).
    {
        const uint8_t kExpectedVector1[63] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x1f, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x00, 0x00, 0x00, 0x01, 0x00,
            0x00, 0x00, 0x7b, 0x22, 0x69, 0x64, 0x22, 0x3a, 0x31, 0x2c, 0x22, 0x6d, 0x65,
            0x74, 0x68, 0x6f, 0x64, 0x22, 0x3a, 0x22, 0x44, 0x65, 0x62, 0x75, 0x67, 0x67,
            0x65, 0x72, 0x2e, 0x72, 0x65, 0x73, 0x75, 0x6d, 0x65, 0x22, 0x7d,
        };
        const char kJson[] = "{\"id\":1,\"method\":\"Debugger.resume\"}";
        p::Frame f;
        f.type = p::kInspectorMessage;
        f.flags = p::kFlagStart | p::kFlagEnd;
        f.request_id = 0;
        require(p::encode_inspector_message(1u, reinterpret_cast<const uint8_t*>(kJson),
                                            sizeof(kJson) - 1, &f.payload),
                "vector 1 payload encodes");
        std::vector<uint8_t> wire;
        require(p::encode(f, &wire), "vector 1 frame encodes");
        require(wire.size() == sizeof(kExpectedVector1) &&
                    std::memcmp(wire.data(), kExpectedVector1, sizeof(kExpectedVector1)) == 0,
                "vector 1 matches normative wire bytes");

        p::Parser parser;
        p::Frame parsed;
        require(parser.append(kExpectedVector1, sizeof(kExpectedVector1)) &&
                    parser.next(&parsed) == p::kParseFrame,
                "vector 1 parses");
        uint32_t seq = 0;
        const uint8_t* slice = NULL;
        size_t slice_len = 0;
        std::string err;
        require(p::decode_inspector_message_view(parsed.payload.data(), parsed.payload.size(), &seq,
                                                 &slice, &slice_len, &err) &&
                    seq == 1u && slice_len == sizeof(kJson) - 1 &&
                    std::memcmp(slice, kJson, slice_len) == 0,
                "vector 1 decodes exact conn_seq and JSON slice");
    }

    // Vector 2 (§7.3.3): kInspectorControl = 30, op = 14 (kRuntimeConsumptionAck),
    // bytes = 1048576 (0x100000), frames = 128 (0x80), payload_len = 17, total 41 bytes.
    {
        const uint8_t kExpectedVector2[41] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x10,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        p::InspectorControlPayload ctrl;
        ctrl.op = p::kInspectorOpRuntimeConsumptionAck;
        ctrl.cumulative_consumed_bytes = 1048576ull;
        ctrl.cumulative_consumed_frames = 128ull;
        p::Frame f;
        f.type = p::kInspectorControl;
        f.flags = 0;
        f.request_id = 0;
        require(p::encode_inspector_control(ctrl, &f.payload), "vector 2 payload encodes");
        std::vector<uint8_t> wire;
        require(p::encode(f, &wire), "vector 2 frame encodes");
        require(wire.size() == sizeof(kExpectedVector2) &&
                    std::memcmp(wire.data(), kExpectedVector2, sizeof(kExpectedVector2)) == 0,
                "vector 2 matches normative wire bytes");

        p::Parser parser;
        p::Frame parsed;
        require(parser.append(kExpectedVector2, sizeof(kExpectedVector2)) &&
                    parser.next(&parsed) == p::kParseFrame,
                "vector 2 parses");
        p::InspectorControlPayload out;
        std::string err;
        require(
            p::decode_inspector_control(parsed.payload.data(), parsed.payload.size(), &out, &err) &&
                out.op == p::kInspectorOpRuntimeConsumptionAck &&
                out.cumulative_consumed_bytes == 1048576ull &&
                out.cumulative_consumed_frames == 128ull,
            "vector 2 decodes exact consumption ack");
    }

    // Vector 3 (§7.3.3): kInspectorControl = 30, op = 13 (kRequestTargetDisconnect),
    // target_id = 2, conn_seq = 5, ws_close_code = 1013 (0x03f5), reason = "inbox full".
    {
        const uint8_t kExpectedVector3[43] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13, 0x00,
            0x00, 0x00, 0x0d, 0x05, 0x00, 0x00, 0x00, 0xf5, 0x03, 0x0a, 0x00,
            0x69, 0x6e, 0x62, 0x6f, 0x78, 0x20, 0x66, 0x75, 0x6c, 0x6c,
        };
        p::InspectorControlPayload ctrl;
        ctrl.op = p::kInspectorOpRequestTargetDisconnect;
        ctrl.conn_seq = 5u;
        ctrl.ws_close_code = 1013u;
        ctrl.disconnect_reason = "inbox full";
        p::Frame f;
        f.type = p::kInspectorControl;
        f.flags = 0;
        f.request_id = 2u;
        require(p::encode_inspector_control(ctrl, &f.payload), "vector 3 payload encodes");
        std::vector<uint8_t> wire;
        require(p::encode(f, &wire), "vector 3 frame encodes");
        require(wire.size() == sizeof(kExpectedVector3) &&
                    std::memcmp(wire.data(), kExpectedVector3, sizeof(kExpectedVector3)) == 0,
                "vector 3 matches normative wire bytes");

        p::Parser parser;
        p::Frame parsed;
        require(parser.append(kExpectedVector3, sizeof(kExpectedVector3)) &&
                    parser.next(&parsed) == p::kParseFrame,
                "vector 3 parses");
        p::InspectorControlPayload out;
        std::string err;
        require(parsed.request_id == 2u &&
                    p::decode_inspector_control(parsed.payload.data(), parsed.payload.size(), &out,
                                                &err) &&
                    out.op == p::kInspectorOpRequestTargetDisconnect && out.conn_seq == 5u &&
                    out.ws_close_code == 1013u && out.disconnect_reason == "inbox full",
                "vector 3 decodes exact target disconnect");
    }

    // Vector 4 (§7.3.3): kInspectorControl = 30, op = 5 (kShutdownPrepare), payload_len = 1.
    {
        const uint8_t kExpectedVector4[25] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x05,
        };
        p::InspectorControlPayload ctrl;
        ctrl.op = p::kInspectorOpShutdownPrepare;
        p::Frame f;
        f.type = p::kInspectorControl;
        f.flags = 0;
        f.request_id = 0;
        require(p::encode_inspector_control(ctrl, &f.payload), "vector 4 payload encodes");
        std::vector<uint8_t> wire;
        require(p::encode(f, &wire), "vector 4 frame encodes");
        require(wire.size() == sizeof(kExpectedVector4) &&
                    std::memcmp(wire.data(), kExpectedVector4, sizeof(kExpectedVector4)) == 0,
                "vector 4 matches normative wire bytes");

        p::Parser parser;
        p::Frame parsed;
        require(parser.append(kExpectedVector4, sizeof(kExpectedVector4)) &&
                    parser.next(&parsed) == p::kParseFrame,
                "vector 4 parses");
        p::InspectorControlPayload out;
        std::string err;
        require(
            p::decode_inspector_control(parsed.payload.data(), parsed.payload.size(), &out, &err) &&
                out.op == p::kInspectorOpShutdownPrepare,
            "vector 4 decodes exact shutdown prepare");
    }

    // InspectorConfig (29) round-trip + negative bounds.
    {
        p::InspectorConfigPayload cfg;
        cfg.app_mode = p::kInspectorAppBrk;
        cfg.all_bindings = 0;
        cfg.brk_binding_id = "auth";
        cfg.binding_filter = {"auth", "kv"};
        std::vector<uint8_t> payload;
        require(p::encode_inspector_config(cfg, &payload), "inspector config encodes");
        require(payload.size() == 6u + 4u + (2u + 4u) + (2u + 2u), "inspector config exact size");
        p::InspectorConfigPayload decoded;
        std::string err;
        require(p::decode_inspector_config(payload.data(), payload.size(), &decoded, &err) &&
                    decoded.app_mode == p::kInspectorAppBrk && decoded.all_bindings == 0 &&
                    decoded.brk_binding_id == "auth" &&
                    decoded.binding_filter == cfg.binding_filter,
                "inspector config round-trips");
        // Reject bad mode, trailing byte, empty filter entry.
        payload[0] = 0;
        require(!p::decode_inspector_config(payload.data(), payload.size(), &decoded, &err),
                "rejects app_mode=0");
        payload[0] = p::kInspectorAppRun;
        payload.push_back(0);
        require(!p::decode_inspector_config(payload.data(), payload.size(), &decoded, &err),
                "rejects trailing config byte");
    }

    // TargetRegistered (op=10), PauseStateChanged (op=11), InspectorReady (op=12), and negative
    // checks for zero-byte InspectorMessage slice, conn_seq=0, bad UUIDv4, and invalid UTF-8.
    {
        p::InspectorControlPayload reg;
        reg.op = p::kInspectorOpTargetRegistered;
        reg.target_kind = p::kInspectorTargetBinding;
        reg.target_name = "kv";
        reg.target_uuid = "123e4567-e89b-42d3-a456-426614174000";
        std::vector<uint8_t> payload;
        require(p::encode_inspector_control(reg, &payload) && payload.size() == 6u + 2u + 36u,
                "op=10 encodes exact length");
        p::InspectorControlPayload out;
        std::string err;
        require(p::decode_inspector_control(payload.data(), payload.size(), &out, &err) &&
                    out.target_kind == p::kInspectorTargetBinding && out.target_name == "kv" &&
                    out.target_uuid == reg.target_uuid,
                "op=10 round-trips");
        reg.target_uuid[14] = '3'; // not UUIDv4
        require(!p::encode_inspector_control(reg, &payload), "rejects non-v4 UUID");

        // RequestTerminated (op=15): exact 9-byte payload, non-zero request_id.
        p::InspectorControlPayload term;
        term.op = p::kInspectorOpRequestTerminated;
        term.terminated_request_id = 42u;
        require(p::encode_inspector_control(term, &payload) && payload.size() == 9u,
                "op=15 encodes exact 9-byte payload");
        require(p::decode_inspector_control(payload.data(), payload.size(), &out, &err) &&
                    out.op == p::kInspectorOpRequestTerminated && out.terminated_request_id == 42u,
                "op=15 round-trips exact terminated_request_id");
        term.terminated_request_id = 0u;
        require(!p::encode_inspector_control(term, &payload),
                "op=15 rejects terminated_request_id=0");
        const uint8_t zero_term[9] = {p::kInspectorOpRequestTerminated, 0, 0, 0, 0, 0, 0, 0, 0};
        require(!p::decode_inspector_control(zero_term, sizeof(zero_term), &out, &err),
                "op=15 decoder rejects terminated_request_id=0");
        require(!p::decode_inspector_control(zero_term, 8u, &out, &err),
                "op=15 decoder rejects truncated payload");

        // Zero-byte slice and conn_seq=0 forbidden in kInspectorMessage (31).
        const uint8_t one_byte = 'a';
        require(!p::encode_inspector_message(0u, &one_byte, 1u, &payload),
                "rejects conn_seq=0 in InspectorMessage");
        require(!p::encode_inspector_message(1u, &one_byte, 0u, &payload),
                "rejects zero-byte slice in InspectorMessage");
        const uint8_t four_bytes[4] = {1, 0, 0, 0};
        uint32_t seq = 0;
        const uint8_t* slice = NULL;
        size_t slice_len = 0;
        require(!p::decode_inspector_message_view(four_bytes, sizeof(four_bytes), &seq, &slice,
                                                  &slice_len, &err),
                "decoder rejects 4-byte empty-slice InspectorMessage");

        // Reject invalid flags on kInspectorConfig (29) / kInspectorControl (30) / kInspectorMessage (31).
        p::Frame bad;
        bad.type = p::kInspectorControl;
        bad.flags = 1u;
        bad.payload = {p::kInspectorOpShutdownPrepare};
        std::vector<uint8_t> wire;
        require(!p::encode(bad, &wire), "rejects nonzero flags on kInspectorControl");
        bad.type = p::kInspectorMessage;
        bad.flags = 4u;
        bad.payload = {1, 0, 0, 0, 'x'};
        require(!p::encode(bad, &wire), "rejects invalid flags on kInspectorMessage");

        // UTF-8 validator checks.
        const uint8_t valid_utf8[] = {0xe9, 0x9b, 0xaa, 0xf0, 0x9f, 0x98, 0x80};
        const uint8_t bad_surrogate[] = {0xed, 0xa0, 0x80};
        const uint8_t bad_overlong[] = {0xc0, 0xaf};
        require(p::is_valid_utf8(valid_utf8, sizeof(valid_utf8)), "accepts valid UTF-8");
        require(!p::is_valid_utf8(bad_surrogate, sizeof(bad_surrogate)), "rejects UTF-8 surrogate");
        require(!p::is_valid_utf8(bad_overlong, sizeof(bad_overlong)), "rejects overlong UTF-8");
    }
}
} // namespace

int main() {
    test_default_frame_is_empty();
    test_round_trip_one_byte_at_a_time();
    test_rejects_bad_magic();
    test_rejects_oversized_payload_before_allocation();
    test_accepts_multiple_coalesced_frames();
    test_append_encoded_preserves_prefix_and_rejects_transactionally();
    test_parser_can_decode_into_reusable_payload_storage();
    test_u64_wire_value_round_trips();
    test_rejects_unknown_flags();
    test_fixed_response_head_flag();
    test_ready_sandbox_feature_flags();
    test_bundle_name_flag_requires_start();
    test_trusted_bytecode_flag_requires_start();
    test_load_binding_frame_type();
    test_rejects_null_append();
    test_rejects_unknown_type_and_version();
    test_memory_metrics_frame_types();
    test_enforces_total_parser_buffer_limit();
    test_connection_lifetime_wire();
    test_append_encoded_scatter();
    test_bulk_little_endian_store_and_append();
    test_inspector_wire_vectors_and_codecs();
    return 0;
}
