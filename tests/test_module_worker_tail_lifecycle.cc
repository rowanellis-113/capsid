// Permanent regression gates for Native Module Worker Stage M3
// (docs/design/runtime/module-worker-runtime.md §§4.1-4.5, 5.3, 7):
//   [G-MW-WaitUntilLifetimeAndBackpressure]
//   [G-MW-Segmented101AndError]
//   [G-MW-UpgradeOwnerSplitAndCancel]

#include "workerlet/runtime.h"
#include "common/win32_compat.h"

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

struct RecordedTailEvent {
    uint64_t request_id = 0;
    uint32_t event_kind = 0;
    uint32_t active_tails_total = 0;
    uint32_t settled_count = 0;
    uint32_t rejected_count = 0;
};

struct WorkerHarness {
    workerlet_worker* worker = nullptr;
    std::vector<RecordedTailEvent> tail_events;
    std::vector<std::string> logs;

    ~WorkerHarness() {
        if (worker != nullptr) {
            workerlet_worker_shutdown(worker);
            workerlet_worker_flush(worker);
            workerlet_worker_destroy(worker);
        }
    }

    workerlet_event next_event_timeout(int timeout_ms, const char* what) {
        for (int i = 0; i < timeout_ms / 10 + 1; ++i) {
            const workerlet_result fl = workerlet_worker_flush(worker);
            workerlet_event ev = {};
            ev.struct_size = sizeof(ev);
            const workerlet_result res = workerlet_worker_next_event(worker, &ev);
            if (res == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE) {
                    workerlet_tail_lifecycle tl = {};
                    require(workerlet_tail_lifecycle_decode(&ev, &tl, sizeof(tl)) == WORKERLET_OK,
                            "decode tail lifecycle");
                    RecordedTailEvent rec;
                    rec.request_id = ev.request_id;
                    rec.event_kind = tl.event_kind;
                    rec.active_tails_total = tl.active_tails_total;
                    rec.settled_count = tl.settled_count;
                    rec.rejected_count = tl.rejected_count;
                    tail_events.push_back(rec);
                } else if (ev.type == WORKERLET_EVENT_LOG && ev.payload.data &&
                           ev.payload.size >= 2) {
                    const uint16_t level_len = static_cast<uint16_t>(ev.payload.data[0]) |
                                               (static_cast<uint16_t>(ev.payload.data[1]) << 8);
                    if (2u + level_len <= ev.payload.size) {
                        logs.emplace_back(
                            reinterpret_cast<const char*>(ev.payload.data + 2 + level_len),
                            ev.payload.size - 2 - level_len);
                    }
                }
                return ev;
            }
            require(fl == WORKERLET_OK || fl == WORKERLET_WOULD_BLOCK,
                    std::string(what) + " flush: " + workerlet_result_string(fl));
            require(res == WORKERLET_WOULD_BLOCK,
                    std::string(what) + " next_event: " + workerlet_result_string(res));
            workerlet_pollfd pfd = {};
            pfd.fd = workerlet_worker_fd(worker);
            pfd.events = POLLIN;
            workerlet::win32::workerlet_poll(&pfd, 1, 10);
        }
        fail(std::string(what) + ": event timeout");
        return {};
    }

    void wait_ready(const char* what) {
        for (;;) {
            workerlet_event ev = next_event_timeout(8000, what);
            if (ev.type == WORKERLET_EVENT_READY) {
                return;
            }
            if (ev.type == WORKERLET_EVENT_ERROR || ev.type == WORKERLET_EVENT_EXIT) {
                std::string detail;
                if (ev.payload.data && ev.payload.size) {
                    detail.assign(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
                }
                fail(std::string(what) + ": worker error/exit: " + detail);
            }
        }
    }

    struct HttpResult {
        uint32_t status = 0;
        std::string body;
        bool is_error = false;
        uint32_t error_flags = 0;
        std::string error_text;
        std::vector<std::string> sequence;
    };

    HttpResult do_get(uint64_t req_id, const std::string& path, bool wait_tail_terminal = false) {
        require(workerlet_worker_begin_bodyless_request(worker, req_id, "GET",
                                                        ("http://example.local" + path).c_str(),
                                                        nullptr, 0) == WORKERLET_OK,
                "begin_bodyless_request " + path);
        HttpResult res;
        bool http_done = false;
        bool tail_entered = false;
        bool tail_done = false;
        while (!http_done || (wait_tail_terminal && tail_entered && !tail_done)) {
            workerlet_event ev = next_event_timeout(8000, path.c_str());
            if (ev.type == WORKERLET_EVENT_EXIT) {
                fail("unexpected worker EXIT during " + path);
            }
            if (ev.request_id != req_id) {
                continue;
            }
            if (ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE) {
                if (ev.status == WORKERLET_TAIL_EVENT_ENTERED) {
                    tail_entered = true;
                    res.sequence.push_back("TAIL_ENTERED");
                } else if (ev.status == WORKERLET_TAIL_EVENT_COMPLETED) {
                    tail_done = true;
                    res.sequence.push_back("TAIL_COMPLETED");
                } else if (ev.status == WORKERLET_TAIL_EVENT_TIMED_OUT) {
                    tail_done = true;
                    res.sequence.push_back("TAIL_TIMED_OUT");
                } else if (ev.status == WORKERLET_TAIL_EVENT_CANCELLED) {
                    tail_done = true;
                    res.sequence.push_back("TAIL_CANCELLED");
                }
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                res.status = ev.status;
                res.sequence.push_back("HEAD:" + std::to_string(ev.status));
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY && ev.payload.data &&
                       ev.payload.size) {
                res.body.append(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                http_done = true;
                res.sequence.push_back("END");
            } else if (ev.type == WORKERLET_EVENT_ERROR ||
                       ev.type == WORKERLET_EVENT_REQUEST_TIMEOUT) {
                http_done = true;
                res.is_error = true;
                res.error_flags = ev.flags;
                if (ev.payload.data && ev.payload.size) {
                    res.error_text.assign(reinterpret_cast<const char*>(ev.payload.data),
                                          ev.payload.size);
                }
                res.sequence.push_back("ERROR");
            }
        }
        return res;
    }
};

void spawn_mw_worker(const char* worker_path, uint32_t tail_timeout_ms, uint32_t max_active_tails,
                     uint32_t max_queued_bytes, uint64_t request_timeout_ms,
                     const std::string& bundle,
                     const std::vector<std::pair<std::string, std::string>>& bindings,
                     WorkerHarness* out) {
    workerlet_worker_config cfg;
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.strict_sandbox = 0;
    cfg.max_queued_bytes = max_queued_bytes;
    cfg.request_timeout_ms = request_timeout_ms;

    workerlet_module_worker_options mw = {};
    mw.struct_size = sizeof(mw);
    mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
    mw.tail_timeout_ms = tail_timeout_ms;
    mw.max_active_tails = max_active_tails;

    workerlet_protocol_options opts;
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities =
        WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
        WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
        WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL | WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME |
        WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
    opts.module_worker = &mw;

    require(workerlet_worker_spawn_ex(&cfg, &opts, &out->worker) == WORKERLET_OK,
            "spawn MW worker");
    const std::string empty_cfg = "{}";
    for (const auto& b : bindings) {
        workerlet_binding_policy policy = {};
        workerlet_sandbox_requirements sandbox = {};
        workerlet_binding_descriptor desc = {};
        desc.struct_size = sizeof(desc);
        desc.version = WORKERLET_BINDING_DESCRIPTOR_VERSION;
        desc.binding_name = b.first.c_str();
        desc.source.data = reinterpret_cast<const uint8_t*>(b.second.data());
        desc.source.size = b.second.size();
        desc.config_json.data = reinterpret_cast<const uint8_t*>(empty_cfg.data());
        desc.config_json.size = empty_cfg.size();
        desc.policy = &policy;
        desc.sandbox = &sandbox;
        require(workerlet_worker_load_binding(out->worker, &desc) == WORKERLET_OK,
                "load binding " + b.first);
    }
    require(workerlet_worker_load_bundle(out->worker,
                                         reinterpret_cast<const uint8_t*>(bundle.data()),
                                         bundle.size()) == WORKERLET_OK,
            "load bundle");
    out->wait_ready("spawn_mw_worker");
}

// Gate 1: [G-MW-WaitUntilLifetimeAndBackpressure]
void test_wait_until_lifetime_and_backpressure(const char* worker_path) {
    const std::string bundle = R"JS(
let tailCounter = 0;
let orphanTimerFired = 0;

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const path = url.pathname;

    if (path === '/reentrant-cap') {
      const resolvers = [];
      for (let i = 0; i < 63; ++i) {
        ctx.waitUntil(new Promise((r) => resolvers.push(r)));
      }
      let innerThrewRange = false;
      const reentrantThenable = {
        get then() {
          try {
            ctx.waitUntil(Promise.resolve('65th'));
          } catch (e) {
            innerThrewRange = e instanceof RangeError;
          }
          return (resolve) => setTimeout(() => resolve('64th'), 25);
        }
      };
      ctx.waitUntil(reentrantThenable);
      // 65th direct call must also throw RangeError.
      let direct65Range = false;
      try {
        ctx.waitUntil(Promise.resolve('extra'));
      } catch (e) {
        direct65Range = e instanceof RangeError;
      }
      setTimeout(() => {
        for (const r of resolvers) r();
      }, 25);
      return new Response(JSON.stringify({ innerThrewRange, direct65Range }));
    }

    if (path === '/throwing-then-getter') {
      let syncThrew = false;
      try {
        ctx.waitUntil({
          get then() {
            throw new Error('boom-getter');
          }
        });
      } catch (_e) {
        syncThrew = true;
      }
      // Keep a live tail task so kTailCompleted reports cumulative settled=2, rejected=1.
      ctx.waitUntil(new Promise((r) => setTimeout(r, 30)));
      return new Response(JSON.stringify({ syncThrew }));
    }

    if (path === '/64-settled-then-65th') {
      for (let i = 0; i < 64; ++i) {
        ctx.waitUntil(Promise.resolve(i));
      }
      // Flush microtasks so all 64 settle and candidate_tail_groups_ empties!
      await Promise.resolve();
      await Promise.resolve();
      let threw65 = false;
      try {
        ctx.waitUntil(Promise.resolve('65th'));
      } catch (e) {
        threw65 = e instanceof RangeError;
      }
      return new Response(JSON.stringify({ threw65 }));
    }

    if (path === '/two-wave') {
      // Wave 1: 1 rejected promise settles BEFORE HTTP returns (candidate table empties).
      ctx.waitUntil(Promise.reject(new Error('wave1-err')));
      await Promise.resolve();
      await Promise.resolve();
      // Wave 2: 1 fulfilling promise settles AFTER ResponseEnd.
      ctx.waitUntil(new Promise((r) => setTimeout(() => { tailCounter += 1; r(); }, 30)));
      return new Response('two-wave-ok');
    }

    if (path === '/pooled-fresh') {
      ctx.waitUntil(new Promise((r) => setTimeout(() => { tailCounter += 10; r(); }, 20)));
      return new Response('fresh:' + tailCounter);
    }

    if (path === '/nested-tail') {
      ctx.waitUntil(new Promise((r) => {
        setTimeout(() => {
          ctx.waitUntil(new Promise((r2) => setTimeout(() => { tailCounter += 100; r2(); }, 25)));
          r();
        }, 15);
      }));
      return new Response('nested-ok');
    }

    if (path === '/zero-tail') {
      return new Response('zero-tail:' + tailCounter + ':orphan=' + orphanTimerFired);
    }

    if (path === '/tail-timeout-orphan') {
      // Never settles; orphan timer at 400ms must be actively canceled at 150ms tail timeout!
      ctx.waitUntil(new Promise(() => {
        setTimeout(() => { orphanTimerFired += 1; }, 400);
      }));
      return new Response('will-timeout');
    }

    if (path === '/tail-cpu-spin') {
      ctx.waitUntil(new Promise((resolve) => {
        setTimeout(() => {
          while (true) {}
          resolve();
        }, 15);
      }));
      return new Response('will-spin');
    }

    if (path === '/throw-with-tail') {
      ctx.waitUntil(new Promise((r) => setTimeout(() => { tailCounter += 1000; r(); }, 25)));
      throw new Error('handler-boom');
    }

    if (path === '/slow-cancel') {
      ctx.waitUntil(new Promise((r) => setTimeout(() => { orphanTimerFired += 10; r(); }, 250)));
      await new Promise((r) => setTimeout(r, 5000));
      return new Response('unreachable');
    }

    return new Response('unknown', { status: 404 });
  }
};
)JS";

    WorkerHarness h;
    spawn_mw_worker(worker_path, /*tail_timeout_ms=*/150, /*max_active_tails=*/16, 65536, 5000,
                    bundle, {}, &h);

    // 1. Pre-conversion quota reservation (63 + re-entrant get then() -> cap strictly 64).
    {
        h.tail_events.clear();
        const auto r = h.do_get(1, "/reentrant-cap", true);
        require(r.status == 200 && r.body == "{\"innerThrewRange\":true,\"direct65Range\":true}",
                "reentrant-cap failed: " + r.body);
        require(h.tail_events.size() == 2 &&
                    h.tail_events[0].event_kind == WORKERLET_TAIL_EVENT_ENTERED &&
                    h.tail_events[1].event_kind == WORKERLET_TAIL_EVENT_COMPLETED &&
                    h.tail_events[1].settled_count == 64 && h.tail_events[1].rejected_count == 0,
                "reentrant-cap must admit strictly 64 promises, got settled=" +
                    std::to_string(h.tail_events.empty() ? 0 : h.tail_events.back().settled_count));
    }

    // 2. Throwing get then() produces rejected Promise (syncThrew==false, settled=2, rejected=1).
    {
        h.tail_events.clear();
        const auto r = h.do_get(2, "/throwing-then-getter", true);
        require(r.status == 200 && r.body == "{\"syncThrew\":false}",
                "throwing-then-getter failed: " + r.body);
        require(h.tail_events.size() == 2 &&
                    h.tail_events[1].event_kind == WORKERLET_TAIL_EVENT_COMPLETED &&
                    h.tail_events[1].settled_count == 2 && h.tail_events[1].rejected_count == 1,
                "throwing-then-getter must count 2 settled, 1 rejected");
    }

    // 3. 64 settled before HTTP end -> 65th throws RangeError, 0 tail frames emitted!
    {
        h.tail_events.clear();
        const auto r = h.do_get(3, "/64-settled-then-65th", false);
        require(r.status == 200 && r.body == "{\"threw65\":true}",
                "64-settled-then-65th failed: " + r.body);
        require(h.tail_events.empty(), "64 settled before HTTP end must emit 0 tail frames");
    }

    // 4. Two-wave single request -> Entered(0,0) before ResponseEnd, then Completed(2,1).
    {
        h.tail_events.clear();
        const auto r = h.do_get(4, "/two-wave", true);
        require(r.status == 200 && r.body == "two-wave-ok", "two-wave failed: " + r.body);
        require(r.sequence.size() == 4 && r.sequence[0] == "HEAD:200" &&
                    r.sequence[1] == "TAIL_ENTERED" && r.sequence[2] == "END" &&
                    r.sequence[3] == "TAIL_COMPLETED",
                "two-wave event ordering mismatch");
        require(h.tail_events.size() == 2 && h.tail_events[0].settled_count == 0 &&
                    h.tail_events[0].rejected_count == 0 && h.tail_events[1].settled_count == 2 &&
                    h.tail_events[1].rejected_count == 1,
                "two-wave counters must be Entered(0,0) -> Completed(2,1)");
    }

    // 5. Pooled token reuse starts cleanly from 0 (settled=1, rejected=0).
    {
        h.tail_events.clear();
        const auto r = h.do_get(5, "/pooled-fresh", true);
        require(r.status == 200 && r.body == "fresh:1", "pooled-fresh failed: " + r.body);
        require(h.tail_events.size() == 2 && h.tail_events[1].settled_count == 1 &&
                    h.tail_events[1].rejected_count == 0,
                "pooled token reuse must reset counters to 0");
    }

    // 6. Nested waitUntil during kTailActive (settled=2, rejected=0).
    {
        h.tail_events.clear();
        const auto r = h.do_get(6, "/nested-tail", true);
        require(r.status == 200 && r.body == "nested-ok", "nested-tail failed");
        require(h.tail_events.size() == 2 && h.tail_events[1].settled_count == 2 &&
                    h.tail_events[1].rejected_count == 0,
                "nested waitUntil must complete with settled=2");
    }

    // 7. Tail timeout actively cancels orphan timer without poisoning worker!
    {
        h.tail_events.clear();
        const auto r = h.do_get(7, "/tail-timeout-orphan", true);
        require(r.status == 200 && r.body == "will-timeout", "tail-timeout-orphan HTTP failed");
        require(h.tail_events.size() == 2 &&
                    h.tail_events[1].event_kind == WORKERLET_TAIL_EVENT_TIMED_OUT &&
                    h.tail_events[1].active_tails_total == 0,
                "tail-timeout-orphan must emit kTailTimedOut");
    }

    // 8. CPU-spinning tail settles via 4-step hard unwind as kTailTimedOut without poisoning!
    {
        h.tail_events.clear();
        const auto r = h.do_get(8, "/tail-cpu-spin", true);
        require(r.status == 200 && r.body == "will-spin", "tail-cpu-spin HTTP failed");
        require(h.tail_events.size() == 2 &&
                    h.tail_events[1].event_kind == WORKERLET_TAIL_EVENT_TIMED_OUT &&
                    h.tail_events[1].active_tails_total == 0,
                "tail-cpu-spin must hard-unwind as kTailTimedOut");
    }

    // 9. Ordinary handler exception + pending waitUntil -> Entered -> kError -> Completed.
    {
        h.tail_events.clear();
        const auto r = h.do_get(9, "/throw-with-tail", true);
        require(r.is_error && r.error_flags == 0, "throw-with-tail must emit ordinary kError");
        require(h.tail_events.size() == 2 &&
                    h.tail_events[0].event_kind == WORKERLET_TAIL_EVENT_ENTERED &&
                    h.tail_events[1].event_kind == WORKERLET_TAIL_EVENT_COMPLETED &&
                    h.tail_events[1].settled_count == 1,
                "ordinary uncaught exception must still admit tail");
    }

    // 10. Pre-publish kCancel -> 0 tail frames + single kError("request canceled").
    {
        h.tail_events.clear();
        require(workerlet_worker_begin_bodyless_request(h.worker, 10, "GET",
                                                        "http://example.local/slow-cancel", nullptr,
                                                        0) == WORKERLET_OK,
                "begin slow-cancel");
        require(workerlet_worker_flush(h.worker) == WORKERLET_OK, "flush slow-cancel");
        workerlet_pollfd dummy = {};
        dummy.fd = workerlet_worker_fd(h.worker);
        dummy.events = POLLIN;
        workerlet::win32::workerlet_poll(&dummy, 1, 40);
        require(workerlet_worker_cancel(h.worker, 10) == WORKERLET_OK, "cancel req 10");
        bool saw_error = false;
        while (!saw_error) {
            workerlet_event ev = h.next_event_timeout(5000, "wait cancel error");
            if (ev.request_id == 10 && ev.type == WORKERLET_EVENT_ERROR) {
                saw_error = true;
            }
        }
        require(h.tail_events.empty(), "pre-publish kCancel must emit 0 tail frames");
    }

    // 11. Zero-tail fast path confirms worker stayed unpoisoned, orphan timers=0, tailCounter=1111.
    {
        h.tail_events.clear();
        const auto r = h.do_get(11, "/zero-tail", false);
        require(r.status == 200 && r.body == "zero-tail:1111:orphan=0",
                "zero-tail verification failed: " + r.body);
        require(h.tail_events.empty(), "zero-tail must emit 0 tail frames");
    }

    // 12. tailTimeout == 0 suppresses tail admission (0 tail frames) and stays healthy.
    {
        WorkerHarness h0;
        spawn_mw_worker(worker_path, /*tail_timeout_ms=*/0, /*max_active_tails=*/16, 65536, 5000,
                        bundle, {}, &h0);
        const auto r1 = h0.do_get(1, "/two-wave", false);
        require(r1.status == 200 && r1.body == "two-wave-ok", "tailTimeout=0 HTTP must succeed");
        require(h0.tail_events.empty(), "tailTimeout=0 must emit 0 tail frames");
        const auto r2 = h0.do_get(2, "/zero-tail", false);
        require(r2.status == 200, "tailTimeout=0 worker must remain healthy");
    }
}

// Gate 2: [G-MW-Segmented101AndError]
void test_segmented_101_and_error_truncation(const char* worker_path) {
    const std::string bundle = R"JS(
let releaseTail = null;
export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/big-error') {
      ctx.waitUntil(new Promise((r) => setTimeout(r, 25)));
      throw new Error('E'.repeat(5000));
    }
    if (url.pathname === '/big-101') {
      const pair = new WebSocketPair();
      const [client, server] = Object.values(pair);
      server.accept();
      ctx.waitUntil(new Promise((r) => {
        releaseTail = r;
        setTimeout(r, 120);
      }));
      // Build exact ~4078 B 101 frame (58 B overhead with "Switching Protocols" + 4020 B)
      // so S satisfies 4056 < S <= 4096 < 40 + S!
      const headers = new Headers();
      headers.set('x-pad', 'A'.repeat(4020));
      return new Response(null, { status: 101, headers, webSocket: client });
    }
    if (url.pathname === '/sibling-tail') {
      ctx.waitUntil(new Promise((r) => setTimeout(r, 40)));
      return new Response('sibling-ok');
    }
    return new Response('ok');
  }
};
)JS";

    WorkerHarness h;
    // Exact 4096 B queue and max_active_tails = 1!
    spawn_mw_worker(worker_path, /*tail_timeout_ms=*/2000, /*max_active_tails=*/1,
                    /*max_queued_bytes=*/4096, 5000, bundle, {}, &h);

    // 1. 4,032 B kError truncation with tail admission on a 4,096 B queue.
    {
        h.tail_events.clear();
        const auto r = h.do_get(1, "/big-error", true);
        require(r.is_error && r.error_text.size() <= 4032,
                "big-error must truncate payload <= 4032 B, got " +
                    std::to_string(r.error_text.size()));
        require(r.sequence.size() == 3 && r.sequence[0] == "TAIL_ENTERED" &&
                    r.sequence[1] == "ERROR" && r.sequence[2] == "TAIL_COMPLETED",
                "big-error must emit Entered -> truncated kError -> Completed");
    }

    // 2. Large-header 101 two-step segmented commit + sibling rejected on last 1/1 slot.
    {
        h.tail_events.clear();
        require(workerlet_worker_upgrade_begin(h.worker, 2, 1, 65536) == WORKERLET_OK,
                "upgrade_begin big-101");
        require(workerlet_worker_begin_bodyless_request(
                    h.worker, 2, "GET", "http://example.local/big-101", nullptr, 0) == WORKERLET_OK,
                "begin big-101");
        bool saw_entered = false;
        bool saw_101 = false;
        while (!saw_101) {
            workerlet_event ev = h.next_event_timeout(5000, "big-101 step 1+2");
            if (ev.request_id == 2 && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.status == WORKERLET_TAIL_EVENT_ENTERED) {
                require(!saw_101, "TAIL_ENTERED must precede 101");
                saw_entered = true;
            } else if (ev.request_id == 2 && ev.type == WORKERLET_EVENT_RESPONSE_HEAD &&
                       ev.status == 101) {
                require(saw_entered, "101 must follow TAIL_ENTERED");
                saw_101 = true;
            }
        }
        // While slot 1/1 is occupied by req 2's tail, send sibling req 3 -> declined cleanly (0
        // tail frames for req 3) while HTTP 200 succeeds!
        const auto sib = h.do_get(3, "/sibling-tail", false);
        require(sib.status == 200 && sib.body == "sibling-ok", "sibling HTTP must succeed");
        for (const auto& te : h.tail_events) {
            require(te.request_id != 3,
                    "sibling competing for saturated 1/1 tail slot must emit 0 tail frames");
        }
        // Wait for req 2's tail to complete.
        bool saw_completed = false;
        for (const auto& te : h.tail_events) {
            if (te.request_id == 2 && te.event_kind == WORKERLET_TAIL_EVENT_COMPLETED) {
                saw_completed = true;
            }
        }
        while (!saw_completed) {
            workerlet_event ev = h.next_event_timeout(5000, "big-101 tail completed");
            if (ev.request_id == 2 && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.status == WORKERLET_TAIL_EVENT_COMPLETED) {
                saw_completed = true;
            }
        }
        // Close channel 1 cleanly.
        require(workerlet_worker_channel_cancel(h.worker, 1, WORKERLET_CANCEL_REASON_LOCAL) ==
                    WORKERLET_OK,
                "close ch 1");
        bool saw_ack = false;
        while (!saw_ack) {
            workerlet_event ev = h.next_event_timeout(5000, "ch 1 ack");
            if (ev.type == WORKERLET_EVENT_CHANNEL_ACK) {
                saw_ack = true;
            }
        }
    }
}

// Gate 3: [G-MW-UpgradeOwnerSplitAndCancel] (first root request generation_T == 0 vs
// conn_origin_token generation_C == 1, with concurrent Binding RPCs + RpcTarget handles + timers!)
void test_upgrade_owner_split_first_request_gen_zero(const char* worker_path) {
    const std::string binding_src = R"JS(
class PingHandle extends RpcTarget {
  constructor(tag) {
    super();
    this.tag = tag;
  }
  ping(delayMs) {
    return new Promise((resolve) => setTimeout(() => resolve('handle:' + this.tag), delayMs));
  }
}

export default function() {
  return {
    slow(input) {
      return new Promise((resolve) => {
        setTimeout(() => resolve('rpc:' + input.tag), input.delayMs);
      });
    },
    slowStream(input) {
      let tid = null;
      let canceled = false;
      return new ReadableStream({
        start(controller) {
          tid = setTimeout(() => {
            if (canceled) return;
            controller.enqueue(new TextEncoder().encode('stream:' + input.tag));
            controller.close();
          }, input.delayMs);
        },
        cancel() {
          canceled = true;
          if (tid !== null) {
            clearTimeout(tid);
            tid = null;
          }
        }
      });
    },
    makeHandle(tag) {
      return new PingHandle(tag);
    }
  };
}
)JS";

    const std::string bundle = R"JS(
let tailDoneCount = 0;
let connDoneCount = 0;
let tailTimerFired = 0;
let connTimerFired = 0;

async function readStreamText(stream) {
  const reader = stream.getReader();
  const chunks = [];
  for (;;) {
    const { value, done } = await reader.read();
    if (done) break;
    chunks.push(new TextDecoder().decode(value));
  }
  return chunks.join('');
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/ws-split') {
      const mode = url.searchParams.get('mode');
      const pair = new WebSocketPair();
      const [client, server] = Object.values(pair);
      server.accept();

      // Connection side (generation_C == 1): runs in WebSocket message handler.
      server.addEventListener('message', async (ev) => {
        try {
          const delay = mode === 'tail-times-out' ? 180 : 400;
          const h = await env.rpc.makeHandle('conn');
          const st = await env.rpc.slowStream({ tag: 'conn', delayMs: delay });
          const tPromise = new Promise((r) => setTimeout(() => { connTimerFired += 1; r(); }, delay));
          const rpcRes = await env.rpc.slow({ tag: 'conn', delayMs: delay });
          const stRes = await readStreamText(st);
          const hRes = await h.ping(10);
          await tPromise;
          connDoneCount += 1;
          server.send(ev.data + '|' + rpcRes + '|' + stRes + '|' + hRes);
        } catch (err) {
          console.log('CONN_ERR:' + String(err));
        }
      });

      // Tail side (generation_T == 0 on fresh Worker's first root request!):
      if (mode === 'tail-times-out') {
        ctx.waitUntil((async () => {
          const h = await env.rpc.makeHandle('tail');
          const st = await env.rpc.slowStream({ tag: 'tail', delayMs: 400 });
          setTimeout(() => { tailTimerFired += 1; }, 400);
          await env.rpc.slow({ tag: 'tail', delayMs: 400 });
          await readStreamText(st);
          await h.ping(10);
          tailDoneCount += 1;
        })());
      } else {
        ctx.waitUntil((async () => {
          const h = await env.rpc.makeHandle('tail');
          const st = await env.rpc.slowStream({ tag: 'tail', delayMs: 180 });
          const tPromise = new Promise((r) => setTimeout(() => { tailTimerFired += 1; r(); }, 180));
          const r1 = await env.rpc.slow({ tag: 'tail', delayMs: 180 });
          const rSt = await readStreamText(st);
          const r2 = await h.ping(10);
          await tPromise;
          if (r1 === 'rpc:tail' && rSt === 'stream:tail' && r2 === 'handle:tail') {
            tailDoneCount += 1;
          }
        })());
      }

      return new Response(null, { status: 101, webSocket: client });
    }
    return new Response(JSON.stringify({
      tailDoneCount, connDoneCount, tailTimerFired, connTimerFired
    }));
  }
};
)JS";

    // Subcase A: Fresh Worker's FIRST root request (generation_T == 0, generation_C == 1).
    // Tail times out at 100ms -> cancels ONLY generation_T == 0; connection (generation_C == 1)
    // completes its Binding RPC, RpcTarget handle, and timer!
    {
        WorkerHarness h;
        spawn_mw_worker(worker_path, /*tail_timeout_ms=*/100, /*max_active_tails=*/16, 65536, 5000,
                        bundle, {{"rpc", binding_src}}, &h);
        require(workerlet_worker_upgrade_begin(h.worker, 1, 1, 65536) == WORKERLET_OK,
                "upgrade req 1");
        require(workerlet_worker_begin_bodyless_request(
                    h.worker, 1, "GET", "http://example.local/ws-split?mode=tail-times-out",
                    nullptr, 0) == WORKERLET_OK,
                "begin ws-split A");

        bool saw_101 = false;
        while (!saw_101) {
            workerlet_event ev = h.next_event_timeout(5000, "split A 101");
            if (ev.request_id == 1 && ev.type == WORKERLET_EVENT_RESPONSE_HEAD &&
                ev.status == 101) {
                saw_101 = true;
            }
        }
        // Trigger connection message handler (Binding RPC + RpcTarget handle + timer on gen 1).
        const std::string ping = "hello";
        require(workerlet_worker_channel_send(h.worker, 1,
                                              reinterpret_cast<const uint8_t*>(ping.data()),
                                              ping.size(), 7) == WORKERLET_OK,
                "send ws msg A");

        bool saw_tail_timeout = false;
        std::string ws_reply;
        while (!saw_tail_timeout || ws_reply.empty()) {
            workerlet_event ev = h.next_event_timeout(
                2000, ("split A wait both (tail=" + std::to_string(saw_tail_timeout) +
                       " reply=" + ws_reply + " logs=" + std::to_string(h.logs.size()) +
                       (h.logs.empty() ? "" : (" last=" + h.logs.back())) + ")")
                          .c_str());
            if (ev.type == WORKERLET_EVENT_ERROR || ev.type == WORKERLET_EVENT_EXIT) {
                std::string detail(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
                fail("split A unexpected worker error/exit (type=" + std::to_string(ev.type) +
                     " req=" + std::to_string(ev.request_id) + "): " + detail);
            }
            if (ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE && ev.request_id == 1 &&
                ev.status == WORKERLET_TAIL_EVENT_TIMED_OUT) {
                saw_tail_timeout = true;
            } else if (ev.type == WORKERLET_EVENT_CHANNEL_DATA) {
                workerlet_channel_event ch_ev = {};
                workerlet_channel_event_init(&ch_ev);
                require(workerlet_channel_event_decode(&ev, &ch_ev, sizeof(ch_ev)) == WORKERLET_OK,
                        "decode ws reply A");
                ws_reply.assign(reinterpret_cast<const char*>(ch_ev.message.data),
                                ch_ev.message.size);
            }
        }
        require(ws_reply == "hello|rpc:conn|stream:conn|handle:conn",
                "split A ws reply mismatch: " + ws_reply);

        // Close connection and inspect counters: tail must be 0, conn must be 1!
        require(workerlet_worker_channel_cancel(h.worker, 1, WORKERLET_CANCEL_REASON_LOCAL) ==
                    WORKERLET_OK,
                "close ch 1 A");
        bool saw_ack = false;
        while (!saw_ack) {
            workerlet_event ev = h.next_event_timeout(5000, "ack A");
            if (ev.type == WORKERLET_EVENT_CHANNEL_ACK) {
                saw_ack = true;
            }
        }
        const auto st = h.do_get(2, "/status", false);
        require(
            st.status == 200 &&
                st.body ==
                    "{\"tailDoneCount\":0,\"connDoneCount\":1,\"tailTimerFired\":0,\"connTimerFired\":1}",
            "split A counters mismatch: " + st.body);
    }

    // Subcase B: Fresh Worker's FIRST root request (generation_T == 0, generation_C == 1).
    // Connection closes at 40ms -> cancels ONLY generation_C == 1; tail (generation_T == 0)
    // completes its Binding RPC, RpcTarget handle, and timer and emits kTailCompleted!
    {
        WorkerHarness h;
        spawn_mw_worker(worker_path, /*tail_timeout_ms=*/2000, /*max_active_tails=*/16, 65536, 5000,
                        bundle, {{"rpc", binding_src}}, &h);
        require(workerlet_worker_upgrade_begin(h.worker, 1, 1, 65536) == WORKERLET_OK,
                "upgrade req 1 B");
        require(workerlet_worker_begin_bodyless_request(
                    h.worker, 1, "GET", "http://example.local/ws-split?mode=conn-closes", nullptr,
                    0) == WORKERLET_OK,
                "begin ws-split B");
        bool saw_101 = false;
        while (!saw_101) {
            workerlet_event ev = h.next_event_timeout(5000, "split B 101");
            if (ev.request_id == 1 && ev.type == WORKERLET_EVENT_RESPONSE_HEAD &&
                ev.status == 101) {
                saw_101 = true;
            }
        }
        const std::string ping = "hello";
        require(workerlet_worker_channel_send(h.worker, 1,
                                              reinterpret_cast<const uint8_t*>(ping.data()),
                                              ping.size(), 7) == WORKERLET_OK,
                "send ws msg B");
        require(workerlet_worker_flush(h.worker) == WORKERLET_OK, "flush msg B");
        workerlet_pollfd pfd = {};
        pfd.fd = workerlet_worker_fd(h.worker);
        pfd.events = POLLIN;
        workerlet::win32::workerlet_poll(&pfd, 1, 40);

        // Close connection early -> cancels only generation_C == 1!
        require(workerlet_worker_channel_cancel(h.worker, 1, WORKERLET_CANCEL_REASON_LOCAL) ==
                    WORKERLET_OK,
                "close ch 1 B");
        bool saw_ack = false;
        bool saw_tail_completed = false;
        while (!saw_ack || !saw_tail_completed) {
            workerlet_event ev = h.next_event_timeout(5000, "split B wait ack + tail");
            if (ev.type == WORKERLET_EVENT_CHANNEL_ACK) {
                saw_ack = true;
            } else if (ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE && ev.request_id == 1 &&
                       ev.status == WORKERLET_TAIL_EVENT_COMPLETED) {
                saw_tail_completed = true;
            }
        }
        const auto st = h.do_get(2, "/status", false);
        require(
            st.status == 200 &&
                st.body ==
                    "{\"tailDoneCount\":1,\"connDoneCount\":0,\"tailTimerFired\":1,\"connTimerFired\":0}",
            "split B counters mismatch: " + st.body);
    }

    // Subcase C: tailTimeout == 0 with 101 + waitUntil -> 0 tail frames, gen 0 cleaned,
    // connection (gen 1) still works cleanly!
    {
        WorkerHarness h;
        spawn_mw_worker(worker_path, /*tail_timeout_ms=*/0, /*max_active_tails=*/16, 65536, 5000,
                        bundle, {{"rpc", binding_src}}, &h);
        require(workerlet_worker_upgrade_begin(h.worker, 1, 1, 65536) == WORKERLET_OK,
                "upgrade req 1 C");
        require(workerlet_worker_begin_bodyless_request(
                    h.worker, 1, "GET", "http://example.local/ws-split?mode=tail-times-out",
                    nullptr, 0) == WORKERLET_OK,
                "begin ws-split C");
        bool saw_101 = false;
        while (!saw_101) {
            workerlet_event ev = h.next_event_timeout(5000, "split C 101");
            if (ev.request_id == 1 && ev.type == WORKERLET_EVENT_RESPONSE_HEAD &&
                ev.status == 101) {
                saw_101 = true;
            }
        }
        require(h.tail_events.empty(), "tailTimeout=0 101 must emit 0 tail frames");
        const std::string ping = "still-alive";
        require(workerlet_worker_channel_send(h.worker, 1,
                                              reinterpret_cast<const uint8_t*>(ping.data()),
                                              ping.size(), 7) == WORKERLET_OK,
                "send ws msg C");
        std::string ws_reply;
        while (ws_reply.empty()) {
            workerlet_event ev = h.next_event_timeout(5000, "split C reply");
            if (ev.type == WORKERLET_EVENT_CHANNEL_DATA) {
                workerlet_channel_event ch_ev = {};
                workerlet_channel_event_init(&ch_ev);
                require(workerlet_channel_event_decode(&ev, &ch_ev, sizeof(ch_ev)) == WORKERLET_OK,
                        "decode ws reply C");
                ws_reply.assign(reinterpret_cast<const char*>(ch_ev.message.data),
                                ch_ev.message.size);
            }
        }
        require(ws_reply == "still-alive|rpc:conn|stream:conn|handle:conn",
                "split C connection must stay alive when tailTimeout=0: " + ws_reply);
        require(workerlet_worker_channel_cancel(h.worker, 1, WORKERLET_CANCEL_REASON_LOCAL) ==
                    WORKERLET_OK,
                "close ch 1 C");
        bool saw_ack = false;
        while (!saw_ack) {
            workerlet_event ev = h.next_event_timeout(5000, "ack C");
            if (ev.type == WORKERLET_EVENT_CHANNEL_ACK) {
                saw_ack = true;
            }
        }
        const auto st = h.do_get(2, "/status", false);
        require(
            st.status == 200 &&
                st.body ==
                    "{\"tailDoneCount\":0,\"connDoneCount\":1,\"tailTimerFired\":0,\"connTimerFired\":1}",
            "split C counters mismatch: " + st.body);
    }
}

} // namespace

int main(int argc, char** argv) {
    require(argc > 1 && argv[1][0] != '\0', "worker path argument required");
    test_wait_until_lifetime_and_backpressure(argv[1]);
    test_segmented_101_and_error_truncation(argv[1]);
    test_upgrade_owner_split_first_request_gen_zero(argv[1]);
    std::printf("PASS: module_worker_tail_lifecycle\n");
    return 0;
}
