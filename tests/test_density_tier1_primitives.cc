#include "common/bounded_id_set.h"
#include "common/capability_policy.h"
#include "common/egress_policy.h"
#include "common/ipc_validation.h"
#include "common/outbound_buffer.h"
#include "common/protocol.h"
#include "worker/worker_startup_policy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

namespace {

ssize_t sink_writer(const uint8_t* /*data*/, size_t size, void* opaque) {
    size_t* total = static_cast<size_t*>(opaque);
    *total += size;
    return static_cast<ssize_t>(size);
}

void test_bounded_id_set_growth_and_eviction() {
    workerlet::BoundedIdSet set;
    CHECK(set.size() == 0);
    CHECK(set.ring_capacity() == 0);
    CHECK(!set.contains(1));

    // First insert allocates compact kInitialCapacity (64 slots = 512 B).
    set.insert(1);
    CHECK(set.size() == 1);
    CHECK(set.ring_capacity() == workerlet::BoundedIdSet::kInitialCapacity);
    CHECK(set.contains(1));
    CHECK(!set.contains(2));

    // Duplicate insert does not grow or double-count.
    set.insert(1);
    CHECK(set.size() == 1);
    CHECK(set.ring_capacity() == 64);

    // 100 monotonic inserts (Warm Density workload) grow once to 128 slots (1 KiB).
    for (uint64_t id = 2; id <= 100; ++id) {
        set.insert(id);
    }
    CHECK(set.size() == 100);
    CHECK(set.ring_capacity() == 128);
    CHECK(!set.using_table());
    for (uint64_t id = 1; id <= 100; ++id) {
        CHECK(set.contains(id));
    }

    // Growing past kCapacity (2048) reaches exact 2048 cap and evicts FIFO oldest.
    for (uint64_t id = 101; id <= 2500; ++id) {
        set.insert(id);
    }
    CHECK(set.size() == workerlet::BoundedIdSet::kCapacity);
    CHECK(set.ring_capacity() == workerlet::BoundedIdSet::kCapacity);
    for (uint64_t id = 1; id <= 2500 - workerlet::BoundedIdSet::kCapacity; ++id) {
        CHECK(!set.contains(id));
    }
    for (uint64_t id = 2500 - workerlet::BoundedIdSet::kCapacity + 1; id <= 2500; ++id) {
        CHECK(set.contains(id));
    }

    // Out-of-order inserts trigger open-addressed table promotion while ring is still small,
    // then continue doubling cleanly up to 2048 with exact FIFO eviction.
    workerlet::BoundedIdSet ooo;
    ooo.insert(10000);
    for (uint64_t id = 1; id <= 10; ++id) {
        ooo.insert(id);
    }
    CHECK(ooo.using_table());
    CHECK(ooo.ring_capacity() == 64);
    CHECK(ooo.size() == 11);
    CHECK(ooo.contains(10000));
    for (uint64_t id = 1; id <= 10; ++id) {
        CHECK(ooo.contains(id));
    }
    for (uint64_t id = 11; id <= 2100; ++id) {
        ooo.insert(id);
    }
    CHECK(ooo.size() == workerlet::BoundedIdSet::kCapacity);
    CHECK(ooo.ring_capacity() == workerlet::BoundedIdSet::kCapacity);
    // 10000 was inserted first, followed by 1..2100 (2101 total -> 53 evicted: 10000, 1..52).
    CHECK(!ooo.contains(10000));
    CHECK(!ooo.contains(52));
    CHECK(ooo.contains(53));
    CHECK(ooo.contains(2100));
}

void test_parser_adaptive_window_and_high_watermark_shrink() {
    workerlet::protocol::Parser parser;
    CHECK(parser.recommended_read_size() == workerlet::protocol::Parser::kMinReadWindow);

    // Encode 4 pipelined 64 KiB startup frames (256 KiB total, each <= kMaxPayloadSize).
    std::vector<uint8_t> chunk_64k(workerlet::protocol::kMaxPayloadSize, 0x5au);
    std::vector<uint8_t> wire;
    for (uint64_t seq = 1; seq <= 4; ++seq) {
        CHECK(workerlet::protocol::append_encoded(workerlet::protocol::kRequestBody, 0, seq,
                                                  chunk_64k.data(), chunk_64k.size(), &wire));
    }

    // Feed first 8 KiB chunk via prepare_write / commit_write: fills grant -> window doubles,
    // and incomplete 64 KiB header immediately bumps recommended_read_size to 64 KiB.
    size_t offset = 0;
    size_t avail = 0;
    uint8_t* dst = parser.prepare_write(parser.recommended_read_size(), &avail);
    CHECK(dst != NULL && avail == workerlet::protocol::Parser::kMinReadWindow);
    std::memcpy(dst, wire.data() + offset, avail);
    parser.commit_write(avail);
    offset += avail;
    // Incomplete 64 KiB frame needs 64 KiB + 24 - 8 KiB = 57,368 B (> 16 KiB window).
    CHECK(parser.recommended_read_size() == workerlet::protocol::kMaxPayloadSize +
                                                workerlet::protocol::kHeaderSize -
                                                workerlet::protocol::Parser::kMinReadWindow);

    while (offset < wire.size()) {
        avail = 0;
        dst = parser.prepare_write(parser.recommended_read_size(), &avail);
        CHECK(dst != NULL && avail > 0);
        const size_t n = std::min(avail, wire.size() - offset);
        std::memcpy(dst, wire.data() + offset, n);
        parser.commit_write(n);
        offset += n;
    }

    workerlet::protocol::Frame frame;
    const uint8_t* view_data = NULL;
    size_t view_size = 0;
    for (uint64_t seq = 1; seq <= 4; ++seq) {
        CHECK(parser.next_view(&frame, &view_data, &view_size) == workerlet::protocol::kParseFrame);
        CHECK(frame.request_id == seq);
        CHECK(view_size == chunk_64k.size());
        CHECK(view_data[0] == 0x5au && view_data[view_size - 1] == 0x5au);
    }
    CHECK(parser.buffer_capacity() > workerlet::protocol::Parser::kHighWatermarkCapacity);

    // Startup compaction reclaims the 256 KiB peak and resets read window to 8 KiB.
    parser.compact_after_startup();
    CHECK(parser.buffer_capacity() == 0);
    CHECK(parser.recommended_read_size() == workerlet::protocol::Parser::kMinReadWindow);

    // Steady-state single 64 KiB frame (<= 128 KiB high-watermark) stays resident without shrink
    // churn.
    std::vector<uint8_t> single_wire;
    CHECK(workerlet::protocol::append_encoded(workerlet::protocol::kResponseBody, 0, 8,
                                              chunk_64k.data(), chunk_64k.size(), &single_wire));
    CHECK(parser.append(single_wire.data(), single_wire.size()));
    CHECK(parser.next(&frame) == workerlet::protocol::kParseFrame);
    CHECK(frame.payload.size() == chunk_64k.size());
    const size_t cap_after_64k = parser.buffer_capacity();
    CHECK(cap_after_64k <= workerlet::protocol::Parser::kHighWatermarkCapacity);
    dst = parser.prepare_write(parser.recommended_read_size(), &avail);
    CHECK(dst != NULL);
    CHECK(parser.buffer_capacity() == cap_after_64k);
    parser.commit_write(0);

    // Steady-state 256 KiB burst (> 128 KiB) shrinks back to <= 16 KiB once drained.
    CHECK(parser.append(wire.data(), wire.size()));
    for (uint64_t seq = 1; seq <= 4; ++seq) {
        CHECK(parser.next(&frame) == workerlet::protocol::kParseFrame);
    }
    CHECK(parser.buffer_capacity() > workerlet::protocol::Parser::kHighWatermarkCapacity);
    dst = parser.prepare_write(workerlet::protocol::Parser::kMinReadWindow, &avail);
    CHECK(dst != NULL && avail == workerlet::protocol::Parser::kMinReadWindow);
    CHECK(parser.buffer_capacity() <= workerlet::protocol::Parser::kSteadyStateCapacity);
}

void test_outbound_buffer_high_watermark_shrink() {
    workerlet::OutboundBuffer out;
    std::vector<uint8_t> small_payload(8u * 1024u, 0x11u);
    std::vector<uint8_t> chunk_64k(workerlet::protocol::kMaxPayloadSize, 0x22u);
    size_t written = 0;

    // Queue 3x 64 KiB frames (192 KiB > 128 KiB high-watermark) before flushing.
    for (uint64_t seq = 1; seq <= 3; ++seq) {
        CHECK(out.append(workerlet::protocol::kResponseBody, 0, seq, chunk_64k.data(),
                         chunk_64k.size()));
    }
    CHECK(out.storage_capacity() > 128u * 1024u);
    CHECK(out.flush(sink_writer, &written));
    CHECK(out.drained());
    // Oversized > 128 KiB burst shrinks back down to steady-state 16 KiB reserve.
    CHECK(out.storage_capacity() <= 16u * 1024u);

    // Small steady-state frames stay resident without reallocation churn.
    CHECK(out.append(workerlet::protocol::kResponseBody, 0, 4, small_payload.data(),
                     small_payload.size()));
    CHECK(out.flush(sink_writer, &written));
    const size_t steady_cap = out.storage_capacity();
    CHECK(steady_cap >= small_payload.size() && steady_cap <= 16u * 1024u);
    out.compact_after_startup();
    CHECK(out.drained());
}

void test_worker_startup_capabilities() {
    workerlet::EgressPolicy deny_egress;
    workerlet::CapabilityPolicy default_cap;
    std::vector<workerlet::WorkerBindingDescriptor> empty_bindings;

    {
        constexpr uint64_t mib = 1024 * 1024;
        workerlet::WorkerStartupConfig config;
        config.js_heap_limit = 16 * mib;
        config.worker_memory_budget = 64 * mib;
        CHECK(workerlet::binding_heap_limit(config, 0) == 0);
        CHECK(workerlet::binding_heap_limit(config, 1) == 16 * mib);
        CHECK(workerlet::binding_heap_limit(config, 4) == 10 * mib);
        config.process_memory_limit = 32 * mib;
        CHECK(workerlet::binding_heap_limit(config, 2) == 4 * mib);
        config.worker_memory_budget = 16 * mib;
        CHECK(workerlet::binding_heap_limit(config, 2) == 0);
        config.worker_memory_budget = UINT64_MAX;
        config.process_memory_limit = 0;
        config.js_heap_limit = 128 * mib;
        CHECK(workerlet::binding_heap_limit(config, 1) == 64 * mib);
    }
    // 1. Pure compute worker (no egress, no FS, no bindings): skip NSS, 1 libuv thread.
    {
        const auto caps = workerlet::evaluate_worker_startup_capabilities(
            deny_egress, false, default_cap, empty_bindings);
        CHECK(!caps.any_network_allowed);
        CHECK(!caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 1);
    }

    // 2. User deny-all + Trusted Binding with "network-client" profile: MUST warm NSS & use 2 threads.
    {
        std::vector<workerlet::WorkerBindingDescriptor> bindings(1);
        bindings[0].name = "db";
        bindings[0].profiles.push_back("network-client");
        const auto caps = workerlet::evaluate_worker_startup_capabilities(deny_egress, false,
                                                                          default_cap, bindings);
        CHECK(caps.any_network_allowed);
        CHECK(!caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 2);
    }

    // 3. User deny-all + Trusted Binding with net_rules: MUST warm NSS & use 2 threads.
    {
        std::vector<workerlet::WorkerBindingDescriptor> bindings(1);
        bindings[0].name = "api";
        bindings[0].net_rules.push_back("localhost:8080");
        const auto caps = workerlet::evaluate_worker_startup_capabilities(deny_egress, false,
                                                                          default_cap, bindings);
        CHECK(caps.any_network_allowed);
        CHECK(!caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 2);
    }

    // 4. User deny-all + Trusted Binding with fs_read only: skip NSS, but use 2 threads for FS.
    {
        std::vector<workerlet::WorkerBindingDescriptor> bindings(1);
        bindings[0].name = "store";
        bindings[0].fs_read.push_back("/tmp");
        const auto caps = workerlet::evaluate_worker_startup_capabilities(deny_egress, false,
                                                                          default_cap, bindings);
        CHECK(!caps.any_network_allowed);
        CHECK(caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 2);
    }

    // 5. CapabilityPolicy enabled with User net allow rule: MUST warm NSS & use 2 threads.
    {
        workerlet_egress_rule net_rule;
        workerlet_egress_rule_init(&net_rule);
        net_rule.action = WORKERLET_EGRESS_ALLOW;
        net_rule.target = "example.com";
        net_rule.port_start = 443;
        net_rule.port_end = 443;
        net_rule.rule_id = 1;

        workerlet_egress_policy net_pol;
        workerlet_egress_policy_init(&net_pol);
        net_pol.default_action = WORKERLET_EGRESS_DENY;
        net_pol.rules = &net_rule;
        net_pol.rule_count = 1;

        workerlet_capability_policy raw;
        workerlet_capability_policy_init(&raw);
        raw.application_identity = "tier1-net-test";
        raw.net_policy = &net_pol;

        workerlet::CapabilityPolicy net_cap;
        std::string err;
        CHECK(net_cap.configure(&raw, &err));
        const auto caps = workerlet::evaluate_worker_startup_capabilities(deny_egress, false,
                                                                          net_cap, empty_bindings);
        CHECK(caps.any_network_allowed);
        CHECK(!caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 2);

        // Intersected with legacy deny-all egress closes outbound network again.
        const auto intersected = workerlet::evaluate_worker_startup_capabilities(
            deny_egress, true, net_cap, empty_bindings);
        CHECK(!intersected.any_network_allowed);
        CHECK(intersected.default_uv_threadpool_size == 1);
    }

    // 6. CapabilityPolicy enabled with User workerlet:fs read allow rule: skip NSS, 2 threads.
    {
        workerlet_capability_policy raw;
        workerlet_capability_policy_init(&raw);
        raw.application_identity = "tier1-fs-test";
        const char* modules[] = {"workerlet:fs"};
        raw.allowed_modules = modules;
        raw.allowed_module_count = 1;
        workerlet_permission_rule fs_rule;
        workerlet_permission_rule_init(&fs_rule);
        fs_rule.action = WORKERLET_PERMISSION_ALLOW;
        fs_rule.permission = WORKERLET_PERMISSION_READ;
        fs_rule.resource = "/tmp";
        fs_rule.rule_id = 1;
        raw.rules = &fs_rule;
        raw.rule_count = 1;

        workerlet::CapabilityPolicy fs_cap;
        std::string err;
        CHECK(fs_cap.configure(&raw, &err));
        const auto caps = workerlet::evaluate_worker_startup_capabilities(deny_egress, false,
                                                                          fs_cap, empty_bindings);
        CHECK(!caps.any_network_allowed);
        CHECK(caps.any_fs_allowed);
        CHECK(caps.default_uv_threadpool_size == 2);
    }
}

} // namespace

int main() {
    test_bounded_id_set_growth_and_eviction();
    test_parser_adaptive_window_and_high_watermark_shrink();
    test_outbound_buffer_high_watermark_shrink();
    test_worker_startup_capabilities();
    std::printf("PASS: density_tier1_primitives\n");
    return 0;
}
