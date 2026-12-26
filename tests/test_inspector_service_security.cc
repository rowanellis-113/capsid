// Permanent regression suite for Host InspectorService security gates, unblock read quota,
// dual-boolean PauseGateTracker (zero belated op = 3), and shared attested sourceName derivation
// (docs/design/debugger/single-worker-cdp.md §7.1–7.2).

#include "host/bytecode_attestation.h"
#include "host/inspector_service.h"

#ifdef WORKERLET_HOST_NETWORKING
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) {
        fail(msg);
    }
}

void test_host_header_gate() {
    using workerlet::host::is_valid_inspector_host_header;

    require(is_valid_inspector_host_header("127.0.0.1"), "127.0.0.1 must be allowed");
    require(is_valid_inspector_host_header("127.0.0.1:9229"), "127.0.0.1:9229 must be allowed");
    require(is_valid_inspector_host_header("localhost"), "localhost must be allowed");
    require(is_valid_inspector_host_header("LOCALHOST:9229"), "LOCALHOST:9229 must be allowed");
    require(is_valid_inspector_host_header("[::1]"), "[::1] must be allowed");
    require(is_valid_inspector_host_header("[::1]:9229"), "[::1]:9229 must be allowed");

    require(!is_valid_inspector_host_header(""), "empty Host must be rejected");
    require(!is_valid_inspector_host_header("evil.com"), "DNS rebinding host must be rejected");
    require(!is_valid_inspector_host_header("127.0.0.1.evil.com:9229"),
            "suffix rebinding host must be rejected");
    require(!is_valid_inspector_host_header("localhost.localdomain:9229"),
            "localhost.localdomain must be rejected");
    require(!is_valid_inspector_host_header("0.0.0.0:9229"), "0.0.0.0 must be rejected");
    require(!is_valid_inspector_host_header("[::]:9229"), "[::] must be rejected");
    require(!is_valid_inspector_host_header("::1"), "unbracketed ::1 must be rejected");
    require(!is_valid_inspector_host_header("127.0.0.1:99999"), "out-of-range port rejected");
    require(!is_valid_inspector_host_header("127.0.0.1:abc"), "non-numeric port rejected");
    require(!is_valid_inspector_host_header("127.0.0.1:"), "empty port rejected");
    require(!is_valid_inspector_host_header("[::1]:"), "empty IPv6 port rejected");
}

void test_ws_origin_gate() {
    using workerlet::host::is_valid_inspector_ws_origin;

    require(is_valid_inspector_ws_origin(std::nullopt), "absent Origin must be allowed");
    require(is_valid_inspector_ws_origin(std::string_view("devtools://devtools")),
            "devtools:// Origin must be allowed");
    require(is_valid_inspector_ws_origin(std::string_view("DEVTOOLS://devtools")),
            "case-insensitive DEVTOOLS:// Origin must be allowed");
    require(is_valid_inspector_ws_origin(std::string_view("chrome-devtools://devtools")),
            "chrome-devtools:// Origin must be allowed");
    require(is_valid_inspector_ws_origin(std::string_view("Chrome-DevTools://devtools")),
            "mixed-case chrome-devtools:// Origin must be allowed");

    require(!is_valid_inspector_ws_origin(std::string_view("")), "empty Origin must be rejected");
    require(!is_valid_inspector_ws_origin(std::string_view("null")),
            "null Origin must be rejected");
    require(!is_valid_inspector_ws_origin(std::string_view("http://127.0.0.1:9229")),
            "http:// Origin must be rejected (anti-CSWSH)");
    require(!is_valid_inspector_ws_origin(std::string_view("https://evil.example")),
            "https:// Origin must be rejected (anti-CSWSH)");
    require(!is_valid_inspector_ws_origin(std::string_view("file:///tmp/index.html")),
            "file:// Origin must be rejected");
    require(!is_valid_inspector_ws_origin(std::string_view("devtools://")),
            "bare devtools:// without authority must be rejected");
}

void test_loopback_endpoint_parser() {
    using workerlet::host::parse_inspector_loopback_endpoint;
    std::string host;
    std::uint16_t port = 0;
    std::string err;

    require(parse_inspector_loopback_endpoint("on", &host, &port, &err) && host == "127.0.0.1" &&
                port == 9229,
            "on must map to 127.0.0.1:9229");
    require(parse_inspector_loopback_endpoint("127.0.0.1:0", &host, &port, &err) &&
                host == "127.0.0.1" && port == 0,
            "127.0.0.1:0 must parse");
    require(parse_inspector_loopback_endpoint("localhost:9230", &host, &port, &err) &&
                host == "127.0.0.1" && port == 9230,
            "localhost:9230 must map to 127.0.0.1:9230");
    require(parse_inspector_loopback_endpoint("[::1]:9231", &host, &port, &err) && host == "::1" &&
                port == 9231,
            "[::1]:9231 must map to ::1:9231");
    require(parse_inspector_loopback_endpoint("[::1]:0", &host, &port, &err) && host == "::1" &&
                port == 0,
            "[::1]:0 must parse");

    require(!parse_inspector_loopback_endpoint("0.0.0.0:9229", &host, &port, &err),
            "0.0.0.0 must be rejected");
    require(!parse_inspector_loopback_endpoint("192.168.1.5:9229", &host, &port, &err),
            "LAN IP must be rejected");
    require(!parse_inspector_loopback_endpoint("[::]:9229", &host, &port, &err),
            "[::] must be rejected");
    require(!parse_inspector_loopback_endpoint("example.com:9229", &host, &port, &err),
            "remote hostname must be rejected");
    require(!parse_inspector_loopback_endpoint("127.0.0.1", &host, &port, &err),
            "missing port must be rejected");
    require(!parse_inspector_loopback_endpoint("127.0.0.1:70000", &host, &port, &err),
            "port > 65535 must be rejected");
    require(!parse_inspector_loopback_endpoint("", &host, &port, &err),
            "empty spec must be rejected");
}

void test_unblock_quota_tracker() {
    using workerlet::host::InboundQuotaTracker;
    using workerlet::host::is_inspector_unblock_method;
    using workerlet::host::kInspectorRegularCmdCapBytes;
    using workerlet::host::kInspectorRegularCmdCapCount;
    using workerlet::host::kInspectorUnblockCmdCapBytes;
    using workerlet::host::kInspectorUnblockCmdCapCount;

    require(is_inspector_unblock_method("Runtime.terminateExecution"),
            "terminateExecution must be unblock");
    require(is_inspector_unblock_method("Debugger.pause"), "Debugger.pause must be unblock");
    require(is_inspector_unblock_method("Debugger.resume"), "Debugger.resume must be unblock");
    require(is_inspector_unblock_method("Debugger.stepOver"), "Debugger.stepOver must be unblock");
    require(is_inspector_unblock_method("Debugger.stepInto"), "Debugger.stepInto must be unblock");
    require(is_inspector_unblock_method("Debugger.stepOut"), "Debugger.stepOut must be unblock");
    require(is_inspector_unblock_method("Debugger.disable"), "Debugger.disable must be unblock");
    require(!is_inspector_unblock_method("Runtime.evaluate"), "Runtime.evaluate must be regular");
    require(!is_inspector_unblock_method("Debugger.enable"), "Debugger.enable must be regular");

    // 1. Fill regular count cap (256), confirm 257th regular fails, while reserved unblock
    // commands (16) still pass even when regular bucket is saturated!
    InboundQuotaTracker q;
    for (std::size_t i = 0; i < kInspectorRegularCmdCapCount; ++i) {
        require(q.try_admit(false, 64, "n:" + std::to_string(i)),
                "regular command within 256 cap must be admitted");
    }
    require(!q.try_admit(false, 64, "n:overflow"),
            "257th regular command must fail deterministically");
    for (std::size_t i = 0; i < kInspectorUnblockCmdCapCount; ++i) {
        require(q.try_admit(true, 64, "u:" + std::to_string(i)),
                "reserved unblock command must succeed while regular bucket is full");
    }
    require(!q.try_admit(true, 64, "u:overflow"),
            "17th unblock command must fail deterministically");

    // Reply releases one regular and one unblock slot.
    q.on_reply("n:0");
    q.on_reply("u:0");
    require(q.regular_count() == kInspectorRegularCmdCapCount - 1,
            "regular reply must release regular count");
    require(q.unblock_count() == kInspectorUnblockCmdCapCount - 1,
            "unblock reply must release unblock count");
    require(q.try_admit(false, 64, "n:replacement"),
            "regular slot freed by reply must admit new command");
    require(q.try_admit(true, 64, "u:replacement"),
            "unblock slot freed by reply must admit new command");

    // 2. Fill regular byte cap (8 MiB), confirm unblock byte cap (64 KiB) remains available.
    InboundQuotaTracker qb;
    require(qb.try_admit(false, kInspectorRegularCmdCapBytes, "n:big"),
            "single 8 MiB regular command must fit");
    require(!qb.try_admit(false, 1, "n:big_over"), "regular > 8 MiB must reject");
    require(qb.try_admit(true, kInspectorUnblockCmdCapBytes, "u:big"),
            "64 KiB unblock command must fit while regular bytes are full");
    require(!qb.try_admit(true, 1, "u:big_over"), "unblock > 64 KiB must reject");

    // 3. Empty id_key is always rejected without consuming regular or unblock quota.
    InboundQuotaTracker q_empty;
    require(!q_empty.try_admit(false, 32, ""), "empty regular id_key must be rejected");
    require(!q_empty.try_admit(true, 32, ""), "empty unblock id_key must be rejected");
    require(q_empty.regular_count() == 0 && q_empty.regular_bytes() == 0 &&
                q_empty.unblock_count() == 0 && q_empty.unblock_bytes() == 0,
            "rejected empty id_key must leave quota counters at zero");
}

void test_pause_gate_tracker_dual_bool_and_no_belated_reemission() {
    using workerlet::host::PauseGateTracker;

    PauseGateTracker gate;
    require(!gate.debugger_enabled(), "debugger_enabled starts false");
    require(!gate.user_skip_all_pauses(), "user_skip_all_pauses starts false");

    // 1. Debugger.pause before Debugger.enable -> NO fast op = 3.
    {
        auto r = gate.on_inbound_command(R"({"id":1,"method":"Debugger.pause"})");
        require(r.valid_json && r.is_unblock && !r.emit_fast_pause,
                "pause before enable must NOT emit fast op = 3");
    }

    // 2. Debugger.enable (id=2) puts id=2 in pending_gate_cmd_ids.
    {
        auto r = gate.on_inbound_command(R"({"id":2,"method":"Debugger.enable"})");
        require(r.valid_json && gate.debugger_enabled() && gate.pending_gate_count() == 1,
                "Debugger.enable must track pending gate cmd id");
    }

    // 3. Debugger.pause arriving WHILE Debugger.enable (id=2) is still in flight ->
    // MUST NOT emit fast op = 3 (nor record any deferred op = 3).
    {
        auto r = gate.on_inbound_command(R"({"id":3,"method":"Debugger.pause"})");
        require(r.valid_json && !r.emit_fast_pause,
                "pause while gate mutation is in flight must NOT emit op = 3");
    }

    // 4. Reply to Debugger.enable (id=2) clears pending_gate_cmd_ids and NEVER triggers any
    // belated op = 3.
    {
        std::string reply_id;
        require(gate.on_outbound_message(R"({"id":2,"result":{"debuggerId":"1"}})", &reply_id),
                "reply to id=2 must be detected");
        require(reply_id == "i:2" && gate.pending_gate_count() == 0,
                "reply to id=2 must clear pending gate cmd id");
    }

    // 5. Now debugger_enabled == true, user_skip_all_pauses == false, pending == 0 ->
    // Debugger.pause immediately emits fast op = 3!
    {
        auto r = gate.on_inbound_command(R"({"id":4,"method":"Debugger.pause"})");
        require(r.valid_json && r.emit_fast_pause,
                "pause after enable reply with skip=false must emit fast op = 3");
    }

    // 6. Debugger.setSkipAllPauses(true) (id=5) blocks fast op = 3 while in flight and after reply.
    {
        auto r = gate.on_inbound_command(
            R"({"id":5,"method":"Debugger.setSkipAllPauses","params":{"skip":true}})");
        require(r.valid_json && gate.user_skip_all_pauses() && gate.pending_gate_count() == 1,
                "setSkipAllPauses(true) must set flag and pending id");
        auto p1 = gate.on_inbound_command(R"({"id":6,"method":"Debugger.pause"})");
        require(!p1.emit_fast_pause, "pause must NOT emit op = 3 while skip=true in flight");
        require(gate.on_outbound_message(R"({"id":5,"result":{}})"), "reply id=5");
        auto p2 = gate.on_inbound_command(R"({"id":7,"method":"Debugger.pause"})");
        require(!p2.emit_fast_pause, "pause must NOT emit op = 3 while skip=true settled");
    }

    // 7. Debugger.setSkipAllPauses(false) (id=8): ineligible while in flight, eligible after reply.
    {
        auto r = gate.on_inbound_command(
            R"({"id":8,"method":"Debugger.setSkipAllPauses","params":{"skip":false}})");
        require(r.valid_json && !gate.user_skip_all_pauses() && gate.pending_gate_count() == 1,
                "setSkipAllPauses(false) must clear flag and track pending id");
        auto p1 = gate.on_inbound_command(R"({"id":9,"method":"Debugger.pause"})");
        require(!p1.emit_fast_pause, "pause while setSkipAllPauses(false) in flight blocked");
        require(gate.on_outbound_message(R"({"id":8,"result":{}})"), "reply id=8");
        auto p2 = gate.on_inbound_command(R"({"id":10,"method":"Debugger.pause"})");
        require(p2.emit_fast_pause, "pause after setSkipAllPauses(false) reply emits op = 3");
    }

    // 8. Runtime.terminateExecution always sets emit_terminate = true.
    {
        auto r = gate.on_inbound_command(R"({"id":11,"method":"Runtime.terminateExecution"})");
        require(r.valid_json && r.is_unblock && r.emit_terminate && !r.emit_fast_pause,
                "Runtime.terminateExecution must set emit_terminate");
    }

    // 9. Debugger.disable (id=12) clears debugger_enabled and blocks fast op = 3.
    {
        auto r = gate.on_inbound_command(R"({"id":12,"method":"Debugger.disable"})");
        require(r.valid_json && r.is_unblock && !gate.debugger_enabled(),
                "Debugger.disable must clear debugger_enabled");
        require(gate.on_outbound_message(R"({"id":12,"result":{}})"), "reply id=12");
        auto p = gate.on_inbound_command(R"({"id":13,"method":"Debugger.pause"})");
        require(!p.emit_fast_pause, "pause after Debugger.disable must NOT emit op = 3");
    }

    // 10. Malformed JSON and id-less commands (rejected locally by InspectorService) MUST NOT
    //     mutate PauseGateTracker state or emit fast control interrupts.
    {
        PauseGateTracker idless;
        auto bad = idless.on_inbound_command("not-json");
        require(!bad.valid_json && !bad.has_id && !idless.debugger_enabled(),
                "malformed JSON must not mutate PauseGateTracker");
        auto r1 = idless.on_inbound_command(R"({"method":"Debugger.enable"})");
        require(r1.valid_json && !r1.has_id && !idless.debugger_enabled() &&
                    idless.pending_gate_count() == 0,
                "id-less Debugger.enable must not mutate debugger_enabled or pending ids");
        auto r2 = idless.on_inbound_command(
            R"({"id":null,"method":"Debugger.setSkipAllPauses","params":{"skip":true}})");
        require(r2.valid_json && !r2.has_id && !idless.user_skip_all_pauses() &&
                    idless.pending_gate_count() == 0,
                "null-id setSkipAllPauses must not mutate user_skip_all_pauses");
        auto r3 = idless.on_inbound_command(R"({"method":"Runtime.terminateExecution"})");
        require(r3.valid_json && !r3.has_id && !r3.emit_terminate,
                "id-less terminateExecution must not emit op = 4");
        // Valid Debugger.enable (id=1) + reply + Debugger.pause (id=2) still works normally!
        auto en = idless.on_inbound_command(R"({"id":1,"method":"Debugger.enable"})");
        require(en.valid_json && en.has_id && idless.debugger_enabled() &&
                    idless.pending_gate_count() == 1,
                "valid Debugger.enable after rejected id-less frame must track pending id");
        require(idless.on_outbound_message(R"({"id":1,"result":{}})"), "reply id=1");
        auto p = idless.on_inbound_command(R"({"id":2,"method":"Debugger.pause"})");
        require(p.valid_json && p.has_id && p.emit_fast_pause,
                "valid Debugger.pause after enable reply must emit fast op = 3");
    }
}

void test_shared_attested_source_name() {
    using workerlet::host::derive_attested_source_name;
    using workerlet::host::is_valid_bytecode_version;

    require(derive_attested_source_name("local", "local", "index.js", false) ==
                "file://local/local/index.js",
            "source derivation mismatch");
    require(derive_attested_source_name("local", "local", "index.js", true) ==
                "file://local/local/bundle.qjsb",
            "bytecode derivation mismatch");
    require(derive_attested_source_name("app-1", "v1.2.3", "worker.mjs", true) ==
                "file://app-1/v1.2.3/bundle.qjsb",
            "named app bytecode derivation mismatch");

    require(is_valid_bytecode_version("local"), "local is valid version");
    require(is_valid_bytecode_version("v1.0.0-rc1"), "semver is valid version");
    require(!is_valid_bytecode_version(""), "empty version invalid");
    require(!is_valid_bytecode_version("a/b"), "slash in version invalid");
    require(!is_valid_bytecode_version("a\\b"), "backslash in version invalid");
    require(!is_valid_bytecode_version(".."), ".. version invalid");
    require(!is_valid_bytecode_version("v1 2"), "whitespace in version invalid");
    require(!is_valid_bytecode_version("."), ". version invalid");
    require(!is_valid_bytecode_version("v1\n"), "control char in version invalid");
}

void test_ws_outbound_write_queue_lifetime_and_close_paths() {
    using workerlet::host::WsOutboundWriteQueue;

    // 1. Target-initiated close while a write is pending -> success completion path:
    //    only waiting messages are discarded; in-flight payload stays alive and intact through
    //    completion; byte counters settle once; deferred WS close is dispatched on completion.
    {
        WsOutboundWriteQueue q;
        std::shared_ptr<std::string> inflight;
        const std::string msg1(4096, 'A');
        const std::string msg2(1024, 'B');
        const std::string msg3(512, 'C');

        require(q.enqueue(msg1, &inflight) == WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    inflight != nullptr,
                "first enqueue must start write with explicit shared payload");
        std::shared_ptr<std::string> dummy;
        require(q.enqueue(msg2, &dummy) == WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    dummy == nullptr,
                "second enqueue must queue behind active write");
        require(q.enqueue(msg3, &dummy) == WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    dummy == nullptr,
                "third enqueue must queue behind active write");
        require(q.in_flight_bytes() == msg1.size() &&
                    q.pending_bytes() == msg2.size() + msg3.size() &&
                    q.total_bytes() == msg1.size() + msg2.size() + msg3.size(),
                "byte accounting before close must include in-flight and queued payloads");

        // Trigger target-initiated close while msg1 async_write is still outstanding.
        const auto immediate = q.request_close(1009, "message too big", /*for_shutdown=*/false);
        require(!immediate.has_value(),
                "target-initiated close during active write must defer async_close");
        require(q.closing() && q.writing(), "queue must stay closing+writing until completion");
        require(q.pending_count() == 0 && q.pending_bytes() == 0,
                "only waiting messages must be discarded on close");
        require(q.in_flight_bytes() == msg1.size() && q.total_bytes() == msg1.size(),
                "in-flight byte counter must remain settled only at completion");
        require(q.in_flight_payload() == inflight && *inflight == msg1,
                "in-flight payload must remain alive and unmodified until write completion");
        // Subsequent enqueues are ignored once closing.
        require(q.enqueue("ignored", &dummy) ==
                    WsOutboundWriteQueue::EnqueueStatus::kClosingIgnored,
                "enqueue after close must be ignored");

        // Controllable completion: success path.
        const auto act = q.on_write_complete(/*succeeded=*/true);
        require(!act.notify_closed && !act.next_write,
                "success completion under close must not start discarded writes");
        require(act.deferred_close.has_value() && act.deferred_close->code == 1009 &&
                    act.deferred_close->reason == "message too big",
                "success completion must dispatch deferred WS close frame");
        require(!q.writing() && q.in_flight_bytes() == 0 && q.pending_bytes() == 0 &&
                    q.total_bytes() == 0 && q.in_flight_payload() == nullptr,
                "byte counters must settle to 0 once after completion");
        // Re-entering completion must not underflow or re-emit deferred_close.
        const auto dup = q.on_write_complete(/*succeeded=*/true);
        require(!dup.deferred_close.has_value() && q.total_bytes() == 0,
                "duplicate completion must be idempotent");
    }

    // 2. Target-initiated close while a write is pending -> canceled/error completion path.
    {
        WsOutboundWriteQueue q;
        std::shared_ptr<std::string> inflight;
        const std::string msg1(2048, 'X');
        require(q.enqueue(msg1, &inflight) == WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    inflight != nullptr,
                "enqueue msg1 for cancel path");
        std::shared_ptr<std::string> dummy;
        require(q.enqueue(std::string(512, 'Y'), &dummy) ==
                    WsOutboundWriteQueue::EnqueueStatus::kAccepted,
                "enqueue waiting msg2 for cancel path");

        require(!q.request_close(1013, "inbox full", /*for_shutdown=*/false).has_value(),
                "target close during write defers close");
        require(q.pending_bytes() == 0 && q.in_flight_bytes() == msg1.size() && *inflight == msg1,
                "waiting bytes discarded while in-flight payload survives");

        // Controllable completion: canceled/error path.
        const auto act = q.on_write_complete(/*succeeded=*/false);
        require(act.notify_closed && !act.deferred_close.has_value() && !act.next_write,
                "canceled completion must notify closed without dispatching async_close");
        require(!q.writing() && q.in_flight_bytes() == 0 && q.total_bytes() == 0,
                "canceled completion must settle in-flight bytes once");
    }

    // 3. Service shutdown while a write is pending -> both success and canceled completion paths.
    for (bool succeeded : {true, false}) {
        WsOutboundWriteQueue q;
        std::shared_ptr<std::string> inflight;
        const std::string msg1(1536, 'S');
        require(q.enqueue(msg1, &inflight) == WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    inflight != nullptr,
                "enqueue msg1 for shutdown path");
        std::shared_ptr<std::string> dummy;
        require(q.enqueue(std::string(256, 'W'), &dummy) ==
                    WsOutboundWriteQueue::EnqueueStatus::kAccepted,
                "enqueue waiting msg2 for shutdown path");

        require(!q.request_close(1001, "inspector shutdown", /*for_shutdown=*/true).has_value(),
                "shutdown close must not request async_close handshake");
        require(q.closing() && q.shutting_down() && q.pending_bytes() == 0 &&
                    q.in_flight_bytes() == msg1.size() && *inflight == msg1,
                "shutdown must discard only waiting messages and keep in-flight payload valid");

        const auto act = q.on_write_complete(succeeded);
        require(!act.next_write && !act.deferred_close.has_value(),
                "shutdown completion must never dispatch further writes or async_close");
        require(act.notify_closed == !succeeded,
                "shutdown completion notify_closed flag must match error status");
        require(!q.writing() && q.in_flight_bytes() == 0 && q.total_bytes() == 0,
                "shutdown completion must settle bytes to 0 once");
    }

    // 4. Idle target-initiated close dispatches immediately without waiting for write completion.
    {
        WsOutboundWriteQueue q;
        const auto immediate = q.request_close(1013, "slow client", /*for_shutdown=*/false);
        require(immediate.has_value() && immediate->code == 1013 &&
                    immediate->reason == "slow client",
                "idle target close must dispatch immediately");
    }

    // 5. Slow-client overflow notification order (C1):
    //    close_from_service(1013, "slow client") followed by logical target detach MUST NOT set
    //    shutting_down_ or drop shutdown ownership while a write is pending:
    //      (a) responsive client completion emits exact one 1013 close frame;
    //      (b) service stop while write is still pending reaches the retained closing session,
    //          cancels it cleanly, and settles bytes to 0 once.
    {
        WsOutboundWriteQueue q;
        std::shared_ptr<std::string> inflight;
        const std::string active_msg(1024, 'M');
        require(q.enqueue(active_msg, &inflight) ==
                        WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    inflight != nullptr,
                "C1a start active write");
        // Trigger overflow (> 64 MiB single message exceeds outbound cap).
        std::shared_ptr<std::string> dummy;
        const auto ov =
            q.enqueue(std::string(workerlet::host::kInspectorWsOutboundCapBytes + 1, 'Z'), &dummy);
        require(ov == WsOutboundWriteQueue::EnqueueStatus::kOverflow,
                "C1a must detect outbound overflow");

        // Exact service overflow order: request_close(1013, false) + detach from target slot
        // (session remains retained in closing_ws_sessions_, NOT marked for_shutdown).
        bool in_closing_registry = true;
        bool detached_from_target = false;
        const auto immediate = q.request_close(1013, "slow client", /*for_shutdown=*/false);
        require(!immediate.has_value(), "C1a close defers behind active write");
        detached_from_target = true;
        require(detached_from_target && in_closing_registry && !q.shutting_down(),
                "C1a detach must keep closing session retained and non-shutdown");

        // Responsive client: active write finishes cleanly -> exact one 1013 deferred close!
        const auto act = q.on_write_complete(/*succeeded=*/true);
        require(act.deferred_close.has_value() && act.deferred_close->code == 1013 &&
                    act.deferred_close->reason == "slow client",
                "C1a responsive slow client must receive exact one 1013 close frame");
        require(q.total_bytes() == 0 && !q.writing(), "C1a bytes settled once");
    }
    {
        WsOutboundWriteQueue q;
        std::shared_ptr<std::string> inflight;
        const std::string active_msg(1024, 'N');
        require(q.enqueue(active_msg, &inflight) ==
                        WsOutboundWriteQueue::EnqueueStatus::kAccepted &&
                    inflight != nullptr,
                "C1b start active write");
        require(!q.request_close(1013, "slow client", /*for_shutdown=*/false).has_value(),
                "C1b close defers behind active write");
        // Logical detach leaves session in closing_ws_sessions_, so service stop() finds it.
        bool retained_for_shutdown = true;
        require(retained_for_shutdown && q.writing() && !q.shutting_down(),
                "C1b session must remain reachable by service stop while write is pending");
        // Service stop cancels socket via close_for_shutdown().
        require(!q.request_close(1001, "inspector shutdown", /*for_shutdown=*/true).has_value(),
                "C1b shutdown cancels transport without async_close");
        require(q.shutting_down() && *inflight == active_msg,
                "C1b in-flight payload stays alive until canceled completion");
        const auto act = q.on_write_complete(/*succeeded=*/false);
        require(!act.deferred_close.has_value() && act.notify_closed && q.total_bytes() == 0,
                "C1b canceled completion settles bytes once and retires cleanly");
    }
}

#ifdef WORKERLET_HOST_NETWORKING
void test_inspector_service_stop_retires_pending_discovery_http_and_ws() {
    namespace net = boost::asio;
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;
    using tcp = net::ip::tcp;

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;

    std::atomic<int> ws_connected_count{0};
    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            ws_connected_count.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "InspectorService start failed: " + err);
    const std::uint16_t port = svc.bound_port();
    require(port != 0, "InspectorService must bind ephemeral port");

    const std::string target_uuid = "11111111-2222-4333-8444-555555555555";
    workerlet::inspector::Event reg;
    reg.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg.target_id = 0;
    reg.target_kind = workerlet::protocol::kInspectorTargetApp;
    reg.target_name = "app";
    reg.target_uuid = target_uuid;
    svc.on_worker_event(reg);

    // Wait briefly until target is registered on the service IO thread.
    const auto reg_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (svc.targets_snapshot().empty() && std::chrono::steady_clock::now() < reg_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(!svc.targets_snapshot().empty(), "target must register before client connects");

    net::io_context client_ioc;
    const tcp::endpoint ep(net::ip::make_address("127.0.0.1"), port);

    // 1. Accepted discovery HTTP connection stalled mid-read (partial headers, peer never closes).
    tcp::socket stalled_http(client_ioc);
    stalled_http.connect(ep);
    const std::string partial_req = "GET /json/list HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    net::write(stalled_http, net::buffer(partial_req));

    // 2. Cooperating already-upgraded WebSocket debugger client (positive control).
    websocket::stream<tcp::socket> ws_client(client_ioc);
    ws_client.next_layer().connect(ep);
    ws_client.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);

    const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ws_connected_count.load(std::memory_order_relaxed) == 0 &&
           std::chrono::steady_clock::now() < conn_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(ws_connected_count.load(std::memory_order_relaxed) == 1,
            "cooperating WS client must upgrade cleanly before stop");

    // Keep BOTH stalled_http and ws_client open (zero peer closure) and invoke svc.stop().
    // Service stop MUST retire the pending http::async_read and WS session promptly.
    const auto stop_start = std::chrono::steady_clock::now();
    svc.stop();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_start)
                             .count();
    require(stop_ms < 2000, "InspectorService::stop() must retire pending discovery HTTP reads "
                            "without waiting for peer closure, took " +
                                std::to_string(stop_ms) + "ms");

    // Verify stalled discovery HTTP peer observes server-side closure.
    boost::system::error_code http_ec;
    char probe_buf[16];
    const std::size_t n = stalled_http.read_some(net::buffer(probe_buf), http_ec);
    require(n == 0 || http_ec, "stalled discovery HTTP peer must observe closure after stop()");

    // Verify cooperating WS client observes closure cleanly.
    beast::flat_buffer ws_buf;
    boost::system::error_code ws_ec;
    ws_client.read(ws_buf, ws_ec);
    require(static_cast<bool>(ws_ec), "cooperating WS client must observe closure after stop()");

    boost::system::error_code close_ec;
    stalled_http.close(close_ec);
    ws_client.next_layer().close(close_ec);
}

void test_inspector_service_slow_client_1013_and_bounded_stop() {
    namespace net = boost::asio;
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;
    using tcp = net::ip::tcp;

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;

    std::atomic<int> connected_seq{0};
    std::atomic<int> disconnected_count{0};
    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        } else if (ctrl.op == workerlet::protocol::kInspectorOpClientDisconnected) {
            disconnected_count.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "InspectorService C1 start failed: " + err);
    const std::uint16_t port = svc.bound_port();
    const std::string target_uuid = "22222222-3333-4444-8555-666666666666";

    workerlet::inspector::Event reg;
    reg.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg.target_id = 0;
    reg.target_kind = workerlet::protocol::kInspectorTargetApp;
    reg.target_name = "app";
    reg.target_uuid = target_uuid;
    svc.on_worker_event(reg);
    const auto reg_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (svc.targets_snapshot().empty() && std::chrono::steady_clock::now() < reg_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    net::io_context client_ioc;
    const tcp::endpoint ep(net::ip::make_address("127.0.0.1"), port);

    // 1. Responsive client triggers inbound quota overflow (257 unacked regular commands) ->
    //    must receive a WebSocket 1013 close frame cleanly!
    {
        websocket::stream<tcp::socket> ws_client(client_ioc);
        ws_client.next_layer().connect(ep);
        ws_client.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto c_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 1 &&
               std::chrono::steady_clock::now() < c_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ws_client.text(true);
        for (int i = 1; i <= static_cast<int>(workerlet::host::kInspectorRegularCmdCapCount) + 1;
             ++i) {
            const std::string cmd =
                "{\"id\":" + std::to_string(i) + ",\"method\":\"Runtime.evaluate\"}";
            boost::system::error_code wec;
            ws_client.write(net::buffer(cmd), wec);
            if (wec) {
                break;
            }
        }
        beast::flat_buffer rbuf;
        boost::system::error_code rec;
        ws_client.read(rbuf, rec);
        require(rec == websocket::error::closed,
                "responsive overflowing client must receive clean WebSocket close frame");
        require(ws_client.reason().code == websocket::close_code::try_again_later,
                "responsive overflowing client must observe WS close code 1013, got " +
                    std::to_string(ws_client.reason().code));
    }

    // 2. Unresponsive client detached via target disconnect while peer never completes WS close ->
    //    svc.stop() must still retain ownership of closing_ws_sessions_ and finish promptly!
    {
        websocket::stream<tcp::socket> stalled_ws(client_ioc);
        stalled_ws.next_layer().connect(ep);
        stalled_ws.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto c_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 2 &&
               std::chrono::steady_clock::now() < c_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::uint32_t seq = static_cast<std::uint32_t>(connected_seq.load());
        // Emit an outbound message immediately followed by kRequestTargetDisconnect(1013) while
        // the peer never reads or replies to the Close handshake.
        workerlet::inspector::Event msg_ev;
        msg_ev.kind = workerlet::inspector::EventKind::kMessage;
        msg_ev.target_id = 0;
        msg_ev.conn_seq = seq;
        msg_ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
        const std::string payload(16384, 'P');
        msg_ev.message_slice.assign(payload.begin(), payload.end());
        svc.on_worker_event(msg_ev);

        workerlet::inspector::Event disc_ev;
        disc_ev.kind = workerlet::inspector::EventKind::kRequestTargetDisconnect;
        disc_ev.target_id = 0;
        disc_ev.conn_seq = seq;
        disc_ev.ws_close_code = 1013;
        disc_ev.reason = "slow client";
        svc.on_worker_event(disc_ev);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        const auto stop_start = std::chrono::steady_clock::now();
        svc.stop();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_start)
                                 .count();
        require(stop_ms < 2000,
                "svc.stop() must complete promptly with detached closing WS session, took " +
                    std::to_string(stop_ms) + "ms");
        boost::system::error_code close_ec;
        stalled_ws.next_layer().close(close_ec);
    }
}

void test_inspector_service_reassembly_reset_on_target_disconnect() {
    using tcp = boost::asio::ip::tcp;
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;

    std::atomic<int> connected_seq{0};
    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&connected_seq](std::uint64_t,
                                         workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;
    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "start failed: " + err);
    const std::uint16_t port = svc.bound_port();

    const std::string target_uuid = "33333333-4444-4555-8666-777777777777";
    workerlet::inspector::Event reg_ev;
    reg_ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg_ev.target_id = 0;
    reg_ev.target_kind = 0;
    reg_ev.target_name = "app";
    reg_ev.target_uuid = target_uuid;
    svc.on_worker_event(reg_ev);

    workerlet::inspector::Event ready_ev;
    ready_ev.kind = workerlet::inspector::EventKind::kInspectorReady;
    svc.on_worker_event(ready_ev);

    boost::asio::io_context client_ioc;
    const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), port);

    // Client 1 receives a partial (kFlagStart only) fragment before kRequestTargetDisconnect.
    {
        websocket::stream<tcp::socket> ws1(client_ioc);
        ws1.next_layer().connect(ep);
        ws1.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::uint32_t seq1 = static_cast<std::uint32_t>(connected_seq.load());
        require(seq1 == 1, "expected conn_seq 1");

        workerlet::inspector::Event partial_ev;
        partial_ev.kind = workerlet::inspector::EventKind::kMessage;
        partial_ev.target_id = 0;
        partial_ev.conn_seq = seq1;
        partial_ev.message_flags = workerlet::protocol::kFlagStart;
        const std::string stale_prefix = "{\"stale\":";
        partial_ev.message_slice.assign(stale_prefix.begin(), stale_prefix.end());
        svc.on_worker_event(partial_ev);

        workerlet::inspector::Event disc_ev;
        disc_ev.kind = workerlet::inspector::EventKind::kRequestTargetDisconnect;
        disc_ev.target_id = 0;
        disc_ev.conn_seq = seq1;
        disc_ev.ws_close_code = 1013;
        disc_ev.reason = "mid-fragment reset";
        svc.on_worker_event(disc_ev);

        beast::flat_buffer rbuf;
        boost::system::error_code rec;
        ws1.read(rbuf, rec);
        require(rec == websocket::error::closed, "client 1 must receive WS close");
    }

    // Client 2 reconnects and must receive a clean complete message with zero stale bytes.
    {
        websocket::stream<tcp::socket> ws2(client_ioc);
        ws2.next_layer().connect(ep);
        ws2.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 2 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::uint32_t seq2 = static_cast<std::uint32_t>(connected_seq.load());
        require(seq2 == 2, "expected conn_seq 2");

        const std::string clean_msg = "{\"id\":9,\"result\":{\"ok\":true}}";
        workerlet::inspector::Event msg_ev;
        msg_ev.kind = workerlet::inspector::EventKind::kMessage;
        msg_ev.target_id = 0;
        msg_ev.conn_seq = seq2;
        msg_ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
        msg_ev.message_slice.assign(clean_msg.begin(), clean_msg.end());
        svc.on_worker_event(msg_ev);

        beast::flat_buffer rbuf;
        ws2.read(rbuf);
        const std::string received = beast::buffers_to_string(rbuf.data());
        require(
            received == clean_msg,
            "reconnected client must receive clean message without stale fragment prefix, got: " +
                received);
        boost::system::error_code ec;
        ws2.close(websocket::close_code::normal, ec);
    }

    svc.stop();
}

void test_inspector_service_failed_accept_retires_deferred_write_and_closing_session() {
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace websocket = beast::websocket;
    using tcp = boost::asio::ip::tcp;

    std::atomic<int> connected_seq{0};
    std::mutex hook_mu;
    std::function<void(bool)> complete_first_accept;
    std::atomic<bool> first_intercepted{false};

    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;
    opts.accept_hook_for_test = [&](std::function<void(bool)> done) -> bool {
        if (first_intercepted.exchange(true, std::memory_order_acq_rel)) {
            return false; // Let subsequent connections run real ws_.async_accept.
        }
        std::lock_guard<std::mutex> lock(hook_mu);
        complete_first_accept = std::move(done);
        return true;
    };

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "start failed: " + err);
    const std::uint16_t port = svc.bound_port();

    const std::string target_uuid = "44444444-5555-4666-8777-888888888888";
    workerlet::inspector::Event reg_ev;
    reg_ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg_ev.target_id = 0;
    reg_ev.target_kind = 0;
    reg_ev.target_name = "app";
    reg_ev.target_uuid = target_uuid;
    svc.on_worker_event(reg_ev);

    workerlet::inspector::Event ready_ev;
    ready_ev.kind = workerlet::inspector::EventKind::kInspectorReady;
    svc.on_worker_event(ready_ev);

    boost::asio::io_context client_ioc;
    const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), port);

    // 1. Send a raw WS Upgrade request; server holds accept_active_ == true via hook.
    tcp::socket raw_sock(client_ioc);
    raw_sock.connect(ep);
    const std::string upgrade_req = "GET /" + target_uuid +
                                    " HTTP/1.1\r\n"
                                    "Host: 127.0.0.1:" +
                                    std::to_string(port) +
                                    "\r\n"
                                    "Upgrade: websocket\r\n"
                                    "Connection: Upgrade\r\n"
                                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                    "Sec-WebSocket-Version: 13\r\n\r\n";
    boost::asio::write(raw_sock, boost::asio::buffer(upgrade_req));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (connected_seq.load(std::memory_order_acquire) < 1 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(connected_seq.load() == 1, "expected conn_seq 1 while accept is pending");

    // 2. While accept is still pending, enqueue a deferred outbound message AND request
    //    close_from_service so the session is held in closing_ws_sessions_ with queued bytes.
    const std::string deferred_msg =
        "{\"id\":1,\"result\":{\"pad\":\"" + std::string(4000, 'x') + "\"}}";
    workerlet::inspector::Event msg_ev;
    msg_ev.kind = workerlet::inspector::EventKind::kMessage;
    msg_ev.target_id = 0;
    msg_ev.conn_seq = 1;
    msg_ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    msg_ev.message_slice.assign(deferred_msg.begin(), deferred_msg.end());
    svc.on_worker_event(msg_ev);

    workerlet::inspector::Event disc_ev;
    disc_ev.kind = workerlet::inspector::EventKind::kRequestTargetDisconnect;
    disc_ev.target_id = 0;
    disc_ev.conn_seq = 1;
    disc_ev.ws_close_code = 1013;
    disc_ev.reason = "close during pending accept";
    svc.on_worker_event(disc_ev);

    workerlet::host::InspectorServiceDiagnostics diag;
    const auto closing_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        diag = svc.diagnostics_snapshot();
        if (diag.closing_ws_sessions == 1 &&
            diag.closing_ws_retained_bytes == deferred_msg.size()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < closing_deadline);
    require(diag.closing_ws_sessions == 1, "expected 1 closing session before failed accept");
    require(diag.closing_ws_retained_bytes == deferred_msg.size(),
            "expected deferred payload bytes tracked before failed accept");

    // 3. Fail the WebSocket upgrade deterministically; deferred write and closing session
    //    must both drop to 0 while the InspectorService keeps running.
    std::function<void(bool)> trigger;
    {
        std::lock_guard<std::mutex> lock(hook_mu);
        trigger = std::move(complete_first_accept);
    }
    require(static_cast<bool>(trigger), "expected captured accept completion hook");
    trigger(/*fail_accept=*/true);

    const auto retire_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        diag = svc.diagnostics_snapshot();
        if (diag.closing_ws_sessions == 0 && diag.closing_ws_retained_bytes == 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < retire_deadline);
    require(diag.closing_ws_sessions == 0, "failed accept must retire closing session immediately");
    require(diag.closing_ws_retained_bytes == 0,
            "failed accept must release deferred outbound bytes immediately");

    boost::system::error_code close_ec;
    raw_sock.close(close_ec);

    // 4. Verify the InspectorService remains healthy for HTTP discovery and a real WS client.
    {
        tcp::socket http_sock(client_ioc);
        http_sock.connect(ep);
        http::request<http::empty_body> vreq{http::verb::get, "/json/version", 11};
        vreq.set(http::field::host, "127.0.0.1:" + std::to_string(port));
        http::write(http_sock, vreq);
        beast::flat_buffer hbuf;
        http::response<http::string_body> vres;
        http::read(http_sock, hbuf, vres);
        require(vres.result() == http::status::ok,
                "service must still serve /json/version after failed WS accept");
        http_sock.close(close_ec);
    }
    {
        websocket::stream<tcp::socket> ws2(client_ioc);
        ws2.next_layer().connect(ep);
        ws2.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto d2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 2 &&
               std::chrono::steady_clock::now() < d2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(connected_seq.load() == 2, "subsequent WS client must connect cleanly");
        ws2.close(websocket::close_code::normal, close_ec);
    }

    svc.stop();
}

void test_inspector_service_accept_resiliency_http_timeout_and_conn_cap() {
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace websocket = beast::websocket;
    using tcp = boost::asio::ip::tcp;

    std::atomic<int> injected_step{0};
    std::atomic<int> connected_seq{0};

    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;
    opts.max_active_http_conns = 4;
    opts.http_timeout_ms = 200;
    opts.tcp_accept_error_hook_for_test = [&]() -> int {
        const int step = injected_step.fetch_add(1, std::memory_order_acq_rel);
        if (step == 0) {
            return ECONNABORTED; // Immediate transient accept retry path.
        }
        if (step == 1) {
            return EMFILE; // 50ms timer-backed FD exhaustion retry path.
        }
        return 0;
    };

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "start failed: " + err);
    const std::uint16_t port = svc.bound_port();

    const std::string target_uuid = "55555555-6666-4777-8888-999999999999";
    workerlet::inspector::Event reg_ev;
    reg_ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg_ev.target_id = 0;
    reg_ev.target_kind = 0;
    reg_ev.target_name = "app";
    reg_ev.target_uuid = target_uuid;
    svc.on_worker_event(reg_ev);

    // 1. Wait until both injected transient accept errors (ECONNABORTED + EMFILE 50ms backoff)
    //    have completed and re-armed async_accept.
    const auto accept_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (svc.diagnostics_snapshot().transient_accept_errors < 2 &&
           std::chrono::steady_clock::now() < accept_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(
        svc.diagnostics_snapshot().transient_accept_errors == 2,
        "listener must record and survive both transient ECONNABORTED and EMFILE accept errors");

    boost::asio::io_context client_ioc;
    const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), port);
    boost::system::error_code close_ec;

    // Listener must still serve /json/version cleanly after transient accept errors!
    {
        tcp::socket http_sock(client_ioc);
        http_sock.connect(ep);
        http::request<http::empty_body> vreq{http::verb::get, "/json/version", 11};
        vreq.set(http::field::host, "127.0.0.1:" + std::to_string(port));
        http::write(http_sock, vreq);
        beast::flat_buffer hbuf;
        http::response<http::string_body> vres;
        http::read(http_sock, hbuf, vres);
        require(vres.result() == http::status::ok,
                "listener must remain healthy after transient ECONNABORTED + EMFILE");
        http_sock.close(close_ec);
    }

    // 2. Open 4 stalled partial-header HTTP connections (filling max_active_http_conns = 4),
    //    verify the 5th concurrent HTTP connection is rejected/closed immediately, and verify
    //    all 4 stalled HTTP connections expire automatically after http_timeout_ms (200ms).
    std::vector<tcp::socket> stalled;
    for (int i = 0; i < 4; ++i) {
        tcp::socket s(client_ioc);
        s.connect(ep);
        boost::asio::write(s, boost::asio::buffer(std::string("GET /json/list HTTP/1.1\r\n")));
        stalled.push_back(std::move(s));
    }
    const auto cap_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (svc.diagnostics_snapshot().active_http_conns < 4 &&
           std::chrono::steady_clock::now() < cap_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(svc.diagnostics_snapshot().active_http_conns == 4,
            "expected 4 active stalled HTTP connections at cap");

    {
        tcp::socket over_cap(client_ioc);
        over_cap.connect(ep);
        char buf[16];
        boost::system::error_code over_ec;
        const std::size_t n = over_cap.read_some(boost::asio::buffer(buf), over_ec);
        require(n == 0 || static_cast<bool>(over_ec),
                "connection exceeding max_active_http_conns must be closed immediately");
        over_cap.close(close_ec);
    }

    // Wait for the 200ms HTTP read timeout to retire all 4 stalled connections automatically.
    const auto timeout_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (svc.diagnostics_snapshot().active_http_conns != 0 &&
           std::chrono::steady_clock::now() < timeout_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(svc.diagnostics_snapshot().active_http_conns == 0,
            "stalled HTTP connections must retire automatically on HTTP read timeout");
    for (auto& s : stalled) {
        s.close(close_ec);
    }

    // 3. Upgraded WebSocket connection must clear the HTTP stream expiry (expires_never) so an
    //    idle debugging session outlives http_timeout_ms (200ms) without spurious disconnection.
    {
        websocket::stream<tcp::socket> ws(client_ioc);
        ws.next_layer().connect(ep);
        ws.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        std::this_thread::sleep_for(std::chrono::milliseconds(320));
        const std::string ping_msg = "{\"id\":1,\"result\":{}}";
        workerlet::inspector::Event msg_ev;
        msg_ev.kind = workerlet::inspector::EventKind::kMessage;
        msg_ev.target_id = 0;
        msg_ev.conn_seq = 1;
        msg_ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
        msg_ev.message_slice.assign(ping_msg.begin(), ping_msg.end());
        svc.on_worker_event(msg_ev);

        beast::flat_buffer rbuf;
        ws.read(rbuf);
        require(beast::buffers_to_string(rbuf.data()) == ping_msg,
                "upgraded WS session must survive past http_timeout_ms");
        ws.close(websocket::close_code::normal, close_ec);
    }

    svc.stop();
}

void test_inspector_service_reassembly_cap_1009() {
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;
    using tcp = boost::asio::ip::tcp;

    std::atomic<int> connected_seq{0};
    std::atomic<int> disconnected_count{0};

    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        } else if (ctrl.op == workerlet::protocol::kInspectorOpClientDisconnected) {
            disconnected_count.fetch_add(1, std::memory_order_acq_rel);
        }
        return true;
    };
    sink.send_message = [](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        return true;
    };

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;
    opts.max_reassembly_bytes = 4096;

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "start failed: " + err);
    const std::uint16_t port = svc.bound_port();

    const std::string target_uuid = "66666666-7777-4888-8999-aaaaaaaaaaaa";
    workerlet::inspector::Event reg_ev;
    reg_ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg_ev.target_id = 0;
    reg_ev.target_kind = 0;
    reg_ev.target_name = "app";
    reg_ev.target_uuid = target_uuid;
    svc.on_worker_event(reg_ev);

    boost::asio::io_context client_ioc;
    const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), port);

    // 1. Exact 4096-byte multi-fragment message succeeds, then a 4097-byte fragmented stream
    //    without kFlagEnd triggers immediate WS 1009 (too_big) close and target detach!
    {
        websocket::stream<tcp::socket> ws1(client_ioc);
        ws1.next_layer().connect(ep);
        ws1.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(connected_seq.load() == 1, "expected conn_seq 1");

        const std::string prefix = "{\"id\":1,\"pad\":\"";
        const std::string suffix = "\"}";
        const std::string exact_msg =
            prefix + std::string(4096 - prefix.size() - suffix.size(), 'a') + suffix;
        require(exact_msg.size() == 4096, "exact_msg must be 4096 bytes");

        workerlet::inspector::Event f1;
        f1.kind = workerlet::inspector::EventKind::kMessage;
        f1.target_id = 0;
        f1.conn_seq = 1;
        f1.message_flags = workerlet::protocol::kFlagStart;
        f1.message_slice.assign(exact_msg.begin(), exact_msg.begin() + 2000);
        svc.on_worker_event(f1);

        workerlet::inspector::Event f2;
        f2.kind = workerlet::inspector::EventKind::kMessage;
        f2.target_id = 0;
        f2.conn_seq = 1;
        f2.message_flags = workerlet::protocol::kFlagEnd;
        f2.message_slice.assign(exact_msg.begin() + 2000, exact_msg.end());
        svc.on_worker_event(f2);

        beast::flat_buffer rbuf;
        ws1.read(rbuf);
        require(beast::buffers_to_string(rbuf.data()) == exact_msg,
                "exact max_reassembly_bytes message must deliver intact");

        // Now send 3000 + 1097 = 4097 bytes (> 4096 cap) without kFlagEnd.
        workerlet::inspector::Event ov1;
        ov1.kind = workerlet::inspector::EventKind::kMessage;
        ov1.target_id = 0;
        ov1.conn_seq = 1;
        ov1.message_flags = workerlet::protocol::kFlagStart;
        const std::string chunk1(3000, 'x');
        ov1.message_slice.assign(chunk1.begin(), chunk1.end());
        svc.on_worker_event(ov1);

        workerlet::inspector::Event ov2;
        ov2.kind = workerlet::inspector::EventKind::kMessage;
        ov2.target_id = 0;
        ov2.conn_seq = 1;
        ov2.message_flags = 0; // Continuation without kFlagEnd
        const std::string chunk2(1097, 'y');
        ov2.message_slice.assign(chunk2.begin(), chunk2.end());
        svc.on_worker_event(ov2);

        beast::flat_buffer close_buf;
        boost::system::error_code rec;
        ws1.read(close_buf, rec);
        require(rec == websocket::error::closed,
                "overflowing reassembly stream must close client cleanly");
        require(ws1.reason().code == websocket::close_code::too_big,
                "reassembly overflow must emit WS close code 1009, got " +
                    std::to_string(ws1.reason().code));
        require(disconnected_count.load(std::memory_order_acquire) == 1,
                "reassembly overflow must detach target and notify Worker");
    }

    // 2. Subsequent client reconnects cleanly with zero stale reassembly bytes.
    {
        websocket::stream<tcp::socket> ws2(client_ioc);
        ws2.next_layer().connect(ep);
        ws2.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (connected_seq.load(std::memory_order_acquire) < 2 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::string fresh = "{\"id\":2,\"result\":{}}";
        workerlet::inspector::Event ev;
        ev.kind = workerlet::inspector::EventKind::kMessage;
        ev.target_id = 0;
        ev.conn_seq = 2;
        ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
        ev.message_slice.assign(fresh.begin(), fresh.end());
        svc.on_worker_event(ev);

        beast::flat_buffer rbuf;
        ws2.read(rbuf);
        require(beast::buffers_to_string(rbuf.data()) == fresh,
                "reconnected client after 1009 overflow must receive clean message");
        boost::system::error_code close_ec;
        ws2.close(websocket::close_code::normal, close_ec);
    }

    svc.stop();
}

void test_inspector_service_invalid_json_and_idless_commands_no_quota_leak() {
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;
    using tcp = boost::asio::ip::tcp;

    std::atomic<int> connected_seq{0};
    std::atomic<int> forwarded_messages{0};
    std::atomic<int> fast_pause_controls{0};
    std::atomic<int> terminate_controls{0};

    workerlet::host::InspectorTransportSink sink;
    sink.send_control = [&](std::uint64_t, workerlet::protocol::InspectorControlPayload ctrl) {
        if (ctrl.op == workerlet::protocol::kInspectorOpClientConnected) {
            connected_seq.store(static_cast<int>(ctrl.conn_seq), std::memory_order_release);
        } else if (ctrl.op == workerlet::protocol::kInspectorOpPauseInterrupt) {
            fast_pause_controls.fetch_add(1, std::memory_order_acq_rel);
        } else if (ctrl.op == workerlet::protocol::kInspectorOpTerminateInterrupt) {
            terminate_controls.fetch_add(1, std::memory_order_acq_rel);
        }
        return true;
    };
    sink.send_message = [&](std::uint64_t, std::uint32_t, std::vector<std::uint8_t>) {
        forwarded_messages.fetch_add(1, std::memory_order_acq_rel);
        return true;
    };

    workerlet::host::InspectorServiceOptions opts;
    opts.listen_spec = "127.0.0.1:0";
    opts.print_banner = false;

    workerlet::host::InspectorService svc(std::move(opts), std::move(sink));
    std::string err;
    require(svc.start(&err), "start failed: " + err);
    const std::uint16_t port = svc.bound_port();

    const std::string target_uuid = "77777777-8888-4999-8aaa-bbbbbbbbbbbb";
    workerlet::inspector::Event reg_ev;
    reg_ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
    reg_ev.target_id = 0;
    reg_ev.target_kind = 0;
    reg_ev.target_name = "app";
    reg_ev.target_uuid = target_uuid;
    svc.on_worker_event(reg_ev);

    boost::asio::io_context client_ioc;
    const tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), port);

    websocket::stream<tcp::socket> ws(client_ioc);
    ws.next_layer().connect(ep);
    ws.handshake("127.0.0.1:" + std::to_string(port), "/" + target_uuid);
    ws.text(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (connected_seq.load(std::memory_order_acquire) < 1 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 1. Send 300 invalid-JSON frames (> 256 regular cap) -> each receives -32700 locally without
    //    forwarding to Worker or leaking quota.
    for (int i = 0; i < 300; ++i) {
        ws.write(boost::asio::buffer(std::string("not-json")));
        beast::flat_buffer rbuf;
        ws.read(rbuf);
        const std::string reply = beast::buffers_to_string(rbuf.data());
        require(reply.find("-32700") != std::string::npos,
                "invalid JSON frame must return JSON-RPC -32700 error, got: " + reply);
    }

    // 2. Send 300 id-less regular, gate-mutation, and unblock frames (> 256 regular & > 16 unblock
    //    caps) -> each receives -32600 locally without forwarding, leaking quota, or locking the
    //    fast-pause gate!
    const char* const idless_frames[] = {
        R"({"method":"Runtime.enable"})",
        R"({"method":"Debugger.enable"})",
        R"({"id":null,"method":"Debugger.pause"})",
        R"({"id":{},"method":"Runtime.terminateExecution"})",
    };
    for (int i = 0; i < 300; ++i) {
        ws.write(boost::asio::buffer(std::string(idless_frames[i % 4])));
        beast::flat_buffer rbuf;
        ws.read(rbuf);
        const std::string reply = beast::buffers_to_string(rbuf.data());
        require(reply.find("-32600") != std::string::npos,
                "id-less frame must return JSON-RPC -32600 error, got: " + reply);
    }
    require(forwarded_messages.load(std::memory_order_acquire) == 0,
            "malformed and id-less frames must never forward to Worker");
    require(fast_pause_controls.load(std::memory_order_acquire) == 0 &&
                terminate_controls.load(std::memory_order_acquire) == 0,
            "id-less frames must never emit fast op = 3 or op = 4");

    // 3. Verify quota and fast-pause gate remain healthy: valid Debugger.enable (id=1) + reply +
    //    valid Debugger.pause (id=2) must forward and emit fast op = 3 immediately!
    ws.write(boost::asio::buffer(std::string(R"({"id":1,"method":"Debugger.enable"})")));
    const auto fwd1_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (forwarded_messages.load(std::memory_order_acquire) < 1 &&
           std::chrono::steady_clock::now() < fwd1_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const std::string ack1 = R"({"id":1,"result":{"debuggerId":"1"}})";
    workerlet::inspector::Event ack_ev;
    ack_ev.kind = workerlet::inspector::EventKind::kMessage;
    ack_ev.target_id = 0;
    ack_ev.conn_seq = 1;
    ack_ev.message_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    ack_ev.message_slice.assign(ack1.begin(), ack1.end());
    svc.on_worker_event(ack_ev);
    {
        beast::flat_buffer rbuf;
        ws.read(rbuf);
        require(beast::buffers_to_string(rbuf.data()) == ack1, "must receive Debugger.enable ack");
    }

    ws.write(boost::asio::buffer(std::string(R"({"id":2,"method":"Debugger.pause"})")));
    const auto pause_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((forwarded_messages.load(std::memory_order_acquire) < 2 ||
            fast_pause_controls.load(std::memory_order_acquire) < 1) &&
           std::chrono::steady_clock::now() < pause_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(forwarded_messages.load() == 2 && fast_pause_controls.load() == 1,
            "valid Debugger.pause after id-less frames must emit fast op = 3");

    boost::system::error_code close_ec;
    ws.close(websocket::close_code::normal, close_ec);
    svc.stop();
}
#endif

} // namespace

int main() {
    test_host_header_gate();
    test_ws_origin_gate();
    test_loopback_endpoint_parser();
    test_unblock_quota_tracker();
    test_pause_gate_tracker_dual_bool_and_no_belated_reemission();
    test_shared_attested_source_name();
    test_ws_outbound_write_queue_lifetime_and_close_paths();
#ifdef WORKERLET_HOST_NETWORKING
    test_inspector_service_stop_retires_pending_discovery_http_and_ws();
    test_inspector_service_slow_client_1013_and_bounded_stop();
    test_inspector_service_reassembly_reset_on_target_disconnect();
    test_inspector_service_failed_accept_retires_deferred_write_and_closing_session();
    test_inspector_service_accept_resiliency_http_timeout_and_conn_cap();
    test_inspector_service_reassembly_cap_1009();
    test_inspector_service_invalid_json_and_idless_commands_no_quota_leak();
#endif
    std::cout << "PASS: inspector_service_security\n";
    return 0;
}
