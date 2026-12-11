// Permanent regression test for [G-P3-ReallocModes] (single-worker-cdp.md §7.4.4.3):
// Verifies the four-class native C-heap accounting ledger inside QJS_DebugTakeHeapSnapshot:
//   - Class I: fresh single blocks (malloc/calloc/strdup) accounted only on non-NULL success.
//   - Class II: explicit dual-table hash rebuilds (b->ptr_slots / b->str_hash_buckets / heap IDs)
//     account for old_bytes + new_bytes coexistence peak before freeing the old table.
//   - Class III: contiguous array growth (qjs_hs_realloc) tries observable in-place growth
//     (try_expand_in_place_fn) with net-delta accounting first, and falls back to observable
//     relocating coexistence (malloc + memcpy + free) with old + new peak otherwise.
//   - Class IV: failed resize retains the old block and peak untouched; clean teardown returns
//     live_bytes to 0 with zero leaks.

extern "C" {
#include "quickjs.h"
#include "quickjs-turbo.h"
#ifdef QJS_DEBUGGER
#include "quickjs-turbo-debug.h"
#endif
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

#ifdef QJS_DEBUGGER

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) {
        fail(msg);
    }
}

struct BlockInfo {
    size_t logical_size = 0;
    size_t reserved_cap = 0;
    bool from_calloc = false;
};

struct ControlledLedgerAllocator {
    bool allow_inplace_growth = false;
    bool allow_inplace_shrink = false;
    size_t fail_malloc_after = 0; // 0 = never fail; >0 = fail on this 1-based malloc call
    size_t malloc_calls = 0;
    size_t calloc_calls = 0;
    size_t free_calls = 0;
    size_t inplace_growth_attempts = 0;
    size_t inplace_growth_successes = 0;
    size_t inplace_shrink_successes = 0;
    size_t dual_table_calloc_coexistence_observed = 0;
    size_t live_bytes = 0;
    size_t peak_bytes = 0;
    std::unordered_map<void*, BlockInfo> live_blocks;

    void reset_counters() {
        require(live_blocks.empty(), "live_blocks must be empty before reset");
        require(live_bytes == 0, "live_bytes must be 0 before reset");
        malloc_calls = 0;
        calloc_calls = 0;
        free_calls = 0;
        inplace_growth_attempts = 0;
        inplace_growth_successes = 0;
        inplace_shrink_successes = 0;
        dual_table_calloc_coexistence_observed = 0;
        peak_bytes = 0;
        fail_malloc_after = 0;
    }

    static size_t compute_slab_cap(size_t size, bool allow_inplace) {
        if (!allow_inplace || size < 128u) {
            return size;
        }
        // Reserve generous contiguous headroom for dynamic array buffers (b->nodes, b->edges,
        // b->strs, eb->data — whose initial capacities are >= 128 bytes) so qjs_hs_realloc can
        // expand in place across multiple doublings without relocating, while keeping small
        // Class I strdup allocations exact-sized.
        size_t cap = std::max<size_t>(size * 8u, 2u * 1024u * 1024u);
        return cap;
    }

    static void* malloc_cb(void* opaque, size_t size) {
        auto* self = static_cast<ControlledLedgerAllocator*>(opaque);
        self->malloc_calls++;
        if (self->fail_malloc_after != 0 && self->malloc_calls == self->fail_malloc_after) {
            return nullptr;
        }
        const size_t cap = compute_slab_cap(size, self->allow_inplace_growth);
        void* ptr = std::malloc(cap);
        if (!ptr) {
            return nullptr;
        }
        self->live_blocks[ptr] = BlockInfo{size, cap, false};
        self->live_bytes += size;
        self->peak_bytes = std::max(self->peak_bytes, self->live_bytes);
        return ptr;
    }

    static void* calloc_cb(void* opaque, size_t count, size_t elem_size) {
        auto* self = static_cast<ControlledLedgerAllocator*>(opaque);
        self->calloc_calls++;
        const size_t total = count * elem_size;
        // Detect Class II dual-table hash rebuilds: a second live calloc block with size == 2x an
        // existing live calloc block (e.g. b->ptr_slots or b->str_hash_buckets doubling).
        for (const auto& kv : self->live_blocks) {
            if (kv.second.from_calloc && kv.second.logical_size * 2u == total) {
                self->dual_table_calloc_coexistence_observed++;
                break;
            }
        }
        void* ptr = std::calloc(count, elem_size);
        if (!ptr) {
            return nullptr;
        }
        self->live_blocks[ptr] = BlockInfo{total, total, true};
        self->live_bytes += total;
        self->peak_bytes = std::max(self->peak_bytes, self->live_bytes);
        return ptr;
    }

    static int try_expand_cb(void* opaque, void* ptr, size_t old_size, size_t new_size) {
        auto* self = static_cast<ControlledLedgerAllocator*>(opaque);
        auto it = self->live_blocks.find(ptr);
        require(it != self->live_blocks.end(), "try_expand_in_place_fn called on unknown ptr");
        require(it->second.logical_size == old_size,
                "try_expand_in_place_fn old_size mismatch with tracked logical size");
        if (new_size < old_size) {
            if (!self->allow_inplace_shrink) {
                return 0;
            }
            const size_t delta = old_size - new_size;
            require(self->live_bytes >= delta, "live_bytes underflow on in-place shrink");
            self->live_bytes -= delta;
            it->second.logical_size = new_size;
            self->inplace_shrink_successes++;
            return 1;
        }
        self->inplace_growth_attempts++;
        if (!self->allow_inplace_growth || new_size > it->second.reserved_cap) {
            return 0;
        }
        const size_t delta = new_size - old_size;
        self->live_bytes += delta;
        self->peak_bytes = std::max(self->peak_bytes, self->live_bytes);
        it->second.logical_size = new_size;
        self->inplace_growth_successes++;
        return 1;
    }

    static void free_cb(void* opaque, void* ptr, size_t size) {
        if (!ptr) {
            return;
        }
        auto* self = static_cast<ControlledLedgerAllocator*>(opaque);
        auto it = self->live_blocks.find(ptr);
        require(it != self->live_blocks.end(), "free_fn called on unknown or already-freed ptr");
        require(it->second.logical_size == size, "free_fn size mismatch: expected " +
                                                     std::to_string(it->second.logical_size) +
                                                     ", got " + std::to_string(size));
        require(self->live_bytes >= size, "live_bytes underflow on free");
        self->live_bytes -= size;
        self->live_blocks.erase(it);
        self->free_calls++;
        std::free(ptr);
    }

    QJSDebugSnapshotAllocator make_vtable(bool provide_try_expand) {
        return QJSDebugSnapshotAllocator{
            malloc_cb, calloc_cb, provide_try_expand ? try_expand_cb : nullptr, free_cb, this,
        };
    }
};

int count_chunk_cb(const char*, size_t len, void* opaque) {
    *static_cast<size_t*>(opaque) += len;
    return 0;
}

void test_four_class_heap_snapshot_ledger() {
    require(QJS_DebugIsSupported() == 1, "QJS_DebugIsSupported must be 1");

    JSRuntime* rt = JS_NewRuntime();
    JSContext* ctx = JS_NewContext(rt);
    require(rt != nullptr && ctx != nullptr, "failed to create QuickJS runtime/context");
    JS_SetGCThreshold(rt, static_cast<size_t>(-1));

    // Populate a JS graph that exercises all 4 accounting classes and pushes b->edges across a
    // power-of-2 doubling (e.g. 16384 -> 32768) during Step 5's unrooted-cycle attachment loop,
    // while Step 5's BFS arrays are already live. That guarantees the Class III relocating
    // old+new coexistence peak (+256 KiB) strictly exceeds the in-place net-delta peak even after
    // Step 7 allocates its 64 KiB stream buffer.
    const char* populate_js = "globalThis.__graph = [];\n"
                              "for (let i = 0; i < 400; i++) {\n"
                              "  globalThis.__graph.push({ id: i, tag: 'node_' + i });\n"
                              "}\n"
                              "(() => {\n"
                              "  for (let i = 0; i < 16500; i++) {\n"
                              "    const c = {};\n"
                              "    c.self = c;\n"
                              "  }\n"
                              "})();\n";
    JSValue eval_res =
        JS_Eval(ctx, populate_js, std::strlen(populate_js), "graph.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(eval_res), "failed to populate test heap graph");
    JS_FreeValue(ctx, eval_res);

    // Warm up persistent heap IDs once so both in-place and relocating measurements compare
    // against an identical steady-state persistent_heap_id_bytes baseline.
    {
        QJSDebugHeapSnapshotOptions warm_opts = {};
        warm_opts.struct_size = static_cast<uint32_t>(sizeof(warm_opts));
        size_t warm_bytes = 0;
        require(QJS_DebugTakeHeapSnapshot(rt, ctx, &warm_opts, count_chunk_cb, nullptr,
                                          &warm_bytes) == 0,
                "warm-up snapshot failed");
        require(warm_bytes > 1000, "warm-up snapshot output too small");
    }

    size_t baseline_persist_bytes = 0;
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, nullptr, &baseline_persist_bytes) == 0,
            "failed to query baseline persistent_id_bytes");
    require(baseline_persist_bytes > 0, "persistent_id_bytes must be > 0 after warm-up");

    ControlledLedgerAllocator ctrl;

    // 1. In-place growth mode (Class III observable in-place expansion: net-delta accounting).
    ctrl.allow_inplace_growth = true;
    ctrl.allow_inplace_shrink = true;
    ctrl.reset_counters();
    QJSDebugSnapshotAllocator inplace_alloc = ctrl.make_vtable(true);

    QJSDebugHeapSnapshotOptions opts = {};
    opts.struct_size = static_cast<uint32_t>(sizeof(opts));
    opts.allocator = &inplace_alloc;
    size_t inplace_out_bytes = 0;
    require(
        QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr, &inplace_out_bytes) == 0,
        "in-place unlimited snapshot failed");
    require(inplace_out_bytes > 1000, "in-place snapshot produced too few bytes");
    require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
            "in-place snapshot leaked allocator blocks");
    require(ctrl.inplace_growth_successes > 0,
            "expected at least one Class III in-place growth in snapshot");
    require(ctrl.dual_table_calloc_coexistence_observed > 0,
            "expected at least one Class II dual-table hash rehash coexistence");

    size_t inplace_peak_total = 0;
    size_t persist_after_inplace = 0;
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &inplace_peak_total, &persist_after_inplace) ==
                0,
            "stats after in-place snapshot failed");
    require(persist_after_inplace == baseline_persist_bytes,
            "persistent_id_bytes changed unexpectedly across identical graph");
    require(inplace_peak_total == ctrl.peak_bytes + baseline_persist_bytes,
            "engine in-place peak (" + std::to_string(inplace_peak_total) +
                ") must equal allocator peak + persistent IDs (" +
                std::to_string(ctrl.peak_bytes + baseline_persist_bytes) + ")");

    // 2. Relocating mode (try_expand_in_place_fn == nullptr -> malloc + memcpy + free coexistence).
    ctrl.allow_inplace_growth = false;
    ctrl.allow_inplace_shrink = false;
    ctrl.reset_counters();
    QJSDebugSnapshotAllocator reloc_alloc = ctrl.make_vtable(false);
    opts.allocator = &reloc_alloc;
    opts.max_native_bytes = 0;
    size_t reloc_out_bytes = 0;
    require(QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr, &reloc_out_bytes) ==
                0,
            "relocating unlimited snapshot failed");
    require(reloc_out_bytes == inplace_out_bytes,
            "in-place and relocating snapshots must emit identical byte count");
    require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
            "relocating snapshot leaked allocator blocks");

    size_t reloc_peak_total = 0;
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &reloc_peak_total, nullptr) == 0,
            "stats after relocating snapshot failed");
    require(reloc_peak_total == ctrl.peak_bytes + baseline_persist_bytes,
            "engine relocating peak must equal allocator peak + persistent IDs");
    require(reloc_peak_total > inplace_peak_total,
            "relocating coexistence peak (" + std::to_string(reloc_peak_total) +
                ") must strictly exceed in-place net-delta peak (" +
                std::to_string(inplace_peak_total) + ")");

    // 3. Exact boundary cap = inplace_peak_total:
    //    - In-place mode MUST PASS with exact peak == inplace_peak_total.
    //    - Relocating mode MUST REJECT pre-alloc (never exceeding cap) with 0 leaked blocks.
    //    - Relocating mode with cap = reloc_peak_total MUST PASS with peak == reloc_peak_total.
    {
        ctrl.allow_inplace_growth = true;
        ctrl.reset_counters();
        opts.allocator = &inplace_alloc;
        opts.max_native_bytes = inplace_peak_total;
        size_t capped_inplace_bytes = 0;
        require(QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr,
                                          &capped_inplace_bytes) == 0,
                "in-place snapshot under exact inplace_peak_total cap must pass");
        size_t observed_peak = 0;
        require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &observed_peak, nullptr) == 0,
                "stats query failed");
        require(observed_peak == inplace_peak_total,
                "exact-cap in-place peak mismatch: got " + std::to_string(observed_peak) +
                    ", expected " + std::to_string(inplace_peak_total));
        require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
                "exact-cap in-place leaked blocks");

        ctrl.allow_inplace_growth = false;
        ctrl.reset_counters();
        opts.allocator = &reloc_alloc;
        opts.max_native_bytes = inplace_peak_total;
        size_t rejected_reloc_bytes = 0;
        require(QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr,
                                          &rejected_reloc_bytes) < 0,
                "relocating snapshot under inplace_peak_total cap must reject pre-alloc");
        require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
                "rejected relocating snapshot leaked blocks");
        require(ctrl.peak_bytes + baseline_persist_bytes <= inplace_peak_total,
                "pre-alloc cap check must prevent allocator peak from exceeding max_native_bytes");
        require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &observed_peak, nullptr) == 0,
                "stats query after rejected relocating snapshot failed");
        require(observed_peak <= inplace_peak_total,
                "engine last_peak_bytes exceeded cap on pre-alloc rejection");

        ctrl.reset_counters();
        opts.max_native_bytes = reloc_peak_total;
        size_t exact_reloc_bytes = 0;
        require(QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr,
                                          &exact_reloc_bytes) == 0,
                "relocating snapshot under exact reloc_peak_total cap must pass");
        require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &observed_peak, nullptr) == 0,
                "stats query after exact relocating snapshot failed");
        require(observed_peak == reloc_peak_total, "exact-cap relocating peak mismatch");
        require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
                "exact-cap relocating leaked blocks");
    }

    // 4. Class IV failed resize: inject a malloc failure mid-snapshot (during a relocating resize)
    //    and confirm the old block is preserved and cleanly freed with zero leaks or double-frees.
    {
        const size_t total_reloc_mallocs = ctrl.malloc_calls;
        require(total_reloc_mallocs > 4, "expected >4 malloc calls during relocating snapshot");
        for (size_t fail_at : {size_t{1}, total_reloc_mallocs / 3u, total_reloc_mallocs / 2u,
                               total_reloc_mallocs - 1u}) {
            ctrl.allow_inplace_growth = false;
            ctrl.reset_counters();
            ctrl.fail_malloc_after = fail_at;
            opts.allocator = &reloc_alloc;
            opts.max_native_bytes = 0;
            size_t out_bytes = 0;
            require(QJS_DebugTakeHeapSnapshot(rt, ctx, &opts, count_chunk_cb, nullptr, &out_bytes) <
                        0,
                    "injected malloc failure at call " + std::to_string(fail_at) +
                        " must fail snapshot cleanly");
            require(ctrl.live_bytes == 0 && ctrl.live_blocks.empty(),
                    "failed resize/alloc at call " + std::to_string(fail_at) +
                        " leaked allocator blocks");
            require(ctrl.free_calls == (ctrl.malloc_calls - 1u) + ctrl.calloc_calls,
                    "every succeeded alloc before failure must be freed exactly once");
        }
    }

    // 5. Persistent heap ID detach cleanup.
    QJSDebugCallbacks cbs = {};
    cbs.struct_size = static_cast<uint32_t>(sizeof(cbs));
    require(QJS_DebugAttach(rt, ctx, &cbs, nullptr) == 0, "QJS_DebugAttach failed");
    QJS_DebugDetach(rt);
    size_t persist_after_detach = 999;
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, nullptr, &persist_after_detach) == 0,
            "stats after detach failed");
    require(persist_after_detach == 0, "QJS_DebugDetach must release persistent heap ID table");

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

#endif // QJS_DEBUGGER

} // namespace

int main() {
#ifdef QJS_DEBUGGER
    test_four_class_heap_snapshot_ledger();
    std::cout << "PASS: [G-P3-ReallocModes] four-class heap snapshot allocator ledger verified"
              << std::endl;
#else
    std::cout << "SKIP: QJS_DEBUGGER disabled" << std::endl;
#endif
    return 0;
}
