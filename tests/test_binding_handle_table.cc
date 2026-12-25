// Unit tests for Binding RPC v2 M4D BindingHandleTable (leases, idempotent
// disposal, 3-tier handle quotas, and request cleanup).

#include "worker/binding_handle_table.h"
#include "worker/binding_rpc_ledger.h"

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

void test_basic_lifecycle_and_leases() {
    workerlet::BindingRpcLedger ledger;
    workerlet::BindingHandleTable table(&ledger);

    std::uint64_t id1 = 0;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    require(table.open_handle(10, "db", 0, 1000, {"next", "count"}, &id1, &qerr), "open handle 1");
    require(id1 != 0 && table.size() == 1, "handle 1 recorded");
    require(table.has_method(id1, "next") && table.has_method(id1, "count") &&
                !table.has_method(id1, "secret"),
            "method membership check");
    require(table.is_active_at(id1, 999), "active before deadline");
    require(!table.is_active_at(id1, 1000), "inactive at deadline");

    std::uint64_t id2 = 0;
    require(table.open_handle(10, "db", 0, 2000, {"read"}, &id2, &qerr), "open handle 2");
    require(id2 != id1 && table.size() == 2, "distinct handle id");

    const std::vector<std::uint64_t> exp = table.collect_expired(1500);
    require(exp.size() == 1 && exp[0] == id1, "only id1 expired at 1500");

    require(table.mark_disposed(id1), "first mark_disposed succeeds");
    require(!table.mark_disposed(id1), "second mark_disposed is idempotent no-op");
    require(!table.is_active_at(id1, 500), "disposed handle inactive even before deadline");

    require(table.close_and_erase(id1), "erase id1");
    require(!table.close_and_erase(id1), "second erase id1 returns false");
    require(table.size() == 1, "size decremented");

    const std::vector<std::uint64_t> req10 = table.collect_for_request(10);
    require(req10.size() == 1 && req10[0] == id2, "collect_for_request finds id2");
    require(table.close_and_erase(id2), "erase id2");
    require(table.empty() && ledger.worker_counts().handles == 0, "clean zero leak");
}

void test_three_tier_handle_quotas() {
    workerlet::BindingRpcLimits limits;
    limits.max_handles_per_request = 3;
    limits.max_handles_per_binding = 5;
    limits.max_handles_per_worker = 7;

    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingHandleTable table(&ledger);

    // Exhaust per-request limit (3).
    std::vector<std::uint64_t> ids;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    for (int i = 0; i < 3; ++i) {
        std::uint64_t id = 0;
        require(table.open_handle(1, "b1", 0, 5000, {"m"}, &id, &qerr), "req1 open");
        ids.push_back(id);
    }
    std::uint64_t overflow_id = 0;
    require(!table.open_handle(1, "b1", 0, 5000, {"m"}, &overflow_id, &qerr),
            "per-request handle limit enforced");
    require(qerr == workerlet::BindingQuotaError::kRequestHandleLimit, "per-request error kind");

    // Exhaust per-Binding limit (5) using req 2 (2 more).
    for (int i = 0; i < 2; ++i) {
        std::uint64_t id = 0;
        require(table.open_handle(2, "b1", 0, 5000, {"m"}, &id, &qerr), "req2 b1 open");
        ids.push_back(id);
    }
    require(!table.open_handle(2, "b1", 0, 5000, {"m"}, &overflow_id, &qerr),
            "per-binding handle limit enforced");
    require(qerr == workerlet::BindingQuotaError::kBindingHandleLimit, "per-binding error kind");

    // Exhaust per-worker limit (7) using b2 (2 more).
    for (int i = 0; i < 2; ++i) {
        std::uint64_t id = 0;
        require(table.open_handle(3, "b2", 1, 5000, {"m"}, &id, &qerr), "req3 b2 open");
        ids.push_back(id);
    }
    require(!table.open_handle(3, "b2", 1, 5000, {"m"}, &overflow_id, &qerr),
            "per-worker handle limit enforced");
    require(qerr == workerlet::BindingQuotaError::kWorkerHandleLimit, "per-worker error kind");

    // Empty / >128 method list rejected without consuming quota.
    require(table.close_and_erase(ids.back()), "free 1 slot");
    ids.pop_back();
    std::vector<std::string> too_many(129, "m");
    require(!table.open_handle(3, "b2", 1, 5000, {}, &overflow_id, &qerr),
            "empty methods rejected");
    require(!table.open_handle(3, "b2", 1, 5000, too_many, &overflow_id, &qerr),
            ">128 methods rejected");
    require(ledger.worker_counts().handles == 6, "rejected calls did not leak quota");

    for (std::size_t i = 0; i < ids.size(); ++i) {
        require(table.close_and_erase(ids[i]), "cleanup erase");
    }
    require(table.empty() && ledger.worker_counts().handles == 0, "all quotas refilled");
}

void test_edge_cases_const_queries_and_collect_all() {
    // Null-ledger table fails closed without touching outputs.
    {
        workerlet::BindingHandleTable null_table(NULL);
        std::uint64_t id = 99;
        workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kWorkerHandleLimit;
        require(!null_table.open_handle(1, "b", 0, 1000, {"m"}, &id, &qerr),
                "null ledger rejects open_handle");
        require(id == 0 && qerr == workerlet::BindingQuotaError::kOk,
                "rejected open_handle resets output parameters");
    }

    workerlet::BindingRpcLedger ledger;
    workerlet::BindingHandleTable table(&ledger);
    const workerlet::BindingHandleTable& ctable = table;

    // Invalid inputs rejected cleanly (including NULL optional out pointers).
    std::uint64_t bad_id = 123;
    require(!table.open_handle(0, "db", 0, 1000, {"m"}, &bad_id, NULL) && bad_id == 0,
            "zero owner_request_id rejected");
    require(!table.open_handle(1, "", 0, 1000, {"m"}, &bad_id, NULL) && bad_id == 0,
            "empty owner_binding_id rejected");
    require(!table.open_handle(1, "db", 0, 1000, {}, NULL, NULL),
            "empty methods rejected with NULL out pointers");
    require(table.empty() && ledger.empty(), "rejected inputs leave table and ledger empty");

    // Missing-handle queries across mutable/const find, has_method, is_active_at, mark_disposed.
    require(table.find(9999) == NULL && ctable.find(9999) == NULL, "missing handle returns NULL");
    require(!ctable.has_method(9999, "m"), "has_method false for missing handle");
    require(!ctable.is_active_at(9999, 0), "is_active_at false for missing handle");
    require(!table.mark_disposed(9999), "mark_disposed false for missing handle");
    require(!table.close_and_erase(9999), "close_and_erase false for missing handle");
    require(ctable.collect_all().empty(), "collect_all empty on fresh table");
    require(ctable.collect_expired(1000).empty(), "collect_expired empty on fresh table");
    require(ctable.collect_for_request(42).empty(), "collect_for_request empty for absent request");

    // Infinite lease (lease_deadline_ns == 0) stays active forever and never expires.
    std::uint64_t inf_id = 0;
    std::uint64_t exp_id = 0;
    std::uint64_t other_req_id = 0;
    require(table.open_handle(10, "db", 0, 0, {"read", "write"}, &inf_id, NULL),
            "open infinite-lease handle");
    require(table.open_handle(10, "db", 0, 500, {"ping"}, &exp_id, NULL), "open expiring handle");
    require(table.open_handle(20, "cache", 1, 0, {"get"}, &other_req_id, NULL),
            "open second-request handle");
    // Open with NULL out_handle_id and NULL out_quota_error still succeeds and is tracked.
    require(table.open_handle(20, "cache", 1, 800, {"del"}, NULL, NULL),
            "open handle with NULL optional outputs");

    require(ctable.find(inf_id) != NULL && ctable.find(inf_id)->owner_request_id == 10 &&
                ctable.find(inf_id)->owner_binding_id == "db",
            "const find returns valid record");
    require(ctable.is_active_at(inf_id, UINT64_C(0xFFFFFFFFFFFFFFFE)),
            "zero deadline means infinite lease");
    require(ctable.collect_expired(UINT64_C(0xFFFFFFFFFFFFFFFE)).size() == 2,
            "only handles with non-zero deadline expire");

    const std::vector<std::uint64_t> all = ctable.collect_all();
    require(all.size() == 4, "collect_all returns all 4 active handles");
    require(ctable.collect_for_request(10).size() == 2, "req 10 owns 2 handles");
    require(ctable.collect_for_request(20).size() == 2, "req 20 owns 2 handles");
    require(ctable.collect_for_request(30).empty(), "req 30 owns 0 handles");

    // Drain every handle collected by collect_all() and verify zero leaks.
    for (std::size_t i = 0; i < all.size(); ++i) {
        require(table.close_and_erase(all[i]), "erase collected handle");
    }
    require(table.empty() && ctable.collect_all().empty() && ledger.empty(),
            "all handles drained cleanly");
}

} // namespace

int main() {
    test_basic_lifecycle_and_leases();
    test_three_tier_handle_quotas();
    test_edge_cases_const_queries_and_collect_all();
    return 0;
}
