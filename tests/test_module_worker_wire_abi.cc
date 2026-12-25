// Permanent regression gate [G-MW-WireAndAbi] for Native Module Worker Stage M1
// (docs/design/runtime/module-worker-runtime.md §§4.1, 5.1-5.4, 7):
//   - Fixed little-endian wire test vectors M1 (40 B), M2 (40 B), M3 (30 B);
//   - Negative wire & WorkerStartupState controls (duplicate/unsorted/unknown binding_id,
//     "__proto__", env/Binding collision, allow_injected_env gating, kError flags unchanged);
//   - C ABI v8 workerlet_protocol_options descriptor_version 1 vs 2 compatibility and
//     workerlet_tail_lifecycle_decode() full + truncated readback;
//   - C client active_tail_ids + pending_cancel_requests request_id reuse guards,
//     Path A zero-byte withdrawal (ordinary + upgrade with monotonic channel_id),
//     Path B1 wire-transmitted ordinary cancel, Path B2 wire-transmitted upgrade cancel
//     with crossing 101 suppression and kChannelAck(kind=1) retirement;
//   - ChannelRegistry kOwnerTailTask allowlist.

#include "workerlet/runtime.h"
#include "common/channel_registry.h"
#include "runtime/client_inspector.h"
#include "common/ipc_validation.h"
#include "common/protocol.h"
#include "common/win32_compat.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void fail(const std::string& message) {
    std::fprintf(stderr, "FAIL: %s\n", message.c_str());
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

bool make_socket_pair(int out_fds[2]) {
#if defined(_WIN32)
    if (!workerlet::win32::create_socket_pair(out_fds)) {
        return false;
    }
    return workerlet::win32::set_socket_nonblocking(out_fds[0]) &&
           workerlet::win32::set_socket_nonblocking(out_fds[1]);
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, out_fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(out_fds[i], F_GETFL, 0);
        if (flags < 0 || fcntl(out_fds[i], F_SETFL, flags | O_NONBLOCK) != 0) {
            close(out_fds[0]);
            close(out_fds[1]);
            return false;
        }
    }
    return true;
#endif
}

void close_socket(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}

void peer_send_all(int fd, const uint8_t* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
#if defined(_WIN32)
        const ssize_t n = workerlet::win32::send_fd(fd, data + offset, len - offset, 0);
#else
        const ssize_t n = send(fd, data + offset, len - offset, MSG_NOSIGNAL);
#endif
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        fail("peer_send_all failed");
    }
}

std::vector<workerlet::protocol::Frame> peer_drain_frames(int fd) {
    workerlet::protocol::Parser parser;
    std::vector<workerlet::protocol::Frame> frames;
    uint8_t buf[4096];
    for (;;) {
#if defined(_WIN32)
        const ssize_t n = workerlet::win32::read_fd(fd, buf, sizeof(buf));
#else
        const ssize_t n = read(fd, buf, sizeof(buf));
#endif
        if (n > 0) {
            parser.append(buf, static_cast<size_t>(n));
            for (;;) {
                workerlet::protocol::Frame frame;
                const auto r = parser.next(&frame);
                if (r == workerlet::protocol::kParseNeedMore) {
                    break;
                }
                require(r == workerlet::protocol::kParseFrame, "peer parser error");
                frames.push_back(std::move(frame));
            }
            continue;
        }
        break;
    }
    return frames;
}

void send_frame_to_client(int peer_fd, const workerlet::protocol::Frame& frame) {
    std::vector<uint8_t> bytes;
    require(workerlet::protocol::encode(frame, &bytes), "encode");
    peer_send_all(peer_fd, bytes.data(), bytes.size());
}

void test_fixed_wire_vectors() {
    // Locked kError flags invariant: kErrorFlagTimeout == 1u only.
    require(workerlet::protocol::kErrorFlagTimeout == 1u, "kErrorFlagTimeout must remain 1u");
    require(workerlet::protocol::kCapModuleWorker == (1u << 9), "kCapModuleWorker must be 1 << 9");
    require(workerlet::protocol::kCapWorkerMemory == (1u << 10), "internal memory budget bit");
    require(workerlet::protocol::kCapNodejsCompat == (1u << 11),
            "kCapNodejsCompat must be 1 << 11");
    require(workerlet::protocol::kCapServiceWorker == (1u << 12),
            "kCapServiceWorker must be 1 << 12");
    require(workerlet::protocol::kCapabilitiesKnownMask == 0x1fffu,
            "kCapabilitiesKnownMask must be 0x1fffu");
    require(workerlet::protocol::kTailLifecycle == 32u, "kTailLifecycle must be 32");

    // Vector M1 (40 B): kTailLifecycle(kTailEntered, req=42, active=1, settled=0, rejected=0).
    {
        workerlet::protocol::TailLifecyclePayload payload;
        payload.event_kind = workerlet::protocol::kTailEntered;
        payload.active_tails_total = 1;
        payload.settled_count = 0;
        payload.rejected_count = 0;

        workerlet::protocol::Frame frame;
        frame.version = workerlet::protocol::kVersion;
        frame.type = workerlet::protocol::kTailLifecycle;
        frame.flags = 0;
        frame.request_id = 42;
        require(workerlet::protocol::encode_tail_lifecycle(payload, &frame.payload), "encode M1");

        std::vector<uint8_t> wire;
        require(workerlet::protocol::encode(frame, &wire), "encode M1 frame");

        const uint8_t expected_m1[40] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        require(wire.size() == sizeof(expected_m1), "M1 length must be 40 B");
        require(std::memcmp(wire.data(), expected_m1, sizeof(expected_m1)) == 0,
                "M1 bytes must match locked vector");

        workerlet::protocol::Parser parser;
        parser.append(wire.data(), wire.size());
        workerlet::protocol::Frame decoded_frame;
        std::string err;
        require(parser.next(&decoded_frame) == workerlet::protocol::kParseFrame, "parse M1");
        workerlet::protocol::TailLifecyclePayload decoded;
        require(workerlet::protocol::decode_tail_lifecycle(
                    decoded_frame.payload.data(), decoded_frame.payload.size(), &decoded, &err),
                "decode M1: " + err);
        require(decoded_frame.request_id == 42 &&
                    decoded.event_kind == workerlet::protocol::kTailEntered &&
                    decoded.active_tails_total == 1 && decoded.settled_count == 0 &&
                    decoded.rejected_count == 0,
                "M1 decoded fields mismatch");
    }

    // Vector M2 (40 B): kTailLifecycle(kTailCompleted, req=42, active=0, settled=3, rejected=1).
    {
        workerlet::protocol::TailLifecyclePayload payload;
        payload.event_kind = workerlet::protocol::kTailCompleted;
        payload.active_tails_total = 0;
        payload.settled_count = 3;
        payload.rejected_count = 1;

        workerlet::protocol::Frame frame;
        frame.version = workerlet::protocol::kVersion;
        frame.type = workerlet::protocol::kTailLifecycle;
        frame.flags = 0;
        frame.request_id = 42;
        require(workerlet::protocol::encode_tail_lifecycle(payload, &frame.payload), "encode M2");

        std::vector<uint8_t> wire;
        require(workerlet::protocol::encode(frame, &wire), "encode M2 frame");

        const uint8_t expected_m2[40] = {
            0x57, 0x52, 0x54, 0x43, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        };
        require(wire.size() == sizeof(expected_m2), "M2 length must be 40 B");
        require(std::memcmp(wire.data(), expected_m2, sizeof(expected_m2)) == 0,
                "M2 bytes must match locked vector");

        workerlet::protocol::TailLifecyclePayload decoded;
        std::string err;
        require(workerlet::protocol::decode_tail_lifecycle(wire.data() + 24, 16, &decoded, &err),
                "decode M2: " + err);
        require(decoded.event_kind == workerlet::protocol::kTailCompleted &&
                    decoded.active_tails_total == 0 && decoded.settled_count == 3 &&
                    decoded.rejected_count == 1,
                "M2 decoded fields mismatch");
    }

    // Vector M3 (30 B): kHello Module Worker extension block.
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 30000;
        ext.max_active_tails = 128;
        ext.binding_env_entries.push_back({"sqlite", "DB"});

        std::vector<uint8_t> wire;
        std::string err;
        require(workerlet::protocol::append_hello_module_worker_extension(&wire, ext), "encode M3");

        const uint8_t expected_m3[30] = {
            0x1a, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x30, 0x75,
            0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x01, 0x00, 0x06, 0x00,
            0x73, 0x71, 0x6c, 0x69, 0x74, 0x65, 0x02, 0x00, 0x44, 0x42,
        };
        require(wire.size() == sizeof(expected_m3), "M3 length must be 30 B");
        require(std::memcmp(wire.data(), expected_m3, sizeof(expected_m3)) == 0,
                "M3 bytes must match locked vector");

        size_t consumed = 0;
        workerlet::protocol::ModuleWorkerHelloExtension decoded;
        require(workerlet::protocol::decode_hello_module_worker_extension(
                    wire.data(), wire.size(), &decoded, &consumed, &err),
                "decode M3: " + err);
        require(consumed == wire.size(), "M3 consumed must equal full size");
        require(decoded.tail_timeout_ms == 30000 && decoded.max_active_tails == 128 &&
                    decoded.binding_env_entries.size() == 1 &&
                    decoded.binding_env_entries[0].first == "sqlite" &&
                    decoded.binding_env_entries[0].second == "DB",
                "M3 decoded fields mismatch");
    }

    // Negative controls on kTailLifecycle & ModuleWorkerHelloExtension.
    {
        workerlet::protocol::TailLifecyclePayload bad;
        std::vector<uint8_t> buf;
        bad.event_kind = workerlet::protocol::kTailEntered;
        bad.active_tails_total = 0; // must be >= 1
        require(!workerlet::protocol::encode_tail_lifecycle(bad, &buf),
                "kTailEntered active_tails_total=0 must fail");

        bad.active_tails_total = 1;
        bad.settled_count = 1; // must be 0 for Entered
        require(!workerlet::protocol::encode_tail_lifecycle(bad, &buf),
                "kTailEntered settled_count!=0 must fail");

        bad.event_kind = workerlet::protocol::kTailCompleted;
        bad.settled_count = 1;
        bad.rejected_count = 2; // rejected > settled
        require(!workerlet::protocol::encode_tail_lifecycle(bad, &buf),
                "rejected > settled must fail");

        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 30001;
        ext.max_active_tails = 16;
        require(!workerlet::protocol::append_hello_module_worker_extension(&buf, ext),
                "tail_timeout_ms > 30000 must fail");

        ext.tail_timeout_ms = 5000;
        ext.max_active_tails = 16;
        ext.binding_env_entries = {{"b", "B"}, {"a", "A"}}; // unsorted
        require(!workerlet::protocol::append_hello_module_worker_extension(&buf, ext),
                "unsorted binding_id must fail");

        ext.binding_env_entries = {{"a", "A"}, {"a", "B"}}; // duplicate binding_id
        require(!workerlet::protocol::append_hello_module_worker_extension(&buf, ext),
                "duplicate binding_id must fail");

        ext.binding_env_entries = {{"a", "DUP"}, {"b", "DUP"}}; // duplicate envName
        require(!workerlet::protocol::append_hello_module_worker_extension(&buf, ext),
                "duplicate envName must fail");

        ext.binding_env_entries = {{"a", "__proto__"}};
        require(!workerlet::protocol::append_hello_module_worker_extension(&buf, ext),
                "__proto__ envName must fail");
    }
}

// Helper to build a minimal valid HELLO v4 frame for WorkerStartupState tests.
workerlet::protocol::Frame
make_hello_frame(uint32_t capabilities,
                 const std::vector<std::pair<std::string, std::string>>& env_vars, bool with_mw_ext,
                 const workerlet::protocol::ModuleWorkerHelloExtension& mw_ext,
                 uint32_t max_queued_bytes = 65536) {
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kHello;
    frame.flags = 0;
    frame.request_id = 0;
    std::vector<uint8_t>& p = frame.payload;
    workerlet::protocol::append_u32(&p, WORKERLET_ABI_VERSION); // abi
    workerlet::protocol::append_u64(&p, 64u * 1024u * 1024u);   // js_heap_limit
    workerlet::protocol::append_u64(&p, 0);                     // process_memory_limit
    workerlet::protocol::append_u32(&p, 64);                    // file_descriptor_limit
    workerlet::protocol::append_u64(&p, 30000);                 // timeout_ms
    workerlet::protocol::append_u32(&p, 262144);                // js_stack_size
    workerlet::protocol::append_u32(&p, 16);                    // max_inflight
    workerlet::protocol::append_u32(&p, 65536);                 // initial_window
    workerlet::protocol::append_u32(&p, 16384);                 // max_header_bytes
    workerlet::protocol::append_u32(&p, max_queued_bytes);      // max_queued_bytes
    p.push_back(0u);                                            // strict_sandbox = 0
    workerlet::protocol::append_u32(&p, 0);                     // sandbox_required_features
    workerlet::protocol::append_u32(&p, 0);                     // preinstalled_sandbox_features
    workerlet::protocol::append_u16(&p, 0);                     // tls_ca_bundle_path len
    workerlet::protocol::append_u64(&p, 1024u * 1024u);         // max_fetch_request_body_bytes
    workerlet::protocol::append_u64(&p, 1024u * 1024u);         // max_fetch_response_body_bytes
    // Legacy egress policy: default_action=DENY, rule_count=0.
    workerlet::protocol::append_u32(&p, WORKERLET_EGRESS_DENY);
    workerlet::protocol::append_u32(&p, 0u);
    p.push_back(0u); // legacy_egress_configured = 0

    // Capability policy block: version = 1, app_identity = "", module_count = 0 (no "workerlet:env"),
    // optional WORKERLET_PERMISSION_ENV allow rule, net egress (DENY, 0 rules), env_entries.
    workerlet::protocol::append_u32(&p, WORKERLET_CAPABILITY_POLICY_VERSION);
    workerlet::protocol::append_u16(&p, 0u); // application_identity len
    workerlet::protocol::append_u16(&p, 0u); // module_count = 0
    const uint16_t rule_count = env_vars.empty() ? 0u : 1u;
    workerlet::protocol::append_u16(&p, rule_count);
    if (!env_vars.empty()) {
        workerlet::protocol::append_u32(&p, WORKERLET_PERMISSION_ALLOW);
        workerlet::protocol::append_u32(&p, WORKERLET_PERMISSION_ENV);
        workerlet::protocol::append_u32(&p, 1u); // rule_id
        workerlet::protocol::append_u16(&p, 1u); // resource = "*" (all env vars)
        p.push_back('*');
    }
    workerlet::protocol::append_u32(&p, WORKERLET_EGRESS_DENY); // net default_action
    workerlet::protocol::append_u32(&p, 0u);                    // net rule_count
    workerlet::protocol::append_u16(&p, static_cast<uint16_t>(env_vars.size()));
    for (const auto& kv : env_vars) {
        workerlet::protocol::append_u16(&p, static_cast<uint16_t>(kv.first.size()));
        p.insert(p.end(), kv.first.begin(), kv.first.end());
        workerlet::protocol::append_u16(&p, static_cast<uint16_t>(kv.second.size()));
        p.insert(p.end(), kv.second.begin(), kv.second.end());
    }

    if ((capabilities & workerlet::protocol::kCapChannelLayoutA2) != 0) {
        workerlet::protocol::ChannelLimits limits;
        require(workerlet::protocol::append_hello_a2_extension(&p, limits), "append a2");
    }
    if (with_mw_ext) {
        require(workerlet::protocol::append_hello_module_worker_extension(&p, mw_ext),
                "append mw ext");
    }
    workerlet::protocol::append_u32(&p, capabilities);
    workerlet::protocol::append_u32(&p, 0u);
    return frame;
}

workerlet::protocol::Frame make_load_binding_frame(const std::string& id) {
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kLoadBinding;
    frame.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    frame.request_id = 0;

    std::vector<uint8_t> desc;
    workerlet::protocol::append_u16(&desc, static_cast<uint16_t>(id.size()));
    desc.insert(desc.end(), id.begin(), id.end());
    const std::string config_json = "{}";
    workerlet::protocol::append_u32(&desc, static_cast<uint32_t>(config_json.size()));
    desc.insert(desc.end(), config_json.begin(), config_json.end());
    workerlet::protocol::append_u32(&desc, 0u); // secrets
    workerlet::protocol::append_u32(&desc, 0u); // profiles
    workerlet::protocol::append_u32(&desc, 0u); // modules
    workerlet::protocol::append_u32(&desc, 0u); // net
    workerlet::protocol::append_u32(&desc, 0u); // fs_read
    workerlet::protocol::append_u32(&desc, 0u); // fs_write
    workerlet::protocol::append_u32(&desc, 0u); // env
    workerlet::protocol::append_u32(&desc, 0u); // stdio

    std::vector<uint8_t>& p = frame.payload;
    workerlet::protocol::append_u32(&p, static_cast<uint32_t>(desc.size()));
    p.insert(p.end(), desc.begin(), desc.end());
    const std::string src = "export default function() { return {}; }\n";
    p.insert(p.end(), src.begin(), src.end());
    return frame;
}

workerlet::protocol::Frame make_load_bundle_frame() {
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kLoadBundle;
    frame.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    frame.request_id = 0;
    const std::string src = "export default { fetch() { return new Response('ok'); } };\n";
    frame.payload.assign(src.begin(), src.end());
    return frame;
}

void test_startup_state_validation() {
    const uint32_t caps = workerlet::protocol::kCapDuplexChannel |
                          workerlet::protocol::kCapChannelLayoutA2 |
                          workerlet::protocol::kCapModuleWorker;

    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 30000;
        ext.max_active_tails = 128;
        auto hello = make_hello_frame(caps | workerlet::protocol::kCapWorkerMemory, {}, true, ext);
        std::string error;
        workerlet::WorkerStartupState missing;
        require(!missing.consume(hello, &error), "missing worker memory budget must fail");
        std::vector<uint8_t> budget;
        workerlet::protocol::append_u64(&budget, 96u * 1024u * 1024u);
        hello.payload.insert(hello.payload.end() - workerlet::protocol::kHelloV4TailSize,
                             budget.begin(), budget.end());
        workerlet::WorkerStartupState state;
        require(state.consume(hello, &error), "budget after module and channel options");
        require(state.config().worker_memory_budget == 96u * 1024u * 1024u, "finite budget");
    }
    // 1. Valid sparse alias: foo-bar unaliased + sqlite -> DB + env APP_MODE (without workerlet:env).
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 30000;
        ext.max_active_tails = 128;
        ext.binding_env_entries.push_back({"sqlite", "DB"});

        workerlet::WorkerStartupState state;
        std::string err;
        require(state.consume(make_hello_frame(caps, {{"APP_MODE", "prod"}}, true, ext), &err),
                "valid MW hello+A2+env: " + err);
        require(state.config().module_worker_present, "module_worker_present must be true");
        require(state.config().channel_limits_present, "channel_limits_present must be true");
        require(state.consume(make_load_binding_frame("foo-bar"), &err), "load foo-bar: " + err);
        require(state.consume(make_load_binding_frame("sqlite"), &err), "load sqlite: " + err);
        require(state.consume(make_load_bundle_frame(), &err),
                "valid MW startup must pass: " + err);
    }

    // 2. Without kCapModuleWorker, env entries without "workerlet:env" module must be rejected.
    {
        workerlet::protocol::ModuleWorkerHelloExtension unused;
        workerlet::WorkerStartupState state;
        std::string err;
        require(!state.consume(make_hello_frame(workerlet::protocol::kCapDuplexChannel |
                                                    workerlet::protocol::kCapChannelLayoutA2,
                                                {{"APP_MODE", "prod"}}, false, unused),
                               &err),
                "non-MW hello with env entries and no workerlet:env must fail");
    }

    // 3. Unknown binding_id in binding_env_entries fails closed at kLoadBundle start.
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 5000;
        ext.max_active_tails = 16;
        ext.binding_env_entries.push_back({"ghost", "GHOST"});

        workerlet::WorkerStartupState state;
        std::string err;
        require(state.consume(make_hello_frame(caps, {}, true, ext), &err), "hello ok");
        require(state.consume(make_load_binding_frame("sqlite"), &err), "load sqlite ok");
        require(!state.consume(make_load_bundle_frame(), &err),
                "unknown binding_id alias must fail closed");
    }

    // 4. Unified env/Binding collision fails closed (both aliased "DB" and unaliased "foo-bar").
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 5000;
        ext.max_active_tails = 16;
        ext.binding_env_entries.push_back({"sqlite", "DB"});

        workerlet::WorkerStartupState state;
        std::string err;
        require(state.consume(make_hello_frame(caps, {{"DB", "collision"}}, true, ext), &err),
                "hello ok");
        require(state.consume(make_load_binding_frame("sqlite"), &err), "load sqlite ok");
        require(!state.consume(make_load_bundle_frame(), &err),
                "aliased env/Binding collision must fail closed");
    }
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 5000;
        ext.max_active_tails = 16;

        workerlet::WorkerStartupState state;
        std::string err;
        require(state.consume(make_hello_frame(caps, {{"foo", "collision"}}, true, ext), &err),
                "hello ok");
        require(state.consume(make_load_binding_frame("foo"), &err), "load foo ok");
        require(!state.consume(make_load_bundle_frame(), &err),
                "unaliased env/Binding collision must fail closed");
    }

    // 5. max_queued_bytes < 4096 rejected when kCapModuleWorker is set.
    {
        workerlet::protocol::ModuleWorkerHelloExtension ext;
        ext.tail_timeout_ms = 5000;
        ext.max_active_tails = 16;
        workerlet::WorkerStartupState state;
        std::string err;
        require(!state.consume(make_hello_frame(caps, {}, true, ext, 2048), &err),
                "max_queued_bytes < 4096 with kCapModuleWorker must fail");
    }
}

void test_c_abi_v8_options_and_tail_decode(const char* worker_path) {
    // 1. descriptor_version == 1 rejects kCapModuleWorker.
    workerlet_worker_config cfg;
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;

    workerlet_protocol_options opts;
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    require(opts.descriptor_version == WORKERLET_PROTOCOL_DESCRIPTOR_VERSION, "default desc v1");
    require(opts.module_worker == nullptr, "default module_worker nullptr");

    opts.capabilities = WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
    workerlet_worker* w = nullptr;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "v1 descriptor with kCapModuleWorker must fail");

    // 2. descriptor_version == 2 requires kCapModuleWorker if module_worker != nullptr and vice
    // versa, and validates fields.
    workerlet_module_worker_options mw = {};
    mw.struct_size = sizeof(mw);
    mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
    mw.tail_timeout_ms = 30000;
    mw.max_active_tails = 128;

    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "reinit");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.module_worker = &mw; // without kCapModuleWorker bit
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "module_worker without kCapModuleWorker must fail");

    opts.capabilities = WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
    mw.tail_timeout_ms = 30001;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "tail_timeout_ms > 30000 must fail");

    mw.tail_timeout_ms = 5000;
    mw.max_active_tails = 1025;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "max_active_tails > 1024 must fail");

    mw.max_active_tails = 16;
    workerlet_binding_env_entry bad_entry = {"sqlite", "__proto__"};
    mw.binding_env_entries = &bad_entry;
    mw.binding_env_count = 1;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "__proto__ alias must fail");

    mw.binding_env_entries = nullptr;
    mw.binding_env_count = 0;
    cfg.max_queued_bytes = 2048;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                w == nullptr,
            "max_queued_bytes < 4096 must fail for kCapModuleWorker");

    // 3. workerlet_tail_lifecycle_decode() full + truncated caller_size (no overrun).
    const uint8_t m2_payload[16] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    };
    workerlet_event ev = {};
    ev.struct_size = sizeof(ev);
    ev.type = WORKERLET_EVENT_TAIL_LIFECYCLE;
    ev.request_id = 42;
    ev.status = WORKERLET_TAIL_EVENT_COMPLETED;
    ev.credit = 0;
    ev.payload.data = m2_payload;
    ev.payload.size = sizeof(m2_payload);

    workerlet_tail_lifecycle full = {};
    require(workerlet_tail_lifecycle_decode(&ev, &full, sizeof(full)) == WORKERLET_OK,
            "decode full tail lifecycle");
    require(full.struct_size == sizeof(full) && full.version == WORKERLET_TAIL_LIFECYCLE_VERSION &&
                full.event_kind == WORKERLET_TAIL_EVENT_COMPLETED && full.active_tails_total == 0 &&
                full.settled_count == 3 && full.rejected_count == 1,
            "decoded tail lifecycle fields mismatch");

    struct GuardedTail {
        uint64_t before = UINT64_C(0x1122334455667788);
        workerlet_tail_lifecycle tl;
        uint64_t after = UINT64_C(0x8877665544332211);
    } guarded;
    std::memset(&guarded.tl, 0xA5, sizeof(guarded.tl));
    const uint32_t small_size = offsetof(workerlet_tail_lifecycle, settled_count);
    require(workerlet_tail_lifecycle_decode(&ev, &guarded.tl, small_size) == WORKERLET_OK,
            "decode truncated tail lifecycle");
    require(guarded.before == UINT64_C(0x1122334455667788) &&
                guarded.after == UINT64_C(0x8877665544332211),
            "truncated decode overran sentinels");
    require(guarded.tl.struct_size == small_size &&
                guarded.tl.event_kind == WORKERLET_TAIL_EVENT_COMPLETED,
            "truncated decode prefix mismatch");
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(&guarded.tl);
    for (size_t i = small_size; i < sizeof(guarded.tl); ++i) {
        require(raw[i] == 0xA5, "truncated decode wrote beyond caller_size");
    }

    ev.type = WORKERLET_EVENT_RESPONSE_END;
    require(workerlet_tail_lifecycle_decode(&ev, &full, sizeof(full)) == WORKERLET_INVALID_ARGUMENT,
            "non-tail event must be rejected");
}

void test_client_tail_and_cancel_state_machine() {
    int fds[2] = {-1, -1};
    require(make_socket_pair(fds), "socket pair");

    const uint32_t caps =
        workerlet::protocol::kCapDuplexChannel | workerlet::protocol::kCapUpgrade |
        workerlet::protocol::kCapChannelLayoutA2 | workerlet::protocol::kCapChannelConfirm |
        workerlet::protocol::kCapModuleWorker;
    workerlet_worker* worker = nullptr;
    require(workerlet::inspector::adopt_socket_for_test(fds[0], caps, 65536, true, &worker) ==
                WORKERLET_OK,
            "adopt_socket_for_test");
    const int peer_fd = fds[1];

    auto begin_get = [&](uint64_t req_id, bool bodyless) -> workerlet_result {
        return bodyless ? workerlet_worker_begin_bodyless_request(
                              worker, req_id, "GET", "http://example.local/test", nullptr, 0)
                        : workerlet_worker_begin_request(worker, req_id, "GET",
                                                         "http://example.local/test", nullptr, 0);
    };

    auto begin_upgrade = [&](uint64_t req_id, uint32_t ch_id) -> workerlet_result {
        const workerlet_result res = workerlet_worker_upgrade_begin(worker, req_id, ch_id, 65536);
        if (res != WORKERLET_OK) {
            return res;
        }
        return workerlet_worker_begin_bodyless_request(worker, req_id, "GET",
                                                       "http://example.local/ws", nullptr, 0);
    };

    auto next_event = [&](workerlet_event* out) -> workerlet_result {
        std::memset(out, 0, sizeof(*out));
        out->struct_size = sizeof(*out);
        return workerlet_worker_next_event(worker, out);
    };

    // --- 1. Active tail request_id reuse guard (both begin_request & begin_bodyless_request) ---
    require(begin_get(42, true) == WORKERLET_OK, "begin req 42");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush req 42");
    (void)peer_drain_frames(peer_fd);

    // Peer sends kTailEntered(42) then kResponseEnd(42).
    {
        workerlet::protocol::Frame f;
        f.version = workerlet::protocol::kVersion;
        f.type = workerlet::protocol::kTailLifecycle;
        f.request_id = 42;
        workerlet::protocol::TailLifecyclePayload tl;
        tl.event_kind = workerlet::protocol::kTailEntered;
        tl.active_tails_total = 1;
        require(workerlet::protocol::encode_tail_lifecycle(tl, &f.payload), "enc entered");
        send_frame_to_client(peer_fd, f);

        workerlet::protocol::Frame end_f;
        end_f.version = workerlet::protocol::kVersion;
        end_f.type = workerlet::protocol::kResponseEnd;
        end_f.request_id = 42;
        send_frame_to_client(peer_fd, end_f);
    }

    workerlet_event ev;
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.request_id == 42 && ev.status == WORKERLET_TAIL_EVENT_ENTERED && ev.credit == 1,
            "receive TAIL_ENTERED");
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_RESPONSE_END &&
                ev.request_id == 42,
            "receive RESPONSE_END");

    // Reuse must be rejected while tail 42 is active.
    require(begin_get(42, false) == WORKERLET_INVALID_ARGUMENT,
            "begin_request must reject active-tail request_id");
    require(begin_get(42, true) == WORKERLET_INVALID_ARGUMENT,
            "begin_bodyless_request must reject active-tail request_id");

    // Peer sends kTailCompleted(42) -> now 42 is reusable.
    {
        workerlet::protocol::Frame f;
        f.version = workerlet::protocol::kVersion;
        f.type = workerlet::protocol::kTailLifecycle;
        f.request_id = 42;
        workerlet::protocol::TailLifecyclePayload tl;
        tl.event_kind = workerlet::protocol::kTailCompleted;
        tl.active_tails_total = 0;
        tl.settled_count = 3;
        tl.rejected_count = 1;
        require(workerlet::protocol::encode_tail_lifecycle(tl, &f.payload), "enc completed");
        send_frame_to_client(peer_fd, f);
    }
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.request_id == 42 && ev.status == WORKERLET_TAIL_EVENT_COMPLETED &&
                ev.credit == 0,
            "receive TAIL_COMPLETED");
    workerlet_tail_lifecycle decoded = {};
    require(workerlet_tail_lifecycle_decode(&ev, &decoded, sizeof(decoded)) == WORKERLET_OK &&
                decoded.settled_count == 3 && decoded.rejected_count == 1,
            "decode TAIL_COMPLETED event");

    // --- 2. Path A zero-byte local withdrawal (ordinary HTTP + upgrade with monotonic channel_id)
    // ---
    workerlet::inspector::set_write_budget_for_test(worker, true, 0);
    require(begin_get(20, true) == WORKERLET_OK, "begin req 20 with 0 budget");
    bool withdrawn = false;
    require(workerlet::cancel_request_with_disposition(worker, 20, &withdrawn) == WORKERLET_OK,
            "cancel req 20");
    require(withdrawn, "ordinary req 20 at offset 0 must be withdrawn locally");

    // Upgrade handshake zero-byte withdrawal (req=5, ch=4).
    require(begin_upgrade(5, 4) == WORKERLET_OK, "begin upgrade (5, 4) with 0 budget");
    withdrawn = false;
    require(workerlet::cancel_request_with_disposition(worker, 5, &withdrawn) == WORKERLET_OK,
            "cancel upgrade (5, 4)");
    require(withdrawn, "upgrade (5, 4) at offset 0 must be withdrawn locally");

    // Re-enable writes and flush: peer must see ZERO frames!
    workerlet::inspector::set_write_budget_for_test(worker, false, 0);
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush after Path A withdrawals");
    require(peer_drain_frames(peer_fd).empty(),
            "Path A zero-byte withdrawals must emit 0 frames on wire");

    // Retrying same request_id=5 with old channel_id=4 must fail WORKERLET_PROTOCOL_ERROR;
    // retrying with next monotonic channel_id=5 must succeed immediately!
    require(begin_upgrade(5, 4) == WORKERLET_PROTOCOL_ERROR,
            "reusing withdrawn channel_id=4 must fail monotonically");
    require(begin_upgrade(5, 5) == WORKERLET_OK,
            "reusing withdrawn req_id=5 with monotonic channel_id=5 must succeed");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush upgrade (5, 5)");
    (void)peer_drain_frames(peer_fd);

    // --- 3. Path B1 wire-transmitted ordinary HTTP cancel ---
    require(begin_get(10, true) == WORKERLET_OK, "begin req 10");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush req 10");
    withdrawn = true;
    require(workerlet::cancel_request_with_disposition(worker, 10, &withdrawn) == WORKERLET_OK,
            "cancel wire-transmitted req 10");
    require(!withdrawn, "wire-transmitted req 10 must report withdrawn_locally=false");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush kCancel(10)");
    {
        auto frames = peer_drain_frames(peer_fd);
        require(frames.size() == 2 && frames[0].type == workerlet::protocol::kRequestHead &&
                    frames[1].type == workerlet::protocol::kCancel && frames[1].request_id == 10,
                "Path B1 must emit kRequestHead + kCancel(10)");
    }
    require(begin_get(10, false) == WORKERLET_INVALID_ARGUMENT,
            "retiring Path B1 req 10 must block begin_request");
    require(begin_get(10, true) == WORKERLET_INVALID_ARGUMENT,
            "retiring Path B1 req 10 must block begin_bodyless_request");

    // Peer sends non-terminal kResponseBody (dropped), kTailEntered(10) (delivered!), kError(10)
    // (surfaced + retires pending_cancel_requests), then kTailCompleted(10) (unlocks req 10).
    {
        workerlet::protocol::Frame body;
        body.version = workerlet::protocol::kVersion;
        body.type = workerlet::protocol::kResponseBody;
        body.request_id = 10;
        body.payload = {'x'};
        send_frame_to_client(peer_fd, body);

        workerlet::protocol::Frame entered;
        entered.version = workerlet::protocol::kVersion;
        entered.type = workerlet::protocol::kTailLifecycle;
        entered.request_id = 10;
        workerlet::protocol::TailLifecyclePayload tl;
        tl.event_kind = workerlet::protocol::kTailEntered;
        tl.active_tails_total = 1;
        require(workerlet::protocol::encode_tail_lifecycle(tl, &entered.payload), "enc tail 10");
        send_frame_to_client(peer_fd, entered);

        workerlet::protocol::Frame err_f;
        err_f.version = workerlet::protocol::kVersion;
        err_f.type = workerlet::protocol::kError;
        err_f.request_id = 10;
        const std::string msg = "request canceled";
        err_f.payload.assign(msg.begin(), msg.end());
        send_frame_to_client(peer_fd, err_f);
    }
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.request_id == 10 && ev.status == WORKERLET_TAIL_EVENT_ENTERED,
            "Path B1 must never drop kTailEntered");
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_ERROR &&
                ev.request_id == 10,
            "Path B1 must surface deterministic HTTP terminal");
    // Still blocked by active tail 10!
    require(begin_get(10, true) == WORKERLET_INVALID_ARGUMENT,
            "req 10 still blocked while tail is active");
    {
        workerlet::protocol::Frame done;
        done.version = workerlet::protocol::kVersion;
        done.type = workerlet::protocol::kTailLifecycle;
        done.request_id = 10;
        workerlet::protocol::TailLifecyclePayload tl;
        tl.event_kind = workerlet::protocol::kTailCompleted;
        tl.active_tails_total = 0;
        require(workerlet::protocol::encode_tail_lifecycle(tl, &done.payload), "enc tail 10 done");
        send_frame_to_client(peer_fd, done);
    }
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.request_id == 10 && ev.status == WORKERLET_TAIL_EVENT_COMPLETED,
            "tail 10 completed");
    require(begin_get(10, true) == WORKERLET_OK, "req 10 reusable after HTTP terminal + tail done");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush req 10 reuse");
    (void)peer_drain_frames(peer_fd);

    // --- 4. Path B2 wire-transmitted upgrade cancel + crossing 101 suppression + kChannelAck ---
    withdrawn = true;
    require(workerlet::cancel_request_with_disposition(worker, 5, &withdrawn) == WORKERLET_OK,
            "cancel wire-transmitted upgrade (5, 5)");
    require(!withdrawn, "wire-transmitted upgrade must report withdrawn_locally=false");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush kChannelCancel(5)");
    {
        auto frames = peer_drain_frames(peer_fd);
        require(frames.size() == 1 && frames[0].type == workerlet::protocol::kChannelCancel,
                "Path B2 must emit kChannelCancel");
    }
    require(begin_get(5, true) == WORKERLET_INVALID_ARGUMENT,
            "retiring upgrade req 5 must block reuse");

    // Peer sends crossing 101 ResponseHead (must be validated and suppressed!) followed by
    // kChannelAck(ch=5, kind=1) (must retire pending_cancel_requests[5] and surface CHANNEL_ACK).
    {
        workerlet::protocol::Frame resp101;
        resp101.version = workerlet::protocol::kVersion;
        resp101.type = workerlet::protocol::kResponseHead;
        resp101.flags = workerlet::protocol::kFlagResponseUpgrade;
        resp101.request_id = 5;
        workerlet::protocol::append_u16(&resp101.payload, 101u); // status
        workerlet::protocol::append_u32(&resp101.payload, 0u);   // header_count
        workerlet::protocol::UpgradeTail tail;
        tail.channel_id = 5;
        tail.max_message_bytes = 65536;
        require(workerlet::protocol::encode_upgrade_tail(tail, &resp101.payload),
                "enc upgrade tail");
        send_frame_to_client(peer_fd, resp101);

        workerlet::protocol::Frame ack;
        ack.version = workerlet::protocol::kVersion;
        ack.type = workerlet::protocol::kChannelAck;
        ack.request_id = 0;
        workerlet::protocol::ChannelAckPayload ack_p;
        ack_p.channel_id = 5;
        ack_p.kind = workerlet::protocol::kAckCancel;
        require(workerlet::protocol::encode_channel_ack(ack_p, &ack.payload), "enc ack");
        send_frame_to_client(peer_fd, ack);
    }
    require(next_event(&ev) == WORKERLET_OK && ev.type == WORKERLET_EVENT_CHANNEL_ACK,
            "crossing 101 must be suppressed and kChannelAck(kind=1) surfaced");
    require(begin_get(5, true) == WORKERLET_OK,
            "req 5 reusable after upgrade kChannelAck(kind=1) retirement");

    // --- 5. Negative protocol checks: unknown terminal ---
    {
        workerlet::protocol::Frame f;
        f.version = workerlet::protocol::kVersion;
        f.type = workerlet::protocol::kTailLifecycle;
        f.request_id = 999;
        workerlet::protocol::TailLifecyclePayload tl;
        tl.event_kind = workerlet::protocol::kTailCompleted;
        tl.active_tails_total = 0;
        require(workerlet::protocol::encode_tail_lifecycle(tl, &f.payload), "enc unknown terminal");
        send_frame_to_client(peer_fd, f);
    }
    require(next_event(&ev) == WORKERLET_PROTOCOL_ERROR,
            "unknown tail terminal must return WORKERLET_PROTOCOL_ERROR");

    workerlet_worker_destroy(worker);
    close_socket(peer_fd);
}

void test_channel_registry_tail_task_owner() {
    auto prime_registry = [](workerlet::ChannelRegistry* reg, uint32_t caps) {
        workerlet::protocol::Frame hello_f;
        hello_f.version = workerlet::protocol::kVersion;
        hello_f.type = workerlet::protocol::kHello;
        workerlet::protocol::append_u32(&hello_f.payload, caps);
        workerlet::protocol::append_u32(&hello_f.payload, 0u);
        require(reg->apply(workerlet::ChannelSide::Host, hello_f).accepted, "prime hello");

        workerlet::protocol::Frame ready_f;
        ready_f.version = workerlet::protocol::kVersion;
        ready_f.type = workerlet::protocol::kReady;
        workerlet::protocol::append_u32(&ready_f.payload, caps);
        workerlet::protocol::append_u32(&ready_f.payload, 0u);
        require(reg->apply(workerlet::ChannelSide::Worker, ready_f).accepted, "prime ready");
    };

    auto make_tail_open = []() {
        workerlet::protocol::Frame f;
        f.version = workerlet::protocol::kVersion;
        f.type = workerlet::protocol::kChannelOpen;
        f.request_id = 0;
        workerlet::protocol::ChannelOpenPayload open;
        open.dial_id = 1;
        open.channel_kind = workerlet::protocol::kChannelKindWebSocket;
        open.owner_kind = workerlet::protocol::kOwnerTailTask;
        open.owner_request_id = 42;
        open.max_message_bytes = 65536;
        open.url = "wss://example.com/socket";
        require(workerlet::protocol::encode_channel_open(open, &f.payload), "enc channel open");
        return f;
    };

    // 1. Disallowed when allow_tail_task_owner == false (reject reason 0).
    {
        workerlet::ChannelRegistry::Options opts;
        opts.allow_tail_task_owner = false;
        workerlet::ChannelRegistry reg(opts);
        prime_registry(&reg, workerlet::protocol::kCapDuplexChannel |
                                 workerlet::protocol::kCapChannelLayoutA2);
        const auto res = reg.apply(workerlet::ChannelSide::Worker, make_tail_open());
        require(res.accepted && res.dial_should_reject && res.dial_reject_reason == 0,
                "kOwnerTailTask must be rejected with reason 0 when disallowed");
    }

    // 2. Allowed when allow_tail_task_owner == true.
    {
        workerlet::ChannelRegistry::Options opts;
        opts.allow_tail_task_owner = true;
        workerlet::ChannelRegistry reg(opts);
        prime_registry(&reg, workerlet::protocol::kCapDuplexChannel |
                                 workerlet::protocol::kCapChannelLayoutA2 |
                                 workerlet::protocol::kCapModuleWorker);
        const auto res = reg.apply(workerlet::ChannelSide::Worker, make_tail_open());
        require(res.accepted && !res.dial_should_reject,
                "kOwnerTailTask must be accepted when allowed: " + res.error);
    }
}

} // namespace

int main(int argc, char** argv) {
    const char* worker_path = argc > 1 ? argv[1] : "workerlet-core";
    test_fixed_wire_vectors();
    test_startup_state_validation();
    test_c_abi_v8_options_and_tail_decode(worker_path);
    test_client_tail_and_cancel_state_machine();
    test_channel_registry_tail_task_owner();
    std::printf("PASS: module_worker_wire_abi\n");
    return 0;
}
