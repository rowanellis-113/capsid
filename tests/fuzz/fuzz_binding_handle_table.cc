// Exercise Binding RPC v2 M4D BindingHandleTable + BindingRpcLedger state
// transitions, lease expiration, idempotent disposal, 3-tier quota accounting,
// rejected-operation non-mutation, and deterministic teardown invariants.

#include "worker/binding_handle_table.h"
#include "worker/binding_rpc_ledger.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {

void invariant(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "fuzz-binding-handle-table INVARIANT failed at line=%d\n", line);
        std::abort();
    }
}
#define check(cond) invariant((cond), __LINE__)

void verify_invariants(const workerlet::BindingHandleTable& table,
                       const workerlet::BindingRpcLedger& ledger,
                       const workerlet::BindingRpcLimits& limits, std::uint64_t now_ns) {
    const std::vector<std::uint64_t> all = table.collect_all();
    check(all.size() == table.size());

    std::map<std::uint64_t, std::size_t> by_req;
    std::map<std::string, std::size_t> by_bnd;
    std::size_t expected_expired = 0;

    for (std::size_t i = 0; i < all.size(); ++i) {
        const workerlet::BindingHandleRecord* rec = table.find(all[i]);
        check(rec != nullptr);
        check(rec->handle_id == all[i]);
        check(rec->owner_request_id != 0);
        check(!rec->owner_binding_id.empty());
        check(!rec->method_names.empty() &&
              rec->method_names.size() <= workerlet::kBindingHandleMaxMethods);
        if (rec->lease_deadline_ns != 0 && now_ns >= rec->lease_deadline_ns) {
            ++expected_expired;
            check(!table.is_active_at(all[i], now_ns));
        } else if (rec->state == workerlet::BindingHandleState::kActive) {
            check(table.is_active_at(all[i], now_ns));
        } else {
            check(!table.is_active_at(all[i], now_ns));
        }
        ++by_req[rec->owner_request_id];
        ++by_bnd[rec->owner_binding_id];
    }

    check(table.collect_expired(now_ns).size() == expected_expired);
    check(ledger.worker_counts().handles == all.size());
    check(ledger.worker_counts().handles <= limits.max_handles_per_worker);

    for (std::map<std::uint64_t, std::size_t>::const_iterator it = by_req.begin();
         it != by_req.end(); ++it) {
        const workerlet::BindingRpcCounts rc = ledger.request_counts(it->first);
        check(rc.handles == it->second);
        check(rc.handles <= limits.max_handles_per_request);
        check(table.collect_for_request(it->first).size() == it->second);
    }
    for (std::map<std::string, std::size_t>::const_iterator it = by_bnd.begin(); it != by_bnd.end();
         ++it) {
        const workerlet::BindingRpcCounts bc = ledger.binding_counts(it->first);
        check(bc.handles == it->second);
        check(bc.handles <= limits.max_handles_per_binding);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    workerlet::BindingRpcLimits limits;
    limits.max_calls_per_request = 4;
    limits.max_calls_per_binding = 6;
    limits.max_calls_per_worker = 8;
    limits.max_handles_per_request = 4;
    limits.max_handles_per_binding = 6;
    limits.max_handles_per_worker = 8;
    limits.max_bytes_per_request = 1024;
    limits.max_bytes_per_binding = 1536;
    limits.max_bytes_per_worker = 2048;

    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingHandleTable table(&ledger);
    static const char* const kBindings[4] = {"", "kv", "db", "mq"};
    std::vector<std::uint64_t> known_ids;
    std::vector<std::pair<std::uint64_t, std::string>> active_calls;
    std::uint64_t now_ns = 1000;

    for (size_t offset = 0, step = 0; offset + 6 <= size && step < 96; offset += 6, ++step) {
        const uint8_t op = data[offset] % 10;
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

        switch (op) {
        case 0: {
            // open_handle (including invalid method counts 0 and 129, zero req_id, empty binding)
            const std::uint64_t req_id = static_cast<std::uint64_t>(arg_a % 5);
            const std::string bnd = kBindings[arg_b % 4];
            const std::uint64_t deadline =
                (arg_c == 0) ? 0 : (now_ns + static_cast<std::uint64_t>(arg_c) * 10ULL);
            const std::size_t mcount = (arg_d == 255) ? (workerlet::kBindingHandleMaxMethods + 1)
                                                      : static_cast<std::size_t>(arg_d % 5);
            std::vector<std::string> methods;
            methods.reserve(mcount);
            for (std::size_t i = 0; i < mcount; ++i) {
                methods.push_back("m" + std::to_string(i));
            }
            const std::size_t before_handles = ledger.worker_counts().handles;
            std::uint64_t out_id = 0;
            workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
            const bool ok = table.open_handle(req_id, bnd, static_cast<std::size_t>(arg_b % 4),
                                              deadline, std::move(methods), &out_id, &qerr);
            if (!ok) {
                check(out_id == 0);
                check(ledger.worker_counts().handles == before_handles);
            } else {
                check(out_id != 0);
                check(ledger.worker_counts().handles == before_handles + 1);
                known_ids.push_back(out_id);
            }
            break;
        }
        case 1: {
            // has_method + is_active_at + const find
            const workerlet::BindingHandleTable& ctable = table;
            const workerlet::BindingHandleRecord* rec = ctable.find(target_id);
            const std::string m = "m" + std::to_string(arg_a % 6);
            if (rec == nullptr) {
                check(!ctable.has_method(target_id, m));
                check(!ctable.is_active_at(target_id, now_ns));
            } else {
                (void)ctable.has_method(target_id, m);
                (void)ctable.is_active_at(target_id, now_ns);
            }
            break;
        }
        case 2: {
            // mark_disposed (must be idempotent: second call returns false)
            if (table.mark_disposed(target_id)) {
                check(!table.mark_disposed(target_id));
                check(!table.is_active_at(target_id, now_ns));
            }
            break;
        }
        case 3: {
            // close_and_erase
            const std::size_t before_handles = ledger.worker_counts().handles;
            if (table.close_and_erase(target_id)) {
                check(ledger.worker_counts().handles + 1 == before_handles);
                check(!table.close_and_erase(target_id));
            } else {
                check(ledger.worker_counts().handles == before_handles);
            }
            break;
        }
        case 4: {
            // Advance monotonic clock and reap expired handles
            now_ns += static_cast<std::uint64_t>(arg_a) * 20ULL;
            const std::vector<std::uint64_t> expired = table.collect_expired(now_ns);
            for (std::size_t i = 0; i < expired.size(); ++i) {
                (void)table.mark_disposed(expired[i]);
                check(table.close_and_erase(expired[i]));
            }
            check(table.collect_expired(now_ns).empty());
            break;
        }
        case 5: {
            // Request teardown
            const std::uint64_t req_id = static_cast<std::uint64_t>((arg_a % 4) + 1);
            const std::vector<std::uint64_t> owned = table.collect_for_request(req_id);
            for (std::size_t i = 0; i < owned.size(); ++i) {
                check(table.close_and_erase(owned[i]));
            }
            check(ledger.request_counts(req_id).handles == 0);
            break;
        }
        case 6: {
            // Interleaved ledger reserve_call + reserve_bytes (ensuring multi-resource sharing)
            const std::uint64_t req_id = static_cast<std::uint64_t>((arg_a % 4) + 1);
            const std::string bnd = kBindings[(arg_b % 3) + 1];
            workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
            if (ledger.reserve_call(req_id, bnd, &qerr)) {
                active_calls.push_back(std::make_pair(req_id, bnd));
            }
            const std::size_t bytes = static_cast<std::size_t>(arg_c) * 4U;
            if (ledger.reserve_bytes(req_id, bnd, bytes, &qerr)) {
                ledger.release_bytes(req_id, bnd, bytes);
            }
            break;
        }
        case 7: {
            // Release one active call if present
            if (!active_calls.empty()) {
                const std::size_t idx = static_cast<std::size_t>(arg_a) % active_calls.size();
                ledger.release_call(active_calls[idx].first, active_calls[idx].second);
                active_calls.erase(active_calls.begin() + static_cast<std::ptrdiff_t>(idx));
            }
            break;
        }
        case 8: {
            // Verify error message lookup for arbitrary enum value
            const workerlet::BindingQuotaError err =
                static_cast<workerlet::BindingQuotaError>(arg_a % 16);
            const char* msg = workerlet::binding_quota_error_message(err);
            check(msg != nullptr);
            break;
        }
        default: {
            // Full drain of handles via collect_all()
            const std::vector<std::uint64_t> all = table.collect_all();
            for (std::size_t i = 0; i < all.size(); ++i) {
                check(table.close_and_erase(all[i]));
            }
            check(table.empty() && ledger.worker_counts().handles == 0);
            known_ids.clear();
            break;
        }
        }

        verify_invariants(table, ledger, limits, now_ns);
    }

    const std::vector<std::uint64_t> remaining = table.collect_all();
    for (std::size_t i = 0; i < remaining.size(); ++i) {
        check(table.close_and_erase(remaining[i]));
    }
    for (std::size_t i = 0; i < active_calls.size(); ++i) {
        ledger.release_call(active_calls[i].first, active_calls[i].second);
    }
    check(table.empty() && ledger.empty());
    verify_invariants(table, ledger, limits, now_ns);
    return 0;
}
