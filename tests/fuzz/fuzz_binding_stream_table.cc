// Exercise Binding RPC v2 M4B BindingStreamTable + BindingRpcLedger state
// transitions, shared-backing partial sub-slicing, 3-tier quota accounting,
// rejected-operation non-mutation, and deterministic teardown invariants.

#include "worker/binding_rpc_ledger.h"
#include "worker/binding_stream_table.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

void invariant(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "fuzz-binding-stream-table INVARIANT failed at line=%d\n", line);
        std::abort();
    }
}
#define check(cond) invariant((cond), __LINE__)

struct LedgerSnapshot {
    workerlet::BindingRpcCounts worker;
    std::size_t tracked_requests;
    std::size_t tracked_bindings;

    bool operator==(const LedgerSnapshot& o) const {
        return worker.calls == o.worker.calls && worker.streams == o.worker.streams &&
               worker.handles == o.worker.handles && worker.frames == o.worker.frames &&
               worker.bytes == o.worker.bytes && tracked_requests == o.tracked_requests &&
               tracked_bindings == o.tracked_bindings;
    }
};

LedgerSnapshot snap_ledger(const workerlet::BindingRpcLedger& ledger) {
    LedgerSnapshot s;
    s.worker = ledger.worker_counts();
    s.tracked_requests = ledger.tracked_requests();
    s.tracked_bindings = ledger.tracked_bindings();
    return s;
}

void verify_invariants(const workerlet::BindingStreamTable& table,
                       const workerlet::BindingRpcLedger& ledger,
                       const workerlet::BindingRpcLimits& limits) {
    const std::vector<std::uint64_t> ids = table.collect_all();
    check(ids.size() == table.active_streams());

    std::size_t total_frames = 0;
    std::size_t total_bytes = 0;
    std::map<std::uint64_t, workerlet::BindingRpcCounts> by_req;
    std::map<std::string, workerlet::BindingRpcCounts> by_bnd;

    for (std::size_t i = 0; i < ids.size(); ++i) {
        const workerlet::BindingStreamRecord* rec = table.find(ids[i]);
        check(rec != nullptr);
        check(rec->stream_id == ids[i]);
        check(rec->credit_bytes <= rec->max_credit_bytes);
        check(rec->queued_frames + rec->staged_frames <= workerlet::kBindingStreamMaxQueuedFrames);
        check(rec->queued_bytes + rec->staged_bytes <= workerlet::kBindingStreamMaxBufferedBytes);

        std::size_t q_frames = 0;
        std::size_t q_bytes = 0;
        for (std::size_t j = 0; j < rec->queue.size(); ++j) {
            const workerlet::BindingStreamFrame& f = rec->queue[j];
            if (f.type == workerlet::BindingStreamFrame::Type::kBytes ||
                f.type == workerlet::BindingStreamFrame::Type::kValue) {
                ++q_frames;
                q_bytes += f.accounted_bytes;
            }
        }
        check(q_frames == rec->queued_frames);
        check(q_bytes == rec->queued_bytes);

        const std::size_t s_frames = rec->queued_frames + rec->staged_frames;
        const std::size_t s_bytes = rec->queued_bytes + rec->staged_bytes;
        total_frames += s_frames;
        total_bytes += s_bytes;

        workerlet::BindingRpcCounts& rc = by_req[rec->owner_request_id];
        ++rc.streams;
        rc.frames += s_frames;
        rc.bytes += s_bytes;

        workerlet::BindingRpcCounts& bc = by_bnd[rec->owner_binding_id];
        ++bc.streams;
        bc.frames += s_frames;
        bc.bytes += s_bytes;
    }

    const workerlet::BindingRpcCounts wc = ledger.worker_counts();
    check(wc.streams == ids.size());
    check(wc.frames == total_frames);
    check(wc.bytes == total_bytes);
    check(wc.streams <= limits.max_streams_per_worker);
    check(wc.frames <= limits.max_frames_per_worker);
    check(wc.bytes <= limits.max_bytes_per_worker);
    check(ledger.tracked_requests() == by_req.size());
    check(ledger.tracked_bindings() == by_bnd.size());

    for (std::map<std::uint64_t, workerlet::BindingRpcCounts>::const_iterator it = by_req.begin();
         it != by_req.end(); ++it) {
        const workerlet::BindingRpcCounts actual = ledger.request_counts(it->first);
        check(actual.streams == it->second.streams);
        check(actual.frames == it->second.frames);
        check(actual.bytes == it->second.bytes);
        check(actual.streams <= limits.max_streams_per_request);
        check(actual.frames <= limits.max_frames_per_request);
        check(actual.bytes <= limits.max_bytes_per_request);
    }
    for (std::map<std::string, workerlet::BindingRpcCounts>::const_iterator it = by_bnd.begin();
         it != by_bnd.end(); ++it) {
        const workerlet::BindingRpcCounts actual = ledger.binding_counts(it->first);
        check(actual.streams == it->second.streams);
        check(actual.frames == it->second.frames);
        check(actual.bytes == it->second.bytes);
        check(actual.streams <= limits.max_streams_per_binding);
        check(actual.frames <= limits.max_frames_per_binding);
        check(actual.bytes <= limits.max_bytes_per_binding);
    }
}

workerlet::RemoteErrorInfo make_fuzz_error(std::uint8_t tag) {
    workerlet::RemoteErrorInfo err;
    err.kind = (tag & 1) ? workerlet::RemoteErrorKind::kTypeError
                         : workerlet::RemoteErrorKind::kDOMException;
    err.name = (tag & 1) ? "TypeError" : "AbortError";
    err.message = "fuzz-err";
    return err;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    workerlet::BindingRpcLimits limits;
    limits.max_streams_per_request = 4;
    limits.max_streams_per_binding = 6;
    limits.max_streams_per_worker = 8;
    limits.max_frames_per_request = 16;
    limits.max_frames_per_binding = 24;
    limits.max_frames_per_worker = 32;
    limits.max_bytes_per_request = 128U * 1024U;
    limits.max_bytes_per_binding = 192U * 1024U;
    limits.max_bytes_per_worker = 256U * 1024U;

    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingStreamTable table(&ledger);
    static const char* const kBindings[4] = {"", "kv", "db", "mq"};
    std::vector<std::uint64_t> known_ids;

    // Bound per-input work independently of libFuzzer's input-length limit.
    for (size_t offset = 0, step = 0; offset + 6 <= size && step < 96; offset += 6, ++step) {
        const uint8_t op = data[offset] % 15;
        const uint8_t sel = data[offset + 1];
        const uint8_t arg_a = data[offset + 2];
        const uint8_t arg_b = data[offset + 3];
        const uint8_t arg_c = data[offset + 4];
        const uint8_t arg_d = data[offset + 5];

        const std::uint64_t target_id =
            known_ids.empty()
                ? static_cast<std::uint64_t>(sel % 4)
                : ((sel & 0x80) ? static_cast<std::uint64_t>(sel & 0x0F)
                                : known_ids[static_cast<std::size_t>(sel) % known_ids.size()]);
        const LedgerSnapshot before = snap_ledger(ledger);
        std::string err;

        switch (op) {
        case 0: {
            // open_stream
            const std::uint64_t req_id = static_cast<std::uint64_t>(arg_a % 5);
            const std::string bnd = kBindings[arg_b % 4];
            const std::size_t init_credit =
                (arg_c == 0) ? 0 : (static_cast<std::size_t>(arg_c) * 256U);
            std::uint64_t out_id = 0;
            workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
            const bool ok = table.open_stream((arg_d & 1) ? workerlet::BindingStreamKind::kReadable
                                                          : workerlet::BindingStreamKind::kWritable,
                                              (arg_d & 2) ? workerlet::BindingStreamSide::kUser
                                                          : workerlet::BindingStreamSide::kBinding,
                                              req_id, bnd, static_cast<std::size_t>(arg_b % 4),
                                              &out_id, &qerr, init_credit);
            if (!ok) {
                check(out_id == 0);
                check(snap_ledger(ledger) == before);
            } else {
                check(out_id != 0);
                known_ids.push_back(out_id);
            }
            break;
        }
        case 1: {
            // enqueue_bytes (valid + oversized/zero-length/over-credit)
            const std::size_t sz = (arg_a == 255) ? (workerlet::kBindingStreamMaxChunkBytes + 1)
                                                  : (static_cast<std::size_t>(arg_a) * 32U);
            const std::vector<std::uint8_t> buf(sz > 65536 ? 0 : sz, arg_b);
            const std::uint8_t* ptr = buf.empty() ? nullptr : buf.data();
            const workerlet::BindingStreamRecord* pre = table.find(target_id);
            const std::size_t pre_credit = pre ? pre->credit_bytes : 0;
            if (!table.enqueue_bytes(target_id, ptr, sz, &err)) {
                check(snap_ledger(ledger) == before);
                const workerlet::BindingStreamRecord* post = table.find(target_id);
                check((post ? post->credit_bytes : 0) == pre_credit);
            }
            break;
        }
        case 2: {
            // enqueue_value
            workerlet::NeutralValue nv;
            nv.kind = workerlet::NeutralValue::Kind::kString;
            nv.string.assign(static_cast<std::size_t>(arg_b % 32), 'v');
            const std::size_t weight = (arg_a == 255) ? (workerlet::kBindingStreamMaxChunkBytes + 8)
                                                      : (static_cast<std::size_t>(arg_a) * 16U);
            if (!table.enqueue_value(target_id, std::move(nv), weight, &err)) {
                check(snap_ledger(ledger) == before);
            }
            break;
        }
        case 3: {
            // stage_pending
            const std::size_t bytes = static_cast<std::size_t>(arg_a) * 128U;
            const std::size_t frames = static_cast<std::size_t>(arg_b % 6);
            if (!table.stage_pending(target_id, bytes, frames, &err)) {
                check(snap_ledger(ledger) == before);
            }
            break;
        }
        case 4: {
            // release_staged
            const std::size_t bytes = static_cast<std::size_t>(arg_a) * 128U;
            const std::size_t frames = static_cast<std::size_t>(arg_b % 4);
            table.release_staged(target_id, bytes, frames);
            break;
        }
        case 5: {
            // admit_staged_shared_bytes (both valid partial/final slices and invalid slices)
            const std::size_t blk_sz = (static_cast<std::size_t>(arg_a % 32) + 1U) * 128U;
            std::shared_ptr<const std::vector<std::uint8_t>> blk(
                (arg_d & 0x40) ? nullptr : new std::vector<std::uint8_t>(blk_sz, arg_b));
            const std::size_t off = static_cast<std::size_t>(arg_b % 16) * 64U;
            const std::size_t len = static_cast<std::size_t>(arg_c % 33) * 128U;
            const std::size_t transfer_bytes = (arg_d & 1) ? blk_sz : 0;
            const std::size_t consumed_frames = static_cast<std::size_t>((arg_d >> 1) & 3);
            if (!table.admit_staged_shared_bytes(target_id, blk, off, len, transfer_bytes,
                                                 consumed_frames, &err)) {
                check(snap_ledger(ledger) == before);
            }
            break;
        }
        case 6: {
            // admit_staged_value
            workerlet::NeutralValue nv;
            nv.kind = workerlet::NeutralValue::Kind::kNumber;
            nv.number = static_cast<double>(arg_b);
            const std::size_t weight = static_cast<std::size_t>(arg_a) * 16U;
            if (!table.admit_staged_value(target_id, std::move(nv), weight, &err)) {
                check(snap_ledger(ledger) == before);
            }
            break;
        }
        case 7: {
            // pop_frame
            workerlet::BindingStreamFrame frame;
            if (!table.pop_frame(target_id, &frame)) {
                check(snap_ledger(ledger) == before);
            }
            break;
        }
        case 8: {
            // grant_credit
            const std::size_t credit = static_cast<std::size_t>(arg_a) * 256U;
            table.grant_credit(target_id, credit);
            check(snap_ledger(ledger) == before);
            break;
        }
        case 9: {
            // enqueue_end
            table.enqueue_end(target_id);
            check(snap_ledger(ledger) == before);
            break;
        }
        case 10: {
            // fail_from_producer
            table.fail_from_producer(target_id, make_fuzz_error(arg_a));
            break;
        }
        case 11: {
            // cancel_from_consumer
            table.cancel_from_consumer(target_id, make_fuzz_error(arg_a));
            break;
        }
        case 12: {
            // close_and_erase
            table.close_and_erase(target_id);
            break;
        }
        case 13: {
            // collect_for_request and close all belonging to that request
            const std::uint64_t req_id = static_cast<std::uint64_t>((arg_a % 4) + 1);
            const std::vector<std::uint64_t> owned = table.collect_for_request(req_id);
            for (std::size_t i = 0; i < owned.size(); ++i) {
                check(table.close_and_erase(owned[i]));
            }
            check(ledger.request_counts(req_id).is_zero());
            break;
        }
        default: {
            // clear()
            table.clear();
            check(table.empty() && ledger.empty());
            known_ids.clear();
            break;
        }
        }

        verify_invariants(table, ledger, limits);
    }

    table.clear();
    check(table.empty() && ledger.empty());
    verify_invariants(table, ledger, limits);
    return 0;
}
