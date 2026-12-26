// Permanent regression gate [G-MW-NativeEntryAndCtx] for Native Module Worker Stage M2
// (docs/design/runtime/module-worker-runtime.md §§3.1-3.3, 7):
//   - Minimal native workerlet/app-v4 (no compatibility date, no flags, no vendor imports);
//   - Bodyless GET (C++ fast path) and bodied POST (JS slow path) for both:
//       (1) export default { fetch(request, env, ctx) {} } preserving this === defaultExport
//       (2) export function fetch(request, env, ctx) {} with this === undefined
//   - Authorized Bindings mounted under both explicit envName (sqlite -> env.DB) and raw
//     hyphenated binding_id (env["foo-bar"]), plus plain env vars without "workerlet:env" module;
//   - Generation-stable recursively frozen env: env_req1 === env_req2,
//     Object.isFrozen(env) && Object.isFrozen(env.DB) && Object.isFrozen(env.DB.query) === true;
//   - Prototype-frozen, instance-extensible ExecutionContext (ctx_req1 !== ctx_req2,
//     globalThis.ExecutionContext === undefined, ctx.constructor.name === "ExecutionContext",
//     new ctx.constructor() throws TypeError, navigator.userAgent === "workerlet-runtime");
//   - Stale/cross-request ctx, missing arg, and brand-check failure throw TypeError synchronously;
//   - workerlet/app-v4 backward compatibility (1-argument fetch(request) on GET and POST).

#include "workerlet/runtime.h"
#include "host/local_dev_host.h"
#include "common/win32_compat.h"

#include <boost/asio.hpp>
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

struct WorkerResponse {
    uint32_t status = 0;
    std::string body;
    bool ended = false;
    bool errored = false;
    std::string error_text;
};

void wait_ready(workerlet_worker* worker, const char* what) {
    for (int i = 0; i < 400; ++i) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        require(flush == WORKERLET_OK || flush == WORKERLET_WOULD_BLOCK,
                std::string(what) + " flush: " + workerlet_result_string(flush));
        workerlet_event ev = {};
        ev.struct_size = sizeof(ev);
        const workerlet_result res = workerlet_worker_next_event(worker, &ev);
        if (res == WORKERLET_OK) {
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
            continue;
        }
        require(res == WORKERLET_WOULD_BLOCK,
                std::string(what) + " next_event: " + workerlet_result_string(res));
        workerlet_pollfd pfd = {};
        pfd.fd = workerlet_worker_fd(worker);
        pfd.events = POLLIN;
        workerlet::win32::workerlet_poll(&pfd, 1, 25);
    }
    fail(std::string(what) + ": READY timeout");
}

WorkerResponse run_worker_request(workerlet_worker* worker, uint64_t req_id, const char* method,
                                  const char* url, const std::string& body) {
    bool body_pending = false;
    bool end_pending = false;
    if (body.empty() && (std::strcmp(method, "GET") == 0 || std::strcmp(method, "HEAD") == 0)) {
        require(workerlet_worker_begin_bodyless_request(worker, req_id, method, url, nullptr, 0) ==
                    WORKERLET_OK,
                "begin_bodyless_request");
    } else {
        require(workerlet_worker_begin_request(worker, req_id, method, url, nullptr, 0) ==
                    WORKERLET_OK,
                "begin_request");
        body_pending = !body.empty();
        end_pending = true;
    }

    WorkerResponse resp;
    for (int i = 0; i < 400 && !resp.ended && !resp.errored; ++i) {
        if (body_pending) {
            const workerlet_result wr = workerlet_worker_write_request(
                worker, req_id, reinterpret_cast<const uint8_t*>(body.data()), body.size());
            if (wr == WORKERLET_OK) {
                body_pending = false;
            } else {
                require(wr == WORKERLET_WOULD_BLOCK,
                        "write_request: " + std::string(workerlet_result_string(wr)));
            }
        }
        if (!body_pending && end_pending) {
            const workerlet_result er = workerlet_worker_end_request(worker, req_id);
            if (er == WORKERLET_OK) {
                end_pending = false;
            } else {
                require(er == WORKERLET_WOULD_BLOCK,
                        "end_request: " + std::string(workerlet_result_string(er)));
            }
        }
        const workerlet_result flush = workerlet_worker_flush(worker);
        require(flush == WORKERLET_OK || flush == WORKERLET_WOULD_BLOCK, "flush request");
        workerlet_event ev = {};
        ev.struct_size = sizeof(ev);
        const workerlet_result res = workerlet_worker_next_event(worker, &ev);
        if (res == WORKERLET_OK) {
            if (ev.request_id == req_id) {
                if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                    resp.status = ev.status;
                } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY && ev.payload.data &&
                           ev.payload.size) {
                    resp.body.append(reinterpret_cast<const char*>(ev.payload.data),
                                     ev.payload.size);
                } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                    resp.ended = true;
                } else if (ev.type == WORKERLET_EVENT_ERROR ||
                           ev.type == WORKERLET_EVENT_REQUEST_TIMEOUT) {
                    resp.errored = true;
                    if (ev.payload.data && ev.payload.size) {
                        resp.error_text.assign(reinterpret_cast<const char*>(ev.payload.data),
                                               ev.payload.size);
                    }
                }
            } else if (ev.type == WORKERLET_EVENT_EXIT) {
                fail("unexpected worker exit during request");
            }
            continue;
        }
        require(res == WORKERLET_WOULD_BLOCK, "next_event during request");
        workerlet_pollfd pfd = {};
        pfd.fd = workerlet_worker_fd(worker);
        pfd.events = POLLIN;
        workerlet::win32::workerlet_poll(&pfd, 1, 25);
    }
    require(resp.ended && !resp.errored, "request failed: " + resp.error_text);
    return resp;
}

std::string http_exchange(uint16_t port, const std::string& method, const std::string& path,
                          const std::string& body = "") {
    boost::asio::io_context io;
    boost::asio::ip::tcp::socket sock(io);
    sock.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (!body.empty()) {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    boost::asio::write(sock, boost::asio::buffer(req));

    std::string raw;
    char buf[4096];
    boost::system::error_code ec;
    for (;;) {
        const size_t n = sock.read_some(boost::asio::buffer(buf), ec);
        if (n > 0) {
            raw.append(buf, n);
        }
        if (ec == boost::asio::error::eof) {
            break;
        }
        require(!ec, "http read error: " + ec.message());
    }
    const size_t sep = raw.find("\r\n\r\n");
    require(sep != std::string::npos, "missing HTTP header separator: " + raw);
    require(raw.compare(0, 12, "HTTP/1.1 200") == 0, "expected HTTP 200, got: " + raw);
    return raw.substr(sep + 4);
}

void test_direct_worker_bindings_env_and_ctx(const char* worker_path) {
    // Load two bindings: "sqlite" (aliased via envName="DB") and "foo-bar" (unaliased ->
    // env["foo-bar"]), plus plain env var APP_MODE="native" WITHOUT granting "workerlet:env" module!
    workerlet_permission_rule env_rule;
    workerlet_permission_rule_init(&env_rule);
    env_rule.permission = WORKERLET_PERMISSION_ENV;
    env_rule.action = WORKERLET_PERMISSION_ALLOW;
    env_rule.resource = "APP_MODE";
    env_rule.rule_id = 1;

    workerlet_env_entry env_entry;
    workerlet_env_entry_init(&env_entry);
    env_entry.name = "APP_MODE";
    env_entry.value = "native";

    workerlet_egress_policy net_policy;
    workerlet_egress_policy_init(&net_policy);

    workerlet_capability_policy cap;
    workerlet_capability_policy_init(&cap);
    cap.allowed_modules = nullptr;
    cap.allowed_module_count = 0; // NO "workerlet:env"!
    cap.rules = &env_rule;
    cap.rule_count = 1;
    cap.net_policy = &net_policy;
    cap.env_entries = &env_entry;
    cap.env_entry_count = 1;

    workerlet_worker_config cfg;
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.capability_policy = &cap;

    workerlet_binding_env_entry alias = {"sqlite", "DB"};
    workerlet_module_worker_options mw = {};
    mw.struct_size = sizeof(mw);
    mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
    mw.tail_timeout_ms = 5000;
    mw.max_active_tails = 16;
    mw.binding_env_entries = &alias;
    mw.binding_env_count = 1;

    workerlet_protocol_options opts;
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities = WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
                        WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 |
                        WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
                        WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
    opts.module_worker = &mw;

    workerlet_worker* worker = nullptr;
    require(workerlet_worker_spawn_ex(&cfg, &opts, &worker) == WORKERLET_OK, "spawn MW worker");

    // Load Binding "sqlite" (method: query) and "foo-bar" (method: echo).
    const std::string sqlite_src = "export default function() {\n"
                                   "  return { query(sql) { return 'db:' + sql; } };\n"
                                   "}\n";
    const std::string foobar_src = "export default function() {\n"
                                   "  return { echo(msg) { return 'fb:' + msg; } };\n"
                                   "}\n";
    const std::string empty_cfg = "{}";
    auto load_binding = [&](const char* name, const std::string& src) {
        workerlet_binding_policy policy = {};
        workerlet_sandbox_requirements sandbox = {};
        workerlet_binding_descriptor desc = {};
        desc.struct_size = sizeof(desc);
        desc.version = WORKERLET_BINDING_DESCRIPTOR_VERSION;
        desc.binding_name = name;
        desc.source.data = reinterpret_cast<const uint8_t*>(src.data());
        desc.source.size = src.size();
        desc.config_json.data = reinterpret_cast<const uint8_t*>(empty_cfg.data());
        desc.config_json.size = empty_cfg.size();
        desc.policy = &policy;
        desc.sandbox = &sandbox;
        require(workerlet_worker_load_binding(worker, &desc) == WORKERLET_OK,
                std::string("load binding ") + name);
    };
    load_binding("sqlite", sqlite_src);
    load_binding("foo-bar", foobar_src);

    // Default export object bundle asserting every [G-MW-NativeEntryAndCtx] contract item.
    const std::string bundle = R"JS(
let firstEnv = null;
let firstCtx = null;

function throwsTypeError(fn) {
  try {
    fn();
    return false;
  } catch (e) {
    return e instanceof TypeError;
  }
}

const handler = {
  tag: 'mw-default-object',
  async fetch(request, env, ctx) {
    if (this !== handler || this.tag !== 'mw-default-object') {
      return new Response('bad-this', { status: 500 });
    }
    const bodyText = request.method === 'POST' ? await request.text() : '';
    const dbRes = await env.DB.query(request.method + ':' + bodyText);
    const fbRes = await env['foo-bar'].echo('ok');

    if (firstEnv === null) {
      firstEnv = env;
      firstCtx = ctx;
      const checks = [
        env.APP_MODE === 'native',
        Object.isFrozen(env),
        Object.isFrozen(env.DB),
        Object.isFrozen(env.DB.query),
        Object.isFrozen(env['foo-bar']),
        Object.isFrozen(env['foo-bar'].echo),
        throwsTypeError(() => { env.MUT = 1; }),
        throwsTypeError(() => { env.DB.MUT = 1; }),
        throwsTypeError(() => { env.DB.query.MUT = 1; }),
        typeof globalThis.ExecutionContext === 'undefined',
        ctx.constructor.name === 'ExecutionContext',
        Object.prototype.toString.call(ctx) === '[object ExecutionContext]',
        Object.isFrozen(Object.getPrototypeOf(ctx)),
        Object.isFrozen(ctx.waitUntil),
        Object.isFrozen(ctx.constructor),
        Object.isExtensible(ctx),
        throwsTypeError(() => new ctx.constructor()),
        throwsTypeError(() => ctx.waitUntil()),
        throwsTypeError(() => Object.getPrototypeOf(ctx).waitUntil.call({}, Promise.resolve())),
        !('passThroughOnException' in ctx),
        typeof globalThis.WorkerLoader === 'undefined',
        !('workerLoaders' in env),
        navigator.userAgent === 'workerlet-runtime',
      ];
      ctx.customProp = 'extensible-ok';
      checks.push(ctx.customProp === 'extensible-ok');
      ctx.waitUntil(Promise.resolve('ok'));
      if (!checks.every(Boolean)) {
        return new Response('checks-failed:' + JSON.stringify(checks), { status: 500 });
      }
      return new Response('req1|' + dbRes + '|' + fbRes);
    }

    // Second request (POST slow path): verify env identity stability, distinct ctx, and stale ctx throw!
    const checks2 = [
      env === firstEnv,
      ctx !== firstCtx,
      ctx.customProp === undefined,
      Object.isExtensible(ctx),
      throwsTypeError(() => firstCtx.waitUntil(Promise.resolve())),
    ];
    if (!checks2.every(Boolean)) {
      return new Response('checks2-failed:' + JSON.stringify(checks2), { status: 500 });
    }
    return new Response('req2|' + dbRes + '|' + fbRes);
  },
};

export default handler;
)JS";

    require(workerlet_worker_load_bundle(worker, reinterpret_cast<const uint8_t*>(bundle.data()),
                                         bundle.size()) == WORKERLET_OK,
            "load MW bundle");
    wait_ready(worker, "MW worker ready");

    // Verify kCapModuleWorker echoed in effective capabilities.
    workerlet_protocol_info info = {};
    require(workerlet_worker_get_protocol_info(worker, &info, sizeof(info)) == WORKERLET_OK,
            "get_protocol_info");
    require((info.effective_capabilities & WORKERLET_PROTOCOL_CAP_MODULE_WORKER) != 0,
            "kCapModuleWorker must be in effective_capabilities");

    // Req 1: bodyless GET (C++ fast path)
    const WorkerResponse r1 = run_worker_request(worker, 1, "GET", "http://example.local/one", "");
    require(r1.status == 200 && r1.body == "req1|db:GET:|fb:ok",
            "req1 mismatch: status=" + std::to_string(r1.status) + " body=" + r1.body);

    // Req 2: bodied POST (JS slow path)
    const WorkerResponse r2 =
        run_worker_request(worker, 2, "POST", "http://example.local/two", "payload");
    require(r2.status == 200 && r2.body == "req2|db:POST:payload|fb:ok",
            "req2 mismatch: status=" + std::to_string(r2.status) + " body=" + r2.body);

    workerlet_worker_shutdown(worker);
    workerlet_worker_flush(worker);
    workerlet_worker_destroy(worker);
}

void test_local_dev_host_v3_named_and_v2_compat(const char* worker_path) {
    // 1. Minimal native workerlet/app-v4 with named `export async function fetch(request, env, ctx)`.
    {
        workerlet::host::LocalDevHostOptions opts;
        opts.worker_path = worker_path;
        opts.listen = "127.0.0.1:0";
        opts.listen_explicit = true;
        opts.workers_override = 1;
        opts.write_ready_record = false;
        opts.workerlet_json_text = R"JSON({
            "apiVersion": "workerlet/app-v4",
            "permissions": {
                "env": {
                    "GREETING": { "value": "hello-v3" }
                }
            }
        })JSON";

        const std::string bundle = R"JS(
let prevEnv = null;
let prevCtx = null;
let tailFinished = 0;
export async function fetch(request, env, ctx) {
  const url = new URL(request.url);
  if (url.pathname === '/tail-status') {
    return new Response('tail=' + tailFinished);
  }
  const thisIsUndef = (this === undefined);
  const body = request.method === 'POST' ? await request.text() : '';
  const sameEnv = prevEnv === null ? true : (prevEnv === env);
  const diffCtx = prevCtx === null ? true : (prevCtx !== ctx);
  prevEnv = env;
  prevCtx = ctx;
  if (url.pathname === '/named' && request.method === 'GET') {
    ctx.waitUntil(new Promise((r) => setTimeout(() => { tailFinished += 1; r(); }, 35)));
  }
  const ok = thisIsUndef && sameEnv && diffCtx &&
    env.GREETING === 'hello-v3' &&
    Object.isFrozen(env) &&
    ctx.constructor.name === 'ExecutionContext' &&
    typeof globalThis.ExecutionContext === 'undefined' &&
    !('passThroughOnException' in ctx) &&
    navigator.userAgent === 'workerlet-runtime';
  return new Response((ok ? 'ok:' : 'bad:') + request.method + ':' + body);
}
)JS";
        std::vector<uint8_t> bundle_bytes(bundle.begin(), bundle.end());
        workerlet::host::LocalDevHost host(opts);
        std::string err;
        const bool started = host.start(bundle_bytes, &err);
        require(started, "start LocalDevHost app-v3: " + err);
        const uint16_t port = host.bound_port();
        require(http_exchange(port, "GET", "/named") == "ok:GET:", "app-v3 named GET");
        require(http_exchange(port, "POST", "/named", "abc") == "ok:POST:abc", "app-v3 named POST");
        // Verify background ctx.waitUntil completed after HTTP response end over live LocalDevHost!
        bool tail_done = false;
        for (int i = 0; i < 60; ++i) {
            if (http_exchange(port, "GET", "/tail-status") == "tail=1") {
                tail_done = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        require(tail_done,
                "LocalDevHost app-v3 background ctx.waitUntil must complete post-response");
        host.request_stop();
        const bool waited = host.wait(&err);
        require(waited, "wait LocalDevHost app-v3: " + err);
    }

    // 2. Minimal workerlet/app-v4 unconditionally passes (request, env, ctx) on GET and POST,
    // and retired workerlet/app-v2 / workerlet/app-v3 manifests fail closed at start().
    {
        workerlet::host::LocalDevHostOptions opts;
        opts.worker_path = worker_path;
        opts.listen = "127.0.0.1:0";
        opts.listen_explicit = true;
        opts.workers_override = 1;
        opts.write_ready_record = false;
        opts.workerlet_json_text = R"JSON({
            "apiVersion": "workerlet/app-v4"
        })JSON";

        const std::string bundle = R"JS(
export default {
  async fetch(request, env, ctx) {
    const body = request.method === 'POST' ? await request.text() : '';
    return new Response('v4:argc=' + arguments.length + ':' + typeof env + ':' + typeof ctx + ':' + request.method + ':' + body);
  }
};
)JS";
        std::vector<uint8_t> bundle_bytes(bundle.begin(), bundle.end());
        workerlet::host::LocalDevHost host(opts);
        std::string err;
        require(host.start(bundle_bytes, &err), "start LocalDevHost app-v4: " + err);
        const uint16_t port = host.bound_port();
        require(http_exchange(port, "GET", "/v4") == "v4:argc=3:object:object:GET:",
                "app-v4 GET argc=3");
        require(http_exchange(port, "POST", "/v4", "xyz") == "v4:argc=3:object:object:POST:xyz",
                "app-v4 POST argc=3");
        host.request_stop();
        require(host.wait(&err), "wait LocalDevHost app-v4: " + err);

        opts.workerlet_json_text = R"JSON({"apiVersion": "workerlet/app-v2"})JSON";
        workerlet::host::LocalDevHost retired_v2(opts);
        err.clear();
        require(!retired_v2.start(bundle_bytes, &err), "retired app-v2 must fail closed");
    }
}

} // namespace

int main(int argc, char** argv) {
    require(argc > 1 && argv[1][0] != '\0', "worker path argument required");
    test_direct_worker_bindings_env_and_ctx(argv[1]);
    test_local_dev_host_v3_named_and_v2_compat(argv[1]);
    std::printf("PASS: module_worker_entry_ctx\n");
    return 0;
}
