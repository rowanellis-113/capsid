// Long-running open-stream memory measurement & regression harness (v0.4.3 §5).
//
// Measures QuickJS live heap (memory_used_size, object_count, malloc_size) and
// Linux /proc/<pid>/smaps_rollup (PSS, Private_Dirty, RSS) across gated
// checkpoints WHILE a response stream is deliberately held open (e.g. 0, 20k,
// 40k, 60k, 80k-open) and separately AFTER EOF and same-worker recovery.
//
// Supports:
//   --worker <path>
//   --mode <direct|pipeThrough-1|pipeThrough-4|pipeTo|manual-4|retain-control|all-smoke>
//   --scenario <stream|backpressure|cancel|abort-pipeto>
//   --chunks <N>          (default: 4000; pass 80000 for full §5 run)
//   --chunk-bytes <N>     (default: 64)
//   --hwm <N>             (default: 4)
//   --repeats <N>         (default: 1)
//   --open-allowance <B>  (optional max open excursion in bytes vs 25% checkpoint)
//   --idle-allowance <B>  (optional max settled excursion in bytes vs idle baseline)

#include "workerlet/runtime.h"
#include "common/win32_compat.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require_ok(workerlet_result res, const char* op) {
    if (res != WORKERLET_OK) {
        fail(std::string(op) + ": " + workerlet_result_string(res));
    }
}

uint64_t fnv1a_update(uint64_t hash, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex_u64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

struct ProcMem {
    bool available = false;
    uint64_t pss_kib = 0;
    uint64_t private_dirty_kib = 0;
    uint64_t rss_kib = 0;
};

ProcMem read_proc_mem(int64_t pid) {
    ProcMem out;
#if defined(__linux__)
    if (pid <= 0) {
        return out;
    }
    std::ifstream in("/proc/" + std::to_string(pid) + "/smaps_rollup");
    if (!in) {
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        uint64_t val = 0;
        if (std::sscanf(line.c_str(), "Pss: %llu kB",
                        reinterpret_cast<unsigned long long*>(&val)) == 1) {
            out.pss_kib = val;
            out.available = true;
        } else if (std::sscanf(line.c_str(), "Private_Dirty: %llu kB",
                               reinterpret_cast<unsigned long long*>(&val)) == 1) {
            out.private_dirty_kib = val;
        } else if (std::sscanf(line.c_str(), "Rss: %llu kB",
                               reinterpret_cast<unsigned long long*>(&val)) == 1) {
            out.rss_kib = val;
        }
    }
#else
    (void)pid;
#endif
    return out;
}

struct CheckpointSample {
    std::string label;
    uint64_t delivered_chunks = 0;
    uint64_t delivered_bytes = 0;
    int64_t worker_pid = 0;
    workerlet_memory_metrics qjs{};
    ProcMem proc{};
};

std::string build_worker_bundle(uint32_t chunk_bytes, uint32_t hwm) {
    std::ostringstream js;
    js << "const CHUNK_BYTES = " << chunk_bytes << ";\n"
       << "const HWM = " << hwm << ";\n"
       << "const enc = new TextEncoder();\n"
       << "const pad = 'x'.repeat(Math.max(0, CHUNK_BYTES - 10));\n"
       << "let activeGate = null;\n"
       << "let retained = null;\n"
       << "let lastStats = { sent: 0, cancelled: false, cancelReason: null, aborted: false, "
          "abortReason: null, closed: false, pipeSettled: false, pipeError: null, "
          "srcLocked: false, dstLocked: false };\n"
       << "\n"
       << "function makeChunk(seq) {\n"
       << "  const s = String(seq).padStart(9, '0') + ':' + pad;\n"
       << "  const b = enc.encode(s);\n"
       << "  return b.byteLength === CHUNK_BYTES ? b : b.subarray(0, CHUNK_BYTES);\n"
       << "}\n"
       << "\n"
       << "function createGate() {\n"
       << "  let limit = 0;\n"
       << "  let eofAllowed = false;\n"
       << "  let waiter = null;\n"
       << "  return {\n"
       << "    allow(n) {\n"
       << "      if (n > limit) limit = n;\n"
       << "      if (waiter) { const w = waiter; waiter = null; w(); }\n"
       << "    },\n"
       << "    releaseEof() {\n"
       << "      eofAllowed = true;\n"
       << "      if (waiter) { const w = waiter; waiter = null; w(); }\n"
       << "    },\n"
       << "    canSend(seq) { return seq < limit; },\n"
       << "    isEofAllowed() { return eofAllowed; },\n"
       << "    wait() {\n"
       << "      return new Promise((resolve) => { waiter = resolve; });\n"
       << "    },\n"
       << "  };\n"
       << "}\n"
       << "\n"
       << "function createProducer(gate, total, retainMode) {\n"
       << "  let seq = 0;\n"
       << "  if (retainMode) retained = [];\n"
       << "  else retained = null;\n"
       << "  lastStats = { sent: 0, cancelled: false, cancelReason: null, aborted: false, "
          "abortReason: null, closed: false, pipeSettled: false, pipeError: null, "
          "srcLocked: false, dstLocked: false };\n"
       << "  return new ReadableStream({\n"
       << "    async pull(controller) {\n"
       << "      while (true) {\n"
       << "        if (seq < total) {\n"
       << "          if (!gate.canSend(seq)) {\n"
       << "            await gate.wait();\n"
       << "            continue;\n"
       << "          }\n"
       << "          const chunk = makeChunk(seq);\n"
       << "          if (retainMode && retained !== null) {\n"
       << "            retained.push({ seq, tag: 'retain-' + seq, copy: new Uint8Array(chunk) "
          "});\n"
       << "          }\n"
       << "          seq += 1;\n"
       << "          lastStats.sent = seq;\n"
       << "          controller.enqueue(chunk);\n"
       << "          return;\n"
       << "        }\n"
       << "        if (!gate.isEofAllowed()) {\n"
       << "          await gate.wait();\n"
       << "          continue;\n"
       << "        }\n"
       << "        if (retainMode) retained = null;\n"
       << "        lastStats.closed = true;\n"
       << "        controller.close();\n"
       << "        return;\n"
       << "      }\n"
       << "    },\n"
       << "    cancel(reason) {\n"
       << "      if (retainMode) retained = null;\n"
       << "      lastStats.cancelled = true;\n"
       << "      lastStats.cancelReason = reason === undefined ? null : String(reason);\n"
       << "    },\n"
       << "  }, { highWaterMark: HWM });\n"
       << "}\n"
       << "\n"
       << "function makeIdentityTransform() {\n"
       << "  return new TransformStream({\n"
       << "    transform(chunk, controller) { controller.enqueue(chunk); },\n"
       << "  }, { highWaterMark: HWM }, { highWaterMark: HWM });\n"
       << "}\n"
       << "\n"
       << "function manualStage(upstream) {\n"
       << "  const reader = upstream.getReader();\n"
       << "  return new ReadableStream({\n"
       << "    async pull(controller) {\n"
       << "      const { done, value } = await reader.read();\n"
       << "      if (done) {\n"
       << "        reader.releaseLock();\n"
       << "        controller.close();\n"
       << "        return;\n"
       << "      }\n"
       << "      controller.enqueue(value);\n"
       << "    },\n"
       << "    async cancel(reason) {\n"
       << "      try { await reader.cancel(reason); } finally { reader.releaseLock(); }\n"
       << "    },\n"
       << "  }, { highWaterMark: HWM });\n"
       << "}\n"
       << "\n"
       << "function pipeToStage(upstream) {\n"
       << "  let outCtrl = null;\n"
       << "  let waitPull = null;\n"
       << "  const writable = new WritableStream({\n"
       << "    async write(chunk) {\n"
       << "      while (outCtrl.desiredSize !== null && outCtrl.desiredSize <= 0) {\n"
       << "        await new Promise((resolve) => { waitPull = resolve; });\n"
       << "      }\n"
       << "      outCtrl.enqueue(chunk);\n"
       << "    },\n"
       << "    close() { outCtrl.close(); },\n"
       << "    abort(reason) { outCtrl.error(reason); },\n"
       << "  }, { highWaterMark: HWM });\n"
       << "  const ac = new AbortController();\n"
       << "  const out = new ReadableStream({\n"
       << "    start(controller) {\n"
       << "      outCtrl = controller;\n"
       << "      upstream.pipeTo(writable, { signal: ac.signal }).catch(() => {});\n"
       << "    },\n"
       << "    pull() {\n"
       << "      if (waitPull) { const w = waitPull; waitPull = null; w(); }\n"
       << "    },\n"
       << "    cancel(reason) {\n"
       << "      ac.abort(reason);\n"
       << "      if (waitPull) { const w = waitPull; waitPull = null; w(); }\n"
       << "    },\n"
       << "  }, { highWaterMark: HWM });\n"
       << "  return out;\n"
       << "}\n"
       << "\n"
       << "export default {\n"
       << "  async fetch(request) {\n"
       << "    const u = new URL(request.url);\n"
       << "    if (u.pathname === '/ping') {\n"
       << "      return Response.json({ ok: true, stats: lastStats });\n"
       << "    }\n"
       << "    if (u.pathname === '/stats') {\n"
       << "      return Response.json(lastStats);\n"
       << "    }\n"
       << "    if (u.pathname === '/gate') {\n"
       << "      if (!activeGate) return new Response('no active gate', { status: 409 });\n"
       << "      const allow = u.searchParams.get('allow');\n"
       << "      if (allow !== null) activeGate.allow(Number(allow));\n"
       << "      if (u.searchParams.get('eof') === '1') activeGate.releaseEof();\n"
       << "      return Response.json({ ok: true, sent: lastStats.sent });\n"
       << "    }\n"
       << "    if (u.pathname === '/abort-pipeto') {\n"
       << "      const gate = createGate();\n"
       << "      gate.allow(100000);\n"
       << "      const src = createProducer(gate, 100000, false);\n"
       << "      const ac = new AbortController();\n"
       << "      let written = 0;\n"
       << "      const dst = new WritableStream({\n"
       << "        async write(chunk) {\n"
       << "          written += 1;\n"
       << "          if (written === 16) {\n"
       << "            ac.abort('abort-pipe-reason');\n"
       << "          }\n"
       << "          await new Promise((r) => setTimeout(r, 1));\n"
       << "        },\n"
       << "        abort(reason) {\n"
       << "          lastStats.aborted = true;\n"
       << "          lastStats.abortReason = String(reason);\n"
       << "        },\n"
       << "      }, { highWaterMark: HWM });\n"
       << "      try {\n"
       << "        await src.pipeTo(dst, { signal: ac.signal });\n"
       << "        lastStats.pipeSettled = true;\n"
       << "      } catch (e) {\n"
       << "        lastStats.pipeSettled = true;\n"
       << "        lastStats.pipeError = String(e);\n"
       << "      }\n"
       << "      lastStats.srcLocked = src.locked;\n"
       << "      lastStats.dstLocked = dst.locked;\n"
       << "      return Response.json(lastStats);\n"
       << "    }\n"
       << "    if (u.pathname === '/stream') {\n"
       << "      const mode = u.searchParams.get('mode') || 'direct';\n"
       << "      const total = Number(u.searchParams.get('total') || '4000');\n"
       << "      const preAllow = Number(u.searchParams.get('allow') || '0');\n"
       << "      const autoEof = u.searchParams.get('autoeof') === '1';\n"
       << "      const gate = createGate();\n"
       << "      activeGate = gate;\n"
       << "      if (preAllow > 0) gate.allow(preAllow);\n"
       << "      if (autoEof) gate.releaseEof();\n"
       << "      let stream = createProducer(gate, total, mode === 'retain-control');\n"
       << "      if (mode === 'pipeThrough-1') {\n"
       << "        stream = stream.pipeThrough(makeIdentityTransform());\n"
       << "      } else if (mode === 'pipeThrough-4') {\n"
       << "        for (let i = 0; i < 4; i++) stream = stream.pipeThrough(makeIdentityTransform());\n"
       << "      } else if (mode === 'pipeTo') {\n"
       << "        stream = pipeToStage(stream);\n"
       << "      } else if (mode === 'manual-4') {\n"
       << "        for (let i = 0; i < 4; i++) stream = manualStage(stream);\n"
       << "      }\n"
       << "      return new Response(stream, { headers: { 'content-type': 'application/octet-stream' "
          "} });\n"
       << "    }\n"
       << "    return new Response('not found', { status: 404 });\n"
       << "  },\n"
       << "};\n";
    return js.str();
}

struct WorkerDriver {
    workerlet_worker* worker = nullptr;
    uint64_t next_req_id = 1;

    ~WorkerDriver() {
        if (worker != nullptr) {
            workerlet_worker_destroy(worker);
            worker = nullptr;
        }
    }

    void spawn(const std::string& worker_path, const std::string& bundle) {
        workerlet_worker_config cfg{};
        workerlet_worker_config_init(&cfg);
        cfg.worker_path = worker_path.c_str();
        cfg.request_timeout_ms = 600000;
        cfg.initial_stream_window = 65536;
        cfg.max_inflight_requests = 16;
        cfg.strict_sandbox = 0;
        require_ok(workerlet_worker_spawn_ex(&cfg, nullptr, &worker), "spawn worker");
        require_ok(workerlet_worker_load_bundle_named(
                       worker, reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size(),
                       "long-stream-bundle.mjs"),
                   "load bundle");

        const auto deadline = Clock::now() + std::chrono::seconds(20);
        for (;;) {
            const workerlet_result fl = workerlet_worker_flush(worker);
            if (fl != WORKERLET_OK && fl != WORKERLET_WOULD_BLOCK) {
                fail(std::string("flush before READY: ") + workerlet_result_string(fl));
            }
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_READY) {
                    return;
                }
                if (ev.type == WORKERLET_EVENT_ERROR || ev.type == WORKERLET_EVENT_EXIT) {
                    std::string detail;
                    if (ev.payload.data && ev.payload.size) {
                        detail.assign(reinterpret_cast<const char*>(ev.payload.data),
                                      ev.payload.size);
                    }
                    fail("worker failed before READY: " + detail);
                }
                continue;
            }
            if (r != WORKERLET_WOULD_BLOCK) {
                fail(std::string("event before READY: ") + workerlet_result_string(r));
            }
            if (Clock::now() >= deadline) {
                fail("timeout waiting for READY");
            }
            poll_once(fl == WORKERLET_WOULD_BLOCK, 50);
        }
    }

    void poll_once(bool want_out, int timeout_ms) {
        workerlet_pollfd pfd{};
        pfd.fd = workerlet_worker_fd(worker);
        pfd.events = POLLIN | (want_out ? POLLOUT : 0);
        workerlet::win32::workerlet_poll(&pfd, 1, timeout_ms);
    }

    struct ActiveStreamState {
        uint64_t req_id = 0;
        uint32_t chunk_bytes = 64;
        bool head_received = false;
        bool ended = false;
        uint64_t delivered_bytes = 0;
        uint64_t delivered_chunks = 0;
        uint64_t expected_seq = 0;
        uint64_t fnv1a = 14695981039346656037ULL;
        std::vector<uint8_t> partial;
        bool auto_credit = true;
        uint32_t pending_credit = 0;
    };

    void handle_stream_bytes(ActiveStreamState& st, const uint8_t* data, size_t len) {
        if (len == 0) {
            return;
        }
        st.delivered_bytes += len;
        st.fnv1a = fnv1a_update(st.fnv1a, data, len);
        st.partial.insert(st.partial.end(), data, data + len);
        size_t consumed = 0;
        while (st.partial.size() - consumed >= st.chunk_bytes) {
            const uint8_t* chunk = st.partial.data() + consumed;
            char expected_prefix[12];
            std::snprintf(expected_prefix, sizeof(expected_prefix),
                          "%09llu:", static_cast<unsigned long long>(st.expected_seq));
            if (std::memcmp(chunk, expected_prefix, 10) != 0) {
                std::string got(reinterpret_cast<const char*>(chunk), 10);
                fail("chunk sequence mismatch: expected=" + std::string(expected_prefix) +
                     " got=" + got);
            }
            ++st.expected_seq;
            ++st.delivered_chunks;
            consumed += st.chunk_bytes;
        }
        if (consumed > 0) {
            st.partial.erase(st.partial.begin(), st.partial.begin() + consumed);
        }
        if (st.auto_credit) {
            st.pending_credit += static_cast<uint32_t>(len);
            if (st.pending_credit >= 16384) {
                require_ok(
                    workerlet_worker_grant_response_credit(worker, st.req_id, st.pending_credit),
                    "grant credit");
                st.pending_credit = 0;
            }
        }
    }

    void flush_credit(ActiveStreamState& st) {
        if (st.auto_credit && st.pending_credit > 0 && !st.ended) {
            require_ok(workerlet_worker_grant_response_credit(worker, st.req_id, st.pending_credit),
                       "flush credit");
            st.pending_credit = 0;
        }
    }

    std::string control_get(const std::string& path, ActiveStreamState* active_stream) {
        const uint64_t cid = next_req_id++;
        const std::string url = "http://localhost" + path;
        require_ok(
            workerlet_worker_begin_bodyless_request(worker, cid, "GET", url.c_str(), nullptr, 0),
            "begin control request");
        std::string body;
        const auto deadline = Clock::now() + std::chrono::seconds(30);
        for (;;) {
            if (active_stream != nullptr) {
                flush_credit(*active_stream);
            }
            const workerlet_result fl = workerlet_worker_flush(worker);
            if (fl != WORKERLET_OK && fl != WORKERLET_WOULD_BLOCK) {
                fail(std::string("control flush: ") + workerlet_result_string(fl));
            }
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.request_id == cid) {
                    if (ev.type == WORKERLET_EVENT_RESPONSE_BODY && ev.payload.data &&
                        ev.payload.size) {
                        body.append(reinterpret_cast<const char*>(ev.payload.data),
                                    ev.payload.size);
                        require_ok(workerlet_worker_grant_response_credit(
                                       worker, cid, static_cast<uint32_t>(ev.payload.size)),
                                   "control credit");
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                        return body;
                    }
                } else if (active_stream != nullptr && ev.request_id == active_stream->req_id) {
                    if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                        active_stream->head_received = true;
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                        handle_stream_bytes(*active_stream, ev.payload.data, ev.payload.size);
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                        active_stream->ended = true;
                    }
                } else if (ev.type == WORKERLET_EVENT_EXIT || ev.type == WORKERLET_EVENT_ERROR) {
                    fail("worker exited during control_get(" + path + ")");
                }
                continue;
            }
            if (r != WORKERLET_WOULD_BLOCK) {
                fail(std::string("control event: ") + workerlet_result_string(r));
            }
            if (Clock::now() >= deadline) {
                fail("timeout during control_get(" + path + ")");
            }
            poll_once(fl == WORKERLET_WOULD_BLOCK, 10);
        }
    }

    CheckpointSample sample(const std::string& label, ActiveStreamState* active_stream) {
        require_ok(workerlet_worker_request_memory_metrics(worker), "request metrics");
        CheckpointSample s;
        s.label = label;
        s.worker_pid = workerlet_worker_pid(worker);
        workerlet_memory_metrics_init(&s.qjs);
        const auto deadline = Clock::now() + std::chrono::seconds(30);
        for (;;) {
            if (active_stream != nullptr) {
                flush_credit(*active_stream);
            }
            const workerlet_result fl = workerlet_worker_flush(worker);
            if (fl != WORKERLET_OK && fl != WORKERLET_WOULD_BLOCK) {
                fail(std::string("metrics flush: ") + workerlet_result_string(fl));
            }
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_MEMORY_METRICS) {
                    require_ok(workerlet_memory_metrics_decode(&ev, &s.qjs), "decode metrics");
                    s.delivered_chunks =
                        active_stream != nullptr ? active_stream->delivered_chunks : 0;
                    s.delivered_bytes =
                        active_stream != nullptr ? active_stream->delivered_bytes : 0;
                    s.proc = read_proc_mem(s.worker_pid);
                    return s;
                }
                if (active_stream != nullptr && ev.request_id == active_stream->req_id) {
                    if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                        active_stream->head_received = true;
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                        handle_stream_bytes(*active_stream, ev.payload.data, ev.payload.size);
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                        active_stream->ended = true;
                    }
                } else if (ev.type == WORKERLET_EVENT_EXIT || ev.type == WORKERLET_EVENT_ERROR) {
                    fail("worker exited during sample(" + label + ")");
                }
                continue;
            }
            if (r != WORKERLET_WOULD_BLOCK) {
                fail(std::string("metrics event: ") + workerlet_result_string(r));
            }
            if (Clock::now() >= deadline) {
                fail("timeout waiting for metrics(" + label + ")");
            }
            poll_once(fl == WORKERLET_WOULD_BLOCK, 10);
        }
    }

    void pump_until(ActiveStreamState& st, uint64_t target_chunks, bool wait_eof,
                    int timeout_sec = 180) {
        const auto deadline = Clock::now() + std::chrono::seconds(timeout_sec);
        for (;;) {
            flush_credit(st);
            if (!wait_eof && st.head_received && st.delivered_chunks >= target_chunks) {
                return;
            }
            if (wait_eof && st.ended) {
                return;
            }
            const workerlet_result fl = workerlet_worker_flush(worker);
            if (fl != WORKERLET_OK && fl != WORKERLET_WOULD_BLOCK) {
                fail(std::string("stream flush: ") + workerlet_result_string(fl));
            }
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.request_id == st.req_id) {
                    if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                        st.head_received = true;
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                        handle_stream_bytes(st, ev.payload.data, ev.payload.size);
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                        st.ended = true;
                    }
                } else if (ev.type == WORKERLET_EVENT_EXIT || ev.type == WORKERLET_EVENT_ERROR) {
                    fail("worker exited unexpectedly during stream pump");
                }
                continue;
            }
            if (r != WORKERLET_WOULD_BLOCK) {
                fail(std::string("stream event: ") + workerlet_result_string(r));
            }
            if (Clock::now() >= deadline) {
                fail("timeout pumping stream (delivered=" + std::to_string(st.delivered_chunks) +
                     " target=" + std::to_string(target_chunks) +
                     " wait_eof=" + (wait_eof ? "1" : "0") + ")");
            }
            poll_once(fl == WORKERLET_WOULD_BLOCK, 5);
        }
    }
};

uint64_t expected_digest(uint64_t total_chunks, uint32_t chunk_bytes) {
    uint64_t h = 14695981039346656037ULL;
    std::string pad(chunk_bytes > 10 ? chunk_bytes - 10 : 0, 'x');
    std::string buf;
    buf.resize(chunk_bytes);
    for (uint64_t seq = 0; seq < total_chunks; ++seq) {
        char prefix[32];
        std::snprintf(prefix, sizeof(prefix), "%09llu:", static_cast<unsigned long long>(seq));
        std::memcpy(buf.data(), prefix, 10);
        if (chunk_bytes > 10) {
            std::memcpy(buf.data() + 10, pad.data(), chunk_bytes - 10);
        }
        h = fnv1a_update(h, reinterpret_cast<const uint8_t*>(buf.data()), chunk_bytes);
    }
    return h;
}

void print_sample_json(const CheckpointSample& s) {
    std::cout << "{\"label\":\"" << s.label << "\""
              << ",\"deliveredChunks\":" << s.delivered_chunks
              << ",\"deliveredBytes\":" << s.delivered_bytes << ",\"workerPid\":" << s.worker_pid
              << ",\"memoryUsedSize\":" << s.qjs.memory_used_size
              << ",\"mallocSize\":" << s.qjs.malloc_size
              << ",\"objectCount\":" << s.qjs.object_count
              << ",\"propertyCount\":" << s.qjs.property_count
              << ",\"binaryObjectCount\":" << s.qjs.binary_object_count
              << ",\"binaryObjectSize\":" << s.qjs.binary_object_size
              << ",\"procAvailable\":" << (s.proc.available ? "true" : "false")
              << ",\"pssKib\":" << s.proc.pss_kib
              << ",\"privateDirtyKib\":" << s.proc.private_dirty_kib
              << ",\"rssKib\":" << s.proc.rss_kib << "}";
}

struct StreamRunResult {
    std::string mode;
    uint32_t repeat = 0;
    int64_t pid_initial = 0;
    int64_t pid_after = 0;
    uint64_t expected_chunks = 0;
    uint64_t delivered_chunks = 0;
    std::string expected_fnv1a;
    std::string actual_fnv1a;
    bool digest_ok = false;
    bool same_pid = false;
    int64_t open_excursion_bytes = 0;
    double slope_bytes_per_chunk = 0.0;
    int64_t idle_excursion_bytes = 0;
    std::vector<CheckpointSample> samples;
};

StreamRunResult run_stream_mode(const std::string& worker_path, const std::string& bundle,
                                const std::string& mode, uint64_t total_chunks,
                                uint32_t chunk_bytes, uint32_t repeat_idx) {
    WorkerDriver drv;
    drv.spawn(worker_path, bundle);
    const int64_t initial_pid = workerlet_worker_pid(drv.worker);

    // Warm up the worker with one short stream of the same mode so shapes/ICs/buffers settle.
    {
        const uint64_t warm_n = std::min<uint64_t>(1000, total_chunks);
        WorkerDriver::ActiveStreamState wst;
        wst.req_id = drv.next_req_id++;
        wst.chunk_bytes = chunk_bytes;
        const std::string wurl = "http://localhost/stream?mode=" + mode +
                                 "&total=" + std::to_string(warm_n) +
                                 "&allow=" + std::to_string(warm_n) + "&autoeof=1";
        require_ok(workerlet_worker_begin_bodyless_request(drv.worker, wst.req_id, "GET",
                                                           wurl.c_str(), nullptr, 0),
                   "begin warm stream");
        drv.pump_until(wst, warm_n, true);
        (void)drv.control_get("/ping", nullptr);
    }

    StreamRunResult res;
    res.mode = mode;
    res.repeat = repeat_idx;
    res.pid_initial = initial_pid;
    res.expected_chunks = total_chunks;
    res.expected_fnv1a = hex_u64(expected_digest(total_chunks, chunk_bytes));

    const CheckpointSample idle_base = drv.sample("idle_baseline", nullptr);
    res.samples.push_back(idle_base);

    // Compute checkpoints: 0, 25%, 50%, 75%, 100% (open)
    std::vector<uint64_t> cps = {
        0, total_chunks / 4, total_chunks / 2, (total_chunks * 3) / 4, total_chunks,
    };

    WorkerDriver::ActiveStreamState st;
    st.req_id = drv.next_req_id++;
    st.chunk_bytes = chunk_bytes;
    const std::string surl =
        "http://localhost/stream?mode=" + mode + "&total=" + std::to_string(total_chunks);
    require_ok(workerlet_worker_begin_bodyless_request(drv.worker, st.req_id, "GET", surl.c_str(),
                                                       nullptr, 0),
               "begin measured stream");
    drv.pump_until(st, 0, false);
    res.samples.push_back(drv.sample("cp_0_open", &st));

    for (size_t i = 1; i < cps.size(); ++i) {
        const uint64_t target = cps[i];
        (void)drv.control_get("/gate?allow=" + std::to_string(target), &st);
        drv.pump_until(st, target, false);
        const std::string lbl = "cp_" + std::to_string(target) + "_open";
        res.samples.push_back(drv.sample(lbl, &st));
    }

    // Release EOF and verify settled post-EOF recovery on the SAME worker.
    (void)drv.control_get("/gate?eof=1", &st);
    drv.pump_until(st, total_chunks, true);
    if (!st.partial.empty()) {
        fail("trailing partial bytes after EOF: " + std::to_string(st.partial.size()));
    }
    const std::string ping_body = drv.control_get("/ping", nullptr);
    if (ping_body.find("\"ok\":true") == std::string::npos) {
        fail("post-EOF ping failed: " + ping_body);
    }
    const CheckpointSample settled =
        drv.sample("cp_" + std::to_string(total_chunks) + "_settled", nullptr);
    res.samples.push_back(settled);

    res.pid_after = workerlet_worker_pid(drv.worker);
    res.same_pid = (res.pid_initial == res.pid_after && res.pid_initial > 0);
    res.delivered_chunks = st.delivered_chunks;
    res.actual_fnv1a = hex_u64(st.fnv1a);
    res.digest_ok =
        (res.delivered_chunks == total_chunks && res.actual_fnv1a == res.expected_fnv1a);

    // Compare open samples (50%, 75%, 100%-open) to the 25% checkpoint of the same pipeline depth.
    // res.samples layout: [0]=idle, [1]=0_open, [2]=25%_open, [3]=50%_open, [4]=75%_open,
    // [5]=100%_open, [6]=100%_settled
    const int64_t ref_25 = static_cast<int64_t>(res.samples[2].qjs.memory_used_size);
    int64_t max_open_exc = 0;
    for (size_t i = 3; i <= 5; ++i) {
        const int64_t exc = static_cast<int64_t>(res.samples[i].qjs.memory_used_size) - ref_25;
        if (exc > max_open_exc) {
            max_open_exc = exc;
        }
    }
    res.open_excursion_bytes = max_open_exc;
    const uint64_t span_chunks = cps[4] - cps[1];
    if (span_chunks > 0) {
        const int64_t delta_end =
            static_cast<int64_t>(res.samples[5].qjs.memory_used_size) - ref_25;
        res.slope_bytes_per_chunk =
            static_cast<double>(delta_end) / static_cast<double>(span_chunks);
    }
    res.idle_excursion_bytes = static_cast<int64_t>(settled.qjs.memory_used_size) -
                               static_cast<int64_t>(idle_base.qjs.memory_used_size);

    return res;
}

void run_backpressure_scenario(const std::string& worker_path, const std::string& bundle,
                               uint32_t chunk_bytes) {
    WorkerDriver drv;
    drv.spawn(worker_path, bundle);
    const int64_t pid0 = workerlet_worker_pid(drv.worker);
    const uint64_t total = 8000;
    WorkerDriver::ActiveStreamState st;
    st.req_id = drv.next_req_id++;
    st.chunk_bytes = chunk_bytes;
    st.auto_credit = false; // Withhold credit!
    const std::string url =
        "http://localhost/stream?mode=pipeThrough-4&total=" + std::to_string(total) +
        "&allow=" + std::to_string(total) + "&autoeof=1";
    require_ok(workerlet_worker_begin_bodyless_request(drv.worker, st.req_id, "GET", url.c_str(),
                                                       nullptr, 0),
               "begin backpressure stream");

    // Wait for initial window (65536 bytes = 1024 chunks of 64B) to drain and stall.
    drv.pump_until(st, 512, false, 15);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const std::string stats_stalled = drv.control_get("/stats", &st);
    const uint64_t delivered_while_stalled = st.delivered_chunks;
    // Producer must stop well before total (8000) because credit is withheld!
    if (delivered_while_stalled >= total) {
        fail("backpressure failed: delivered all chunks without credit");
    }

    // Resume credit and verify every remaining byte & single clean EOF!
    st.auto_credit = true;
    require_ok(workerlet_worker_grant_response_credit(drv.worker, st.req_id,
                                                      static_cast<uint32_t>(st.delivered_bytes)),
               "resume credit");
    drv.pump_until(st, total, true, 30);
    const std::string expected = hex_u64(expected_digest(total, chunk_bytes));
    const std::string actual = hex_u64(st.fnv1a);
    const std::string ping = drv.control_get("/ping", nullptr);
    const int64_t pid1 = workerlet_worker_pid(drv.worker);
    if (st.delivered_chunks != total || actual != expected || pid0 != pid1 ||
        ping.find("\"ok\":true") == std::string::npos) {
        fail("backpressure resume verification failed");
    }
    std::cout << "{\"scenario\":\"backpressure\",\"ok\":true,\"pidInitial\":" << pid0
              << ",\"pidAfter\":" << pid1
              << ",\"deliveredWhileStalled\":" << delivered_while_stalled
              << ",\"statsWhileStalled\":" << stats_stalled
              << ",\"deliveredTotal\":" << st.delivered_chunks << ",\"digest\":\"" << actual
              << "\"}\n";
}

void run_cancel_scenario(const std::string& worker_path, const std::string& bundle,
                         uint32_t chunk_bytes) {
    WorkerDriver drv;
    drv.spawn(worker_path, bundle);
    const int64_t pid0 = workerlet_worker_pid(drv.worker);
    const CheckpointSample idle0 = drv.sample("idle_before", nullptr);

    const uint64_t total = 40000;
    WorkerDriver::ActiveStreamState st;
    st.req_id = drv.next_req_id++;
    st.chunk_bytes = chunk_bytes;
    const std::string url =
        "http://localhost/stream?mode=pipeThrough-4&total=" + std::to_string(total) +
        "&allow=" + std::to_string(total);
    require_ok(workerlet_worker_begin_bodyless_request(drv.worker, st.req_id, "GET", url.c_str(),
                                                       nullptr, 0),
               "begin cancel stream");
    drv.pump_until(st, 2000, false, 15);
    require_ok(workerlet_worker_cancel(drv.worker, st.req_id), "cancel active stream");
    require_ok(workerlet_worker_flush(drv.worker), "flush cancel");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const std::string ping = drv.control_get("/ping", nullptr);
    const CheckpointSample idle1 = drv.sample("idle_after_cancel", nullptr);
    const int64_t pid1 = workerlet_worker_pid(drv.worker);
    if (pid0 != pid1 || ping.find("\"ok\":true") == std::string::npos ||
        ping.find("\"cancelled\":true") == std::string::npos) {
        fail("cancel scenario failed: ping=" + ping);
    }
    std::cout << "{\"scenario\":\"cancel\",\"ok\":true,\"pidInitial\":" << pid0
              << ",\"pidAfter\":" << pid1 << ",\"idleBefore\":" << idle0.qjs.memory_used_size
              << ",\"idleAfter\":" << idle1.qjs.memory_used_size << ",\"ping\":" << ping << "}\n";
}

void run_abort_pipeto_scenario(const std::string& worker_path, const std::string& bundle) {
    WorkerDriver drv;
    drv.spawn(worker_path, bundle);
    const int64_t pid0 = workerlet_worker_pid(drv.worker);
    const std::string body = drv.control_get("/abort-pipeto", nullptr);
    const std::string ping = drv.control_get("/ping", nullptr);
    const int64_t pid1 = workerlet_worker_pid(drv.worker);
    const bool ok = pid0 == pid1 && body.find("\"cancelled\":true") != std::string::npos &&
                    body.find("\"aborted\":true") != std::string::npos &&
                    body.find("\"abortReason\":\"abort-pipe-reason\"") != std::string::npos &&
                    body.find("\"pipeSettled\":true") != std::string::npos &&
                    body.find("\"srcLocked\":false") != std::string::npos &&
                    body.find("\"dstLocked\":false") != std::string::npos &&
                    ping.find("\"ok\":true") != std::string::npos;
    if (!ok) {
        fail("abort-pipeto scenario failed: body=" + body);
    }
    std::cout << "{\"scenario\":\"abort-pipeto\",\"ok\":true,\"pidInitial\":" << pid0
              << ",\"pidAfter\":" << pid1 << ",\"result\":" << body << "}\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string worker_path;
    std::string mode = "all-smoke";
    std::string scenario = "stream";
    uint64_t chunks = 4000;
    uint32_t chunk_bytes = 64;
    uint32_t hwm = 4;
    uint32_t repeats = 1;
    int64_t open_allowance = -1;
    int64_t idle_allowance = -1;

    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const std::string v = argv[i + 1];
        if (k == "--worker") {
            worker_path = v;
        } else if (k == "--mode") {
            mode = v;
        } else if (k == "--scenario") {
            scenario = v;
        } else if (k == "--chunks") {
            chunks = std::strtoull(v.c_str(), nullptr, 10);
        } else if (k == "--chunk-bytes") {
            chunk_bytes = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (k == "--hwm") {
            hwm = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (k == "--repeats") {
            repeats = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (k == "--open-allowance") {
            open_allowance = std::strtoll(v.c_str(), nullptr, 10);
        } else if (k == "--idle-allowance") {
            idle_allowance = std::strtoll(v.c_str(), nullptr, 10);
        } else {
            fail("unknown flag: " + k);
        }
    }
    if (worker_path.empty()) {
        fail("--worker <path> is required");
    }

    const std::string bundle = build_worker_bundle(chunk_bytes, hwm);

    if (scenario == "backpressure") {
        run_backpressure_scenario(worker_path, bundle, chunk_bytes);
        return 0;
    }
    if (scenario == "cancel") {
        run_cancel_scenario(worker_path, bundle, chunk_bytes);
        return 0;
    }
    if (scenario == "abort-pipeto") {
        run_abort_pipeto_scenario(worker_path, bundle);
        return 0;
    }

    std::vector<std::string> modes;
    if (mode == "all-smoke") {
        modes = {"direct", "pipeThrough-1", "pipeThrough-4",
                 "pipeTo", "manual-4",      "retain-control"};
    } else {
        modes = {mode};
    }

    std::cout << "{\"worker\":\"" << worker_path << "\",\"chunks\":" << chunks
              << ",\"chunkBytes\":" << chunk_bytes << ",\"hwm\":" << hwm
              << ",\"openAllowanceBytes\":" << open_allowance
              << ",\"idleAllowanceBytes\":" << idle_allowance << ",\"runs\":[";

    bool first = true;
    bool gate_failed = false;
    for (const auto& m : modes) {
        for (uint32_t r = 0; r < repeats; ++r) {
            StreamRunResult res = run_stream_mode(worker_path, bundle, m, chunks, chunk_bytes, r);
            if (!res.digest_ok || !res.same_pid) {
                gate_failed = true;
            }
            bool open_within = true;
            bool idle_within = true;
            if (open_allowance >= 0) {
                open_within = res.open_excursion_bytes <= open_allowance;
            }
            if (idle_allowance >= 0) {
                idle_within = res.idle_excursion_bytes <= idle_allowance;
            }
            if (m == "retain-control" && open_allowance >= 0) {
                // Sensitivity control MUST FAIL open-stream and PASS post-EOF!
                if (open_within || !idle_within) {
                    gate_failed = true;
                }
            } else if (open_allowance >= 0 && (!open_within || !idle_within)) {
                gate_failed = true;
            }
            if (!first) {
                std::cout << ",";
            }
            first = false;
            std::cout << "{\"mode\":\"" << res.mode << "\",\"repeat\":" << res.repeat
                      << ",\"pidInitial\":" << res.pid_initial << ",\"pidAfter\":" << res.pid_after
                      << ",\"samePid\":" << (res.same_pid ? "true" : "false")
                      << ",\"deliveredChunks\":" << res.delivered_chunks
                      << ",\"digestOk\":" << (res.digest_ok ? "true" : "false") << ",\"digest\":\""
                      << res.actual_fnv1a << "\""
                      << ",\"openExcursionBytes\":" << res.open_excursion_bytes
                      << ",\"slopeBytesPerChunk\":" << std::fixed << std::setprecision(4)
                      << res.slope_bytes_per_chunk
                      << ",\"idleExcursionBytes\":" << res.idle_excursion_bytes
                      << ",\"openWithinAllowance\":" << (open_within ? "true" : "false")
                      << ",\"idleWithinAllowance\":" << (idle_within ? "true" : "false")
                      << ",\"samples\":[";
            for (size_t i = 0; i < res.samples.size(); ++i) {
                if (i > 0) {
                    std::cout << ",";
                }
                print_sample_json(res.samples[i]);
            }
            std::cout << "]}";
        }
    }
    std::cout << "]}\n";

    if (mode == "all-smoke") {
        // Also run backpressure, cancel, and abort-pipeto smoke checks!
        run_backpressure_scenario(worker_path, bundle, chunk_bytes);
        run_cancel_scenario(worker_path, bundle, chunk_bytes);
        run_abort_pipeto_scenario(worker_path, bundle);
    }

    return gate_failed ? 1 : 0;
}
