// Binding RPC v2 (v0.4.0) M4B unit tests: credit-based stream proxy state
// machine, backpressure credit refill, per-stream and 3-tier ledger ceilings,
// producer error / consumer cancel transitions, and deterministic cleanup.

#include "worker/binding_rpc_ledger.h"
#include "worker/binding_stream_table.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test-binding-stream-table: FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void test_open_credit_flow_and_close() {
    workerlet::BindingRpcLedger ledger;
    workerlet::BindingStreamTable table(&ledger);

    std::uint64_t id = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    require(table.open_stream(workerlet::BindingStreamKind::kReadable,
                              workerlet::BindingStreamSide::kBinding, 10, "svc", 0, &id, &qerr,
                              1024),
            "open stream");
    require(id == 1 && table.active_streams() == 1, "stream id and count");
    require(ledger.worker_counts().streams == 1, "ledger reserved stream");

    const std::vector<std::uint8_t> chunk(600, 0x41);
    std::string err;
    require(table.enqueue_bytes(id, chunk.data(), chunk.size(), &err), "enqueue 600B");
    require(table.find(id)->credit_bytes == 424, "credit deducted to 424");
    require(ledger.worker_counts().frames == 1 && ledger.worker_counts().bytes == 600,
            "ledger accounted 1 frame / 600 bytes");

    // Strict credit conservation (F5): 600B must be rejected when only 424B
    // credit remains; exact 424B succeeds and reduces credit to 0.
    require(!table.enqueue_bytes(id, chunk.data(), chunk.size(), &err) &&
                err == "insufficient stream credit",
            "over-credit enqueue must be rejected");
    require(table.find(id)->credit_bytes == 424 && ledger.worker_counts().bytes == 600,
            "rejected enqueue must not mutate credit or ledger");
    require(table.enqueue_bytes(id, chunk.data(), 424, &err), "enqueue exact remaining 424B");
    require(table.find(id)->credit_bytes == 0, "credit exactly 0");
    require(!table.enqueue_bytes(id, chunk.data(), 1, &err), "cannot enqueue at 0 credit");

    // Pop first frame and grant credit -> producer resumes!
    workerlet::BindingStreamFrame frame;
    require(table.pop_frame(id, &frame) &&
                frame.type == workerlet::BindingStreamFrame::Type::kBytes && frame.size() == 600 &&
                frame.credit_bytes == 600,
            "pop first frame");
    require(ledger.worker_counts().frames == 1 && ledger.worker_counts().bytes == 424,
            "ledger released popped frame");
    require(table.grant_credit(id, 600), "grant_credit woke starved producer");
    require(table.find(id)->credit_bytes == 600, "credit refilled to 600");
    // Credit saturates at max_credit_bytes (1024).
    require(!table.grant_credit(id, 5000), "already non-starved returns false");
    require(table.find(id)->credit_bytes == 1024, "credit saturated at max_credit_bytes");

    // End + drain -> Closed.
    require(table.enqueue_end(id), "enqueue_end");
    require(table.find(id)->state == workerlet::BindingStreamState::kHalfClosed, "half-closed");
    require(!table.enqueue_bytes(id, chunk.data(), 10, &err), "cannot enqueue after end");
    require(table.pop_frame(id, &frame) &&
                frame.type == workerlet::BindingStreamFrame::Type::kBytes && frame.size() == 424,
            "pop second data frame");
    require(table.pop_frame(id, &frame) && frame.type == workerlet::BindingStreamFrame::Type::kEnd,
            "pop end frame");
    require(table.find(id)->state == workerlet::BindingStreamState::kClosed, "closed after end");

    require(table.close_and_erase(id), "close_and_erase");
    require(table.empty() && ledger.empty(), "table and ledger completely empty");
}

void test_staged_native_accounting_and_credit_slicing() {
    workerlet::BindingRpcLedger ledger;
    workerlet::BindingStreamTable table(&ledger);

    std::uint64_t id = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    require(table.open_stream(workerlet::BindingStreamKind::kWritable,
                              workerlet::BindingStreamSide::kUser, 99, "svc", 0, &id, &qerr,
                              workerlet::kBindingStreamInitialCreditBytes),
            "open writable stream");

    // Stage a 150 KiB native write split into 3 independent <=64 KiB backing blocks.
    const std::size_t s1 = 64U * 1024U;
    const std::size_t s2 = 64U * 1024U;
    const std::size_t s3 = 22U * 1024U;
    const std::size_t total_len = s1 + s2 + s3;
    std::shared_ptr<const std::vector<std::uint8_t>> blk1(new std::vector<std::uint8_t>(s1, 0x7A));
    std::shared_ptr<const std::vector<std::uint8_t>> blk2(new std::vector<std::uint8_t>(s2, 0x7B));
    std::string err;
    require(table.stage_pending(id, total_len, 3, &err), "stage 150 KiB");
    require(ledger.worker_counts().bytes == total_len && ledger.worker_counts().frames == 3,
            "ledger immediately accounted full staged 150 KiB / 3 frames");
    require(table.find(id)->staged_bytes == total_len && table.find(id)->queued_bytes == 0,
            "stream record tracks staged bytes");

    // Attempting to stage > 2 MiB total fails closed without mutating ledger.
    require(!table.stage_pending(id, workerlet::kBindingStreamMaxBufferedBytes, 1, &err),
            "per-stream 2 MiB cap includes staged bytes");
    require(ledger.worker_counts().bytes == total_len && ledger.worker_counts().frames == 3,
            "rejected stage did not mutate ledger");

    // Admit block 1 (64 KiB, completes blk1) -> credit becomes 0, NO double-charging!
    require(table.admit_staged_shared_bytes(id, blk1, 0, s1, s1, 1, &err), "admit 64 KiB block 1");
    blk1.reset();
    require(table.find(id)->credit_bytes == 0, "credit exhausted after 64 KiB");
    require(ledger.worker_counts().bytes == total_len && ledger.worker_counts().frames == 3,
            "admitting staged slice did not double-charge ledger");
    require(!table.admit_staged_shared_bytes(id, blk2, 0, s2, s2, 1, &err),
            "block 2 blocked at 0 credit");

    // Consumer pops block 1 and grants 64 KiB credit -> ledger drops by 64 KiB / 1 frame.
    {
        workerlet::BindingStreamFrame frame;
        require(table.pop_frame(id, &frame) && frame.size() == s1 && frame.credit_bytes == s1,
                "pop block 1");
    }
    require(ledger.worker_counts().bytes == total_len - s1 && ledger.worker_counts().frames == 2,
            "pop released block 1 bytes");
    require(table.grant_credit(id, s1), "grant 64 KiB credit");

    // Cancel remaining staged bytes -> ledger returns cleanly to 0!
    require(table.cancel_from_consumer(
                id, workerlet::RemoteErrorInfo::make_dom_exception("AbortError", "cancel")),
            "cancel with staged bytes");
    require(ledger.worker_counts().bytes == 0 && ledger.worker_counts().frames == 0,
            "cancel released remaining staged bytes and frames");
    require(table.close_and_erase(id) && table.empty() && ledger.empty(),
            "staged cleanup zero leak");
}

// R2/F3: Mid-block partial confirmation must keep the full backing allocation
// accounted across all 3 ledger tiers until its final sub-slice pops and drops
// the last shared_ptr reference; also covers enqueue_value, admit_staged_value,
// and release_staged directly.
void test_shared_backing_partial_delivery_and_value_staging() {
    workerlet::BindingRpcLedger ledger;
    workerlet::BindingStreamTable table(&ledger);

    std::uint64_t id = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    const std::size_t window = 16U * 1024U; // 16 KiB flow-control credit window
    require(table.open_stream(workerlet::BindingStreamKind::kReadable,
                              workerlet::BindingStreamSide::kBinding, 77, "svc", 0, &id, &qerr,
                              window),
            "open small-window stream");

    const std::size_t blk0_len = 64U * 1024U;
    const std::size_t blk1_len = 36U * 1024U;
    const std::size_t total_len = blk0_len + blk1_len;
    std::shared_ptr<const std::vector<std::uint8_t>> blk0(
        new std::vector<std::uint8_t>(blk0_len, 0x33));
    std::shared_ptr<const std::vector<std::uint8_t>> blk1(
        new std::vector<std::uint8_t>(blk1_len, 0x44));
    std::weak_ptr<const std::vector<std::uint8_t>> wp0(blk0);
    std::weak_ptr<const std::vector<std::uint8_t>> wp1(blk1);

    auto live_native_bytes = [&]() -> std::size_t {
        return (wp0.expired() ? 0 : blk0_len) + (wp1.expired() ? 0 : blk1_len);
    };
    auto assert_all_tiers_equal = [&](std::size_t expected_bytes, const char* msg) {
        require(ledger.worker_counts().bytes == expected_bytes &&
                    ledger.binding_counts("svc").bytes == expected_bytes &&
                    ledger.request_counts(77).bytes == expected_bytes,
                msg);
    };

    std::string err;
    require(table.stage_pending(id, total_len, 2, &err), "stage 100 KiB");
    assert_all_tiers_equal(live_native_bytes(), "staged bytes match live backing RAM");

    // Deliver blk0 in four 16 KiB sub-slices. During the first 3 partial
    // deliveries, blk0 remains alive in staged storage, so ALL 3 ledger tiers
    // MUST continue reporting the full 100 KiB (zero under-reporting!).
    for (std::size_t slice = 0; slice < 3; ++slice) {
        require(table.admit_staged_shared_bytes(id, blk0, slice * window, window, 0, 0, &err),
                "admit intermediate 16 KiB sub-slice");
        assert_all_tiers_equal(total_len, "intermediate admit holds full 100 KiB");
        {
            workerlet::BindingStreamFrame f;
            require(table.pop_frame(id, &f) && f.size() == window && f.credit_bytes == window &&
                        f.accounted_bytes == 0 && f.data()[0] == 0x33,
                    "pop intermediate sub-slice");
        }
        require(!wp0.expired(), "blk0 still alive mid-delivery");
        assert_all_tiers_equal(live_native_bytes(),
                               "post-pop mid-block ledger matches full live 100 KiB");
        require(table.grant_credit(id, window), "refill 16 KiB credit");
    }

    // Fourth (final) sub-slice of blk0 transfers blk0's 64 KiB backing ownership
    // into the queued frame; caller drops staged blk0 reference.
    require(table.admit_staged_shared_bytes(id, blk0, 3 * window, window, blk0_len, 1, &err),
            "admit final sub-slice of blk0");
    blk0.reset();
    require(!wp0.expired(), "queued frame keeps blk0 alive until popped");
    assert_all_tiers_equal(total_len, "pre-pop final sub-slice still accounts 100 KiB");
    {
        workerlet::BindingStreamFrame f;
        require(table.pop_frame(id, &f) && f.size() == window && f.credit_bytes == window &&
                    f.accounted_bytes == blk0_len,
                "pop final sub-slice of blk0");
    }
    // Frame destroyed -> blk0 freed AT THE EXACT SAME STEP ledger dropped by 64 KiB!
    require(wp0.expired() && !wp1.expired(), "blk0 freed on final sub-slice pop, blk1 alive");
    assert_all_tiers_equal(live_native_bytes(), "ledger equals remaining 36 KiB blk1 exactly");
    require(table.grant_credit(id, window), "refill credit for blk1");

    // Deliver blk1 (36 KiB = 16 + 16 + 4 KiB).
    for (std::size_t off = 0; off < blk1_len;) {
        const std::size_t piece = (blk1_len - off < window) ? (blk1_len - off) : window;
        const bool last = (off + piece == blk1_len);
        require(table.admit_staged_shared_bytes(id, blk1, off, piece, last ? blk1_len : 0,
                                                last ? 1 : 0, &err),
                "admit blk1 slice");
        if (last) {
            blk1.reset();
        }
        {
            workerlet::BindingStreamFrame f;
            require(table.pop_frame(id, &f) && f.size() == piece && f.credit_bytes == piece &&
                        f.data()[0] == 0x44,
                    "pop blk1 slice");
        }
        assert_all_tiers_equal(live_native_bytes(), "blk1 slice ledger matches live RAM");
        if (!last) {
            require(table.grant_credit(id, piece), "refill credit");
        }
        off += piece;
    }
    require(wp1.expired(), "blk1 freed after final slice");
    assert_all_tiers_equal(0, "all tiers zero after draining all blocks");

    // Direct coverage of enqueue_value, stage_pending + release_staged, and
    // admit_staged_value on a value-mode stream.
    require(table.grant_credit(id, window) || table.find(id)->credit_bytes > 0, "credit available");
    workerlet::NeutralValue v1;
    v1.kind = workerlet::NeutralValue::Kind::kString;
    v1.string = "hello-value";
    const std::size_t w1 = workerlet::estimate_neutral_value_bytes(v1);
    require(table.enqueue_value(id, std::move(v1), w1, &err), "enqueue_value");
    assert_all_tiers_equal(w1, "enqueue_value accounted");
    {
        workerlet::BindingStreamFrame f;
        require(table.pop_frame(id, &f) && f.type == workerlet::BindingStreamFrame::Type::kValue &&
                    f.value.string == "hello-value" && f.credit_bytes == w1,
                "pop enqueued value");
    }
    assert_all_tiers_equal(0, "enqueue_value released");

    // Stage + release_staged rollback path (e.g. promise allocation failure).
    require(table.stage_pending(id, 512, 2, &err), "stage for release_staged");
    assert_all_tiers_equal(512, "staged 512B");
    table.release_staged(id, 512, 2);
    assert_all_tiers_equal(0, "release_staged returned ledger to 0");

    // Stage + admit_staged_value path.
    workerlet::NeutralValue v2;
    v2.kind = workerlet::NeutralValue::Kind::kString;
    v2.string = "staged-value";
    const std::size_t w2 = workerlet::estimate_neutral_value_bytes(v2);
    require(table.stage_pending(id, w2, 1, &err), "stage value");
    require(table.admit_staged_value(id, std::move(v2), w2, &err), "admit_staged_value");
    assert_all_tiers_equal(w2, "admit_staged_value preserved exact weight");
    {
        workerlet::BindingStreamFrame f;
        require(table.pop_frame(id, &f) && f.type == workerlet::BindingStreamFrame::Type::kValue &&
                    f.value.string == "staged-value",
                "pop staged value");
    }
    assert_all_tiers_equal(0, "staged value released");

    require(table.close_and_erase(id) && table.empty() && ledger.empty(),
            "value & shared-backing test completely clean");
}

void test_limits_error_cancel_and_request_teardown() {
    workerlet::BindingRpcLimits limits;
    limits.max_streams_per_request = 2;
    limits.max_bytes_per_request = 1000;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingStreamTable table(&ledger);

    std::uint64_t s1 = 0, s2 = 0, s3 = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    require(table.open_stream(workerlet::BindingStreamKind::kReadable,
                              workerlet::BindingStreamSide::kUser, 42, "db", 0, &s1, &qerr),
            "open s1");
    require(table.open_stream(workerlet::BindingStreamKind::kWritable,
                              workerlet::BindingStreamSide::kBinding, 42, "db", 0, &s2, &qerr),
            "open s2");
    require(!table.open_stream(workerlet::BindingStreamKind::kReadable,
                               workerlet::BindingStreamSide::kUser, 42, "db", 0, &s3, &qerr) &&
                qerr == workerlet::BindingQuotaError::kRequestStreamLimit,
            "per-request stream cap enforced");

    // Chunk > 64 KiB rejected; request byte cap 1000B enforced.
    std::vector<std::uint8_t> big(workerlet::kBindingStreamMaxChunkBytes + 1, 1);
    std::string err;
    require(!table.enqueue_bytes(s1, big.data(), big.size(), &err), "chunk > 64 KiB rejected");

    std::vector<std::uint8_t> chunk(600, 2);
    require(table.enqueue_bytes(s1, chunk.data(), chunk.size(), &err), "s1 600B ok");
    require(!table.enqueue_bytes(s2, chunk.data(), chunk.size(), &err),
            "s2 600B hits 1000B request byte cap");

    // Producer failure drops queued frames and queues terminal kError.
    require(
        table.fail_from_producer(s1, workerlet::RemoteErrorInfo::make_type_error("broken pipe")),
        "fail_from_producer");
    require(ledger.worker_counts().frames == 0 && ledger.worker_counts().bytes == 0,
            "fail_from_producer released queued frame bytes");
    workerlet::BindingStreamFrame err_frame;
    require(table.pop_frame(s1, &err_frame) &&
                err_frame.type == workerlet::BindingStreamFrame::Type::kError &&
                err_frame.error.kind == workerlet::RemoteErrorKind::kTypeError &&
                err_frame.error.message == "broken pipe",
            "terminal error frame popped");

    // Consumer cancel on s2 releases queued bytes immediately.
    require(table.enqueue_bytes(s2, chunk.data(), 400, &err), "s2 400B ok");
    require(table.cancel_from_consumer(s2, workerlet::RemoteErrorInfo::make_dom_exception(
                                               "AbortError", "consumer stopped")),
            "cancel_from_consumer");
    require(ledger.worker_counts().frames == 0 && ledger.worker_counts().bytes == 0,
            "cancel_from_consumer released queued bytes");

    // Request teardown collects all streams for request 42.
    const std::vector<std::uint64_t> owned = table.collect_for_request(42);
    require(owned.size() == 2, "collect_for_request returned both streams");
    for (std::size_t i = 0; i < owned.size(); ++i) {
        require(table.close_and_erase(owned[i]), "teardown stream");
    }
    require(table.empty() && ledger.empty(), "clean teardown leaves zero leaks");
}

void test_error_boundaries_rollback_const_queries_and_clear() {
    // Null ledger and invalid open_stream parameters fail closed.
    {
        workerlet::BindingStreamTable null_table(nullptr);
        std::uint64_t sid = 77;
        workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
        require(!null_table.open_stream(workerlet::BindingStreamKind::kReadable,
                                        workerlet::BindingStreamSide::kUser, 1, "svc", 0, &sid,
                                        &qerr),
                "null ledger rejects open_stream");
        require(sid == 0, "failed open_stream resets out_stream_id");
    }

    workerlet::BindingRpcLimits limits;
    limits.max_frames_per_request = 300;
    limits.max_frames_per_binding = 300;
    limits.max_frames_per_worker = 300;
    limits.max_bytes_per_request = 4U * 1024U * 1024U;
    limits.max_bytes_per_binding = 4U * 1024U * 1024U;
    limits.max_bytes_per_worker = 4U * 1024U * 1024U;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingStreamTable table(&ledger);
    const workerlet::BindingStreamTable& ctable = table;

    std::uint64_t bad_sid = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    require(!table.open_stream(workerlet::BindingStreamKind::kReadable,
                               workerlet::BindingStreamSide::kUser, 0, "svc", 0, &bad_sid, &qerr),
            "zero request id rejected");
    require(!table.open_stream(workerlet::BindingStreamKind::kReadable,
                               workerlet::BindingStreamSide::kUser, 1, "", 0, &bad_sid, &qerr),
            "empty binding id rejected");
    require(ctable.find(9999) == nullptr, "const find returns nullptr for missing stream");
    require(!table.enqueue_end(9999), "enqueue_end false on missing stream");
    require(!table.fail_from_producer(9999, workerlet::RemoteErrorInfo::make_error("e")),
            "fail_from_producer false on missing stream");
    require(!table.pop_frame(9999, nullptr), "pop_frame false on missing stream");
    require(!table.grant_credit(9999, 64), "grant_credit false on missing stream");
    require(!table.cancel_from_consumer(9999, workerlet::RemoteErrorInfo::make_error("c")),
            "cancel_from_consumer false on missing stream");
    require(!table.close_and_erase(9999), "close_and_erase false on missing stream");
    table.release_staged(9999, 10, 1); // safe no-op on missing stream

    // Open a stream with initial_credit_bytes == 0 (defaults max_credit_bytes to 64 KiB).
    std::uint64_t s0 = 0;
    require(table.open_stream(workerlet::BindingStreamKind::kReadable,
                              workerlet::BindingStreamSide::kBinding, 1, "svc", 0, &s0, &qerr, 0),
            "open stream with 0 initial credit");
    require(ctable.find(s0) != nullptr &&
                ctable.find(s0)->max_credit_bytes == workerlet::kBindingStreamInitialCreditBytes &&
                ctable.find(s0)->credit_bytes == 0,
            "0 initial credit sets default max_credit_bytes");
    require(!table.grant_credit(s0, 0), "grant_credit(0) returns false");
    require(table.grant_credit(s0, workerlet::kBindingStreamInitialCreditBytes),
            "grant_credit wakes 0-credit stream");

    // enqueue_bytes frame cap (256 frames) and 2 MiB byte cap boundaries.
    std::string err;
    for (std::size_t i = 0; i < workerlet::kBindingStreamMaxQueuedFrames; ++i) {
        require(table.enqueue_bytes(s0, nullptr, 0, &err), "enqueue zero-byte frame");
    }
    require(!table.enqueue_bytes(s0, nullptr, 0, &err) &&
                err == "binding stream queued frame limit exceeded",
            "enqueue_bytes rejects 257th frame");
    require(!table.stage_pending(s0, 0, 1, &err) &&
                err == "binding stream queued frame limit exceeded",
            "stage_pending rejects when queued frames at 256");

    // Drain frames, fill staged bytes to 2 MiB, then verify enqueue_bytes rejects > 2 MiB.
    for (std::size_t i = 0; i < workerlet::kBindingStreamMaxQueuedFrames; ++i) {
        require(table.pop_frame(s0, nullptr), "pop zero-byte frame");
    }
    require(!table.pop_frame(s0, nullptr), "pop_frame false when queue empty");
    require(table.stage_pending(s0, workerlet::kBindingStreamMaxBufferedBytes, 1, &err),
            "stage full 2 MiB");
    const std::uint8_t one_byte = 0x55;
    require(!table.enqueue_bytes(s0, &one_byte, 1, &err) &&
                err == "binding stream buffered byte limit exceeded",
            "enqueue_bytes rejects when staged+queued at 2 MiB");
    // release_staged with frames == 0 && bytes > 0 exercises release_bytes branch.
    table.release_staged(s0, 1024, 0);
    require(ctable.find(s0)->staged_bytes == workerlet::kBindingStreamMaxBufferedBytes - 1024 &&
                ctable.find(s0)->staged_frames == 1,
            "release_staged(bytes, 0) releases bytes only");
    // Release remaining staged frame (leaving staged_frames=0, staged_bytes>0) and test
    // release_queued_frames cleanup of staged_bytes-without-frames on close_and_erase.
    table.release_staged(s0, 0, 1);
    require(ctable.find(s0)->staged_frames == 0 && ctable.find(s0)->staged_bytes > 0,
            "staged_bytes remaining with 0 staged_frames");
    require(table.close_and_erase(s0) && ledger.empty(),
            "close_and_erase releases residual staged_bytes cleanly");

    // Comprehensive enqueue_value & admit_staged_value error paths.
    std::uint64_t sv = 0;
    require(table.open_stream(workerlet::BindingStreamKind::kReadable,
                              workerlet::BindingStreamSide::kBinding, 2, "svc", 0, &sv, &qerr, 128),
            "open value stream");
    workerlet::NeutralValue nv;
    nv.kind = workerlet::NeutralValue::Kind::kNumber;
    nv.number = 42.0;

    // Missing stream errors.
    require(!table.enqueue_value(9999, nv, 8, &err) && err == "binding stream is not open",
            "enqueue_value missing stream");
    require(!table.stage_pending(9999, 8, 1, &err) && err == "binding stream is not open",
            "stage_pending missing stream");
    require(!table.admit_staged_value(9999, nv, 8, &err) && err == "binding stream is not open",
            "admit_staged_value missing stream");
    std::shared_ptr<const std::vector<std::uint8_t>> blk(new std::vector<std::uint8_t>(16, 0x11));
    require(!table.admit_staged_shared_bytes(9999, blk, 0, 16, 16, 1, &err) &&
                err == "binding stream is not open",
            "admit_staged_shared_bytes missing stream");

    // Weight > max chunk, weight > credit, accounted_bytes == 0 clamps to 1.
    require(!table.enqueue_value(sv, nv, workerlet::kBindingStreamMaxChunkBytes + 1, &err) &&
                err == "binding stream chunk exceeds maximum frame size",
            "enqueue_value > max chunk");
    require(!table.enqueue_value(sv, nv, 200, &err) && err == "insufficient stream credit",
            "enqueue_value > credit");
    require(!table.admit_staged_value(sv, nv, workerlet::kBindingStreamMaxChunkBytes + 1, &err) &&
                err == "binding stream chunk exceeds maximum frame size",
            "admit_staged_value > max chunk");
    require(!table.admit_staged_value(sv, nv, 200, &err) && err == "insufficient stream credit",
            "admit_staged_value > credit");
    require(!table.admit_staged_value(sv, nv, 8, &err) &&
                err == "staged stream accounting underflow",
            "admit_staged_value without staged reservation fails");

    // Zero accounted_bytes defaults weight to 1.
    require(table.enqueue_value(sv, nv, 0, &err), "enqueue_value(0) clamps weight to 1");
    require(ctable.find(sv)->credit_bytes == 127 && ledger.worker_counts().bytes == 1,
            "weight=1 charged");

    // enqueue_value buffered byte cap and queued frame cap.
    require(table.stage_pending(sv, workerlet::kBindingStreamMaxBufferedBytes - 1, 1, &err),
            "stage to exact 2 MiB ceiling");
    require(!table.enqueue_value(sv, nv, 1, &err) &&
                err == "binding stream buffered byte limit exceeded",
            "enqueue_value rejects over 2 MiB buffered cap");
    table.release_staged(sv, workerlet::kBindingStreamMaxBufferedBytes - 1, 1);
    // Fill frames to 256 (already have 1 queued value frame).
    require(table.stage_pending(sv, 0, workerlet::kBindingStreamMaxQueuedFrames - 1, &err),
            "stage 255 frames");
    require(!table.enqueue_value(sv, nv, 1, &err) &&
                err == "binding stream queued frame limit exceeded",
            "enqueue_value rejects at 256 frames");
    // admit_staged_shared_bytes invalid slice/underflow/size-mismatch/frame-cap/multi-frame-consume.
    require(!table.admit_staged_shared_bytes(sv, blk, 0, workerlet::kBindingStreamMaxChunkBytes + 1,
                                             0, 0, &err) &&
                err == "binding stream chunk exceeds maximum frame size",
            "admit_staged_shared_bytes > max chunk");
    require(!table.admit_staged_shared_bytes(sv, blk, 10, 10, 0, 0, &err) &&
                err == "staged stream byte slice out of bounds",
            "admit_staged_shared_bytes out-of-bounds offset+length");
    require(!table.admit_staged_shared_bytes(sv, std::shared_ptr<const std::vector<std::uint8_t>>(),
                                             0, 4, 0, 0, &err) &&
                err == "staged stream byte slice out of bounds",
            "admit_staged_shared_bytes null backing with length>0");
    require(!table.admit_staged_shared_bytes(sv, blk, 0, 16, 16, 1, &err) &&
                err == "staged stream accounting underflow",
            "admit_staged_shared_bytes staged_bytes underflow");
    require(!table.admit_staged_shared_bytes(sv, blk, 0, 8, 0, 0, &err) &&
                err == "binding stream queued frame limit exceeded",
            "admit_staged_shared_bytes intermediate sub-slice hits 256-frame cap");

    // Stage 16 bytes + 2 frames, verify backing size mismatch error, then consume 2 frames at once!
    table.release_staged(sv, 0, workerlet::kBindingStreamMaxQueuedFrames - 1);
    require(table.stage_pending(sv, 16, 2, &err), "stage 16B / 2 frames");
    require(!table.admit_staged_shared_bytes(sv, blk, 0, 8, 8, 1, &err) &&
                err == "staged backing transfer size mismatch",
            "admit_staged_shared_bytes rejects partial backing transfer size");
    require(
        table.admit_staged_shared_bytes(sv, blk, 0, 16, 16, 2, &err),
        "admit_staged_shared_bytes with staged_frames_consumed == 2 releases extra ledger slot");
    require(ctable.find(sv)->staged_frames == 0 && ctable.find(sv)->queued_frames == 2 &&
                ledger.worker_counts().frames == 2,
            "multi-frame staged consumption kept ledger frame count exact");

    // Terminal state idempotency on fail_from_producer / cancel_from_consumer / enqueue_end.
    require(table.fail_from_producer(sv, workerlet::RemoteErrorInfo::make_error("boom")),
            "fail_from_producer succeeds once");
    require(!table.fail_from_producer(sv, workerlet::RemoteErrorInfo::make_error("boom2")),
            "second fail_from_producer returns false");
    require(!table.enqueue_end(sv), "enqueue_end false after producer error");
    require(!table.grant_credit(sv, 16), "grant_credit false after producer error");
    require(table.cancel_from_consumer(sv, workerlet::RemoteErrorInfo::make_error("cancel")),
            "cancel_from_consumer transitions errored -> canceled");
    require(!table.cancel_from_consumer(sv, workerlet::RemoteErrorInfo::make_error("cancel2")),
            "second cancel_from_consumer returns false");

    // Tight-ledger atomic rollback when stage_pending fails mid-loop (frame i > 0) and when
    // enqueue_value / admit_staged_shared_bytes(0 frames consumed) hit ledger frame quota.
    {
        workerlet::BindingRpcLimits tight;
        tight.max_frames_per_request = 2;
        tight.max_frames_per_binding = 2;
        tight.max_frames_per_worker = 2;
        workerlet::BindingRpcLedger tight_ledger(tight);
        workerlet::BindingStreamTable tight_table(&tight_ledger);
        std::uint64_t ts = 0;
        require(tight_table.open_stream(workerlet::BindingStreamKind::kWritable,
                                        workerlet::BindingStreamSide::kUser, 5, "db", 0, &ts,
                                        &qerr),
                "open tight stream");
        // Requesting 3 frames fails on frame index 2 and MUST roll back frames 0..1 atomically!
        require(!tight_table.stage_pending(ts, 128, 3, &err) &&
                    err == "binding queued frame quota exceeded",
                "stage_pending mid-loop frame failure reports quota error");
        require(
            tight_ledger.worker_counts().frames == 0 && tight_ledger.worker_counts().bytes == 0 &&
                tight_table.find(ts)->staged_frames == 0 && tight_table.find(ts)->staged_bytes == 0,
            "stage_pending rolled back partial frame/byte reservations atomically");

        // Fill all 2 frames via stage_pending, then fail intermediate sub-slice (0 consumed) and
        // enqueue_value on ledger frame limit.
        require(tight_table.stage_pending(ts, 16, 2, &err), "stage 2 frames filling tight ledger");
        require(!tight_table.enqueue_value(ts, nv, 4, &err) &&
                    err == "binding queued frame quota exceeded",
                "enqueue_value hits tight ledger frame limit");
        require(!tight_table.admit_staged_shared_bytes(ts, blk, 0, 8, 0, 0, &err) &&
                    err == "binding queued frame quota exceeded",
                "intermediate sub-slice hits tight ledger frame limit");

        // collect_all + clear() drain all streams and return ledger to zero.
        std::uint64_t ts2 = 0;
        require(tight_table.open_stream(workerlet::BindingStreamKind::kReadable,
                                        workerlet::BindingStreamSide::kBinding, 6, "db", 0, &ts2,
                                        &qerr),
                "open second stream for collect_all");
        require(tight_table.collect_all().size() == 2, "collect_all returns both streams");
        tight_table.clear();
        require(tight_table.empty() && tight_table.collect_all().empty() && tight_ledger.empty(),
                "clear() drains every stream and empties ledger");
    }

    // Clear the outer table with active stream sv (which already has mixed state).
    require(ctable.collect_all().size() == 1, "outer table has 1 stream");
    table.clear();
    require(table.empty() && ledger.empty(), "outer table clear() leaves zero leaks");
}

} // namespace

int main() {
    test_open_credit_flow_and_close();
    test_staged_native_accounting_and_credit_slicing();
    test_shared_backing_partial_delivery_and_value_staging();
    test_limits_error_cancel_and_request_teardown();
    test_error_boundaries_rollback_const_queries_and_clear();
    std::cout << "test-binding-stream-table: PASS (5 suites)" << std::endl;
    return 0;
}
