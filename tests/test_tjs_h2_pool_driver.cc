// Minimal TJSRuntime driver for v0.5.0 Stage 4 HTTP/2 dual-key pool &
// SID-1 / RST_STREAM(CANCEL) contract verification.
// Exposes __setAllowedFamily(4|6) backed by workerlet_tjs_set_egress_policy so
// tests can switch authorized loopback IP (127.0.0.1 vs ::1) for identical
// hostname/cert/policy without touching system DNS or /etc/hosts.

extern "C" {
#include "tjs.h"
#include <uv.h>
struct lws_context;
struct lws_vhost;
struct lws_context* tjs__lws_get_context(JSContext* ctx);
struct lws_vhost* tjs__lws_select_policy_vhost(JSContext* ctx, const char* scheme,
                                               const char* hostname, int port, uint64_t scope_id,
                                               uint64_t tls_fp, bool* out_single_use);
int workerlet_tjs_set_ca_bundle_path(TJSRuntime* runtime, const char* path);
int workerlet_tjs_set_cookie_jar_path(TJSRuntime* runtime, const char* path);
int workerlet_tjs_set_egress_policy(TJSRuntime* runtime,
                                    int (*check)(void* opaque, const char* host, uint16_t port,
                                                 const struct sockaddr* address,
                                                 socklen_t address_len, char* reason,
                                                 size_t reason_size),
                                    void* opaque);
}

#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct PolicyState {
    std::atomic<int> allowed_family{AF_INET};
};

PolicyState g_policy;

int egress_policy_check(void* opaque, const char* host, uint16_t, const struct sockaddr* address,
                        socklen_t, char* reason, size_t reason_size) {
    auto* state = static_cast<PolicyState*>(opaque);
    if (reason && reason_size > 0) {
        reason[0] = '\0';
    }
    if (!address) {
        if (host && (std::strcmp(host, "localhost") == 0 || std::strcmp(host, "127.0.0.1") == 0 ||
                     std::strcmp(host, "::1") == 0)) {
            return 1;
        }
        if (reason && reason_size > 0) {
            std::snprintf(reason, reason_size, "host denied");
        }
        return 0;
    }
    const int wanted = state->allowed_family.load(std::memory_order_relaxed);
    if (address->sa_family == wanted) {
        return 1;
    }
    if (reason && reason_size > 0) {
        std::snprintf(reason, reason_size, "family mismatch");
    }
    return 0;
}

JSValue noop_fn(JSContext*, JSValueConst, int, JSValueConst*) { return JS_UNDEFINED; }

int noop_bootstrap(TJSRuntime*, JSContext* ctx, void*) {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "dispatchEvent",
                      JS_NewCFunction(ctx, noop_fn, "dispatchEvent", 1));
    JS_SetPropertyStr(ctx, global, "Event",
                      JS_NewCFunction2(ctx, noop_fn, "Event", 0, JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(
        ctx, global, "PromiseRejectionEvent",
        JS_NewCFunction2(ctx, noop_fn, "PromiseRejectionEvent", 0, JS_CFUNC_constructor, 0));
    JS_FreeValue(ctx, global);
    return 0;
}

JSValue js_set_allowed_family(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "family required");
    }
    int32_t fam = 0;
    if (JS_ToInt32(ctx, &fam, argv[0]) != 0) {
        return JS_EXCEPTION;
    }
    if (fam == 4) {
        g_policy.allowed_family.store(AF_INET, std::memory_order_relaxed);
    } else if (fam == 6) {
        g_policy.allowed_family.store(AF_INET6, std::memory_order_relaxed);
    } else {
        return JS_ThrowRangeError(ctx, "expected 4 or 6");
    }
    return JS_UNDEFINED;
}

JSValue js_print_json(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    const char* str = JS_ToCString(ctx, argv[0]);
    if (!str) {
        return JS_EXCEPTION;
    }
    std::fprintf(stdout, "%s\n", str);
    std::fflush(stdout);
    JS_FreeCString(ctx, str);
    return JS_UNDEFINED;
}

bool localhost_has_both_families() {
#if defined(WORKERLET_H2_DRIVER_WRAP_GETADDRINFO)
    return true;
#else
#if defined(_WIN32)
    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        return false;
    }
#endif
    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo("localhost", nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    bool has4 = false;
    bool has6 = false;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            has4 = true;
        } else if (p->ai_family == AF_INET6) {
            has6 = true;
        }
    }
    freeaddrinfo(res);
    return has4 && has6;
#endif
}

} // namespace

#if defined(WORKERLET_H2_DRIVER_WRAP_GETADDRINFO)
extern "C" {
int __real_uv_getaddrinfo(uv_loop_t* loop, uv_getaddrinfo_t* req, uv_getaddrinfo_cb cb,
                          const char* node, const char* service, const struct addrinfo* hints);

struct AsyncSyntheticDns {
    uv_timer_t timer;
    uv_getaddrinfo_t* req;
    uv_getaddrinfo_cb cb;
    struct addrinfo* res;
};

static void async_dns_close_cb(uv_handle_t* handle) { std::free(handle->data); }

static void async_dns_timer_cb(uv_timer_t* timer) {
    auto* ctx = static_cast<AsyncSyntheticDns*>(timer->data);
    uv_getaddrinfo_t* req = ctx->req;
    uv_getaddrinfo_cb cb = ctx->cb;
    struct addrinfo* res = ctx->res;
    uv_close(reinterpret_cast<uv_handle_t*>(timer), async_dns_close_cb);
    if (cb) {
        cb(req, 0, res);
    }
}

int __wrap_uv_getaddrinfo(uv_loop_t* loop, uv_getaddrinfo_t* req, uv_getaddrinfo_cb cb,
                          const char* node, const char* service, const struct addrinfo* hints) {
    if (node && std::strcmp(node, "localhost") == 0) {
        struct addrinfo num_hints = {};
        num_hints.ai_socktype = SOCK_STREAM;
        num_hints.ai_flags = AI_NUMERICHOST;
        struct addrinfo* ai4 = nullptr;
        struct addrinfo* ai6 = nullptr;
        num_hints.ai_family = AF_INET;
        int rc4 = getaddrinfo("127.0.0.1", service, &num_hints, &ai4);
        num_hints.ai_family = AF_INET6;
        int rc6 = getaddrinfo("::1", service, &num_hints, &ai6);
        if (rc4 != 0 || rc6 != 0 || !ai4 || !ai6) {
            if (ai4) {
                freeaddrinfo(ai4);
            }
            if (ai6) {
                freeaddrinfo(ai6);
            }
            return __real_uv_getaddrinfo(loop, req, cb, node, service, hints);
        }
        auto* async = static_cast<AsyncSyntheticDns*>(std::calloc(1, sizeof(AsyncSyntheticDns)));
        if (!async) {
            freeaddrinfo(ai4);
            freeaddrinfo(ai6);
            return UV_ENOMEM;
        }
        ai4->ai_next = ai6;
        req->loop = loop;
        req->addrinfo = ai4;
        async->req = req;
        async->cb = cb;
        async->res = ai4;
        uv_timer_init(loop, &async->timer);
        async->timer.data = async;
        uv_timer_start(&async->timer, async_dns_timer_cb, 0, 0);
        return 0;
    }
    return __real_uv_getaddrinfo(loop, req, cb, node, service, hints);
}
}
#endif

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <ca-bundle.crt> <script.mjs>\n", argv[0]);
        return 2;
    }
    const char* ca_bundle = argv[1];
    const char* script_path = argv[2];

    if (std::strcmp(script_path, "--probe-localhost") == 0) {
        std::fprintf(stdout, "%s\n", localhost_has_both_families() ? "BOTH" : "SINGLE");
        return 0;
    }

    if (std::strcmp(script_path, "--test-vhost-pool-cap") == 0) {
        TJSRunOptions opts;
        TJS_DefaultOptions(&opts);
        opts.skip_run_main = true;
        opts.bootstrap = noop_bootstrap;
        TJSRuntime* qrt = TJS_NewRuntimeOptions(&opts);
        if (!qrt) {
            std::fprintf(stderr, "TJS_NewRuntimeOptions failed\n");
            return 1;
        }
        JSContext* ctx = TJS_GetJSContext(qrt);
        if (workerlet_tjs_set_cookie_jar_path(qrt, "") != 0 ||
            workerlet_tjs_set_ca_bundle_path(qrt, ca_bundle) != 0 || !tjs__lws_get_context(ctx)) {
            std::fprintf(stderr, "Failed to configure runtime for vhost pool test\n");
            TJS_FreeRuntime(qrt);
            return 1;
        }

        // 1. Fill all 32 pooled Tier-1 partitions with distinct scope_ids.
        std::vector<struct lws_vhost*> pooled(32, nullptr);
        std::set<struct lws_vhost*> unique_vhosts;
        for (uint64_t i = 0; i < 32; ++i) {
            bool single_use = true;
            struct lws_vhost* vh = tjs__lws_select_policy_vhost(ctx, "https", "localhost", 443,
                                                                1000 + i, 0xABCDEFULL, &single_use);
            if (!vh || single_use) {
                std::fprintf(stderr, "Expected pooled vhost at slot %llu\n",
                             static_cast<unsigned long long>(i));
                TJS_FreeRuntime(qrt);
                return 1;
            }
            pooled[static_cast<size_t>(i)] = vh;
            unique_vhosts.insert(vh);
        }
        if (unique_vhosts.size() != 32) {
            std::fprintf(stderr, "Expected 32 unique pooled vhosts, got %zu\n",
                         unique_vhosts.size());
            TJS_FreeRuntime(qrt);
            return 1;
        }

        // 2. Verify cache hit returns the exact same vhost pointer without eviction.
        for (uint64_t i = 0; i < 32; ++i) {
            bool single_use = true;
            struct lws_vhost* vh = tjs__lws_select_policy_vhost(ctx, "https", "localhost", 443,
                                                                1000 + i, 0xABCDEFULL, &single_use);
            if (vh != pooled[static_cast<size_t>(i)] || single_use) {
                std::fprintf(stderr, "Expected exact vhost reuse at slot %llu\n",
                             static_cast<unsigned long long>(i));
                TJS_FreeRuntime(qrt);
                return 1;
            }
        }

        // 3. Allocate 8 more distinct scopes synchronously (without pumping uv_loop):
        //    LRU-evicted pooled slots stay in being_destroyed (still counting toward the 32 cap),
        //    so these 8 must allocate single-use overflow partitions [32..39].
        for (uint64_t i = 0; i < 8; ++i) {
            bool single_use = false;
            struct lws_vhost* vh = tjs__lws_select_policy_vhost(ctx, "https", "localhost", 443,
                                                                2000 + i, 0xABCDEFULL, &single_use);
            if (!vh || !single_use) {
                std::fprintf(stderr, "Expected single-use overflow vhost at extra scope %llu\n",
                             static_cast<unsigned long long>(i));
                TJS_FreeRuntime(qrt);
                return 1;
            }
        }

        // 4. With all 32 pooled (active/destroying) + 8 overflow slots occupied, a 9th extra
        //    scope must fail closed (NULL) rather than sharing an unrelated scope's vhost.
        {
            bool single_use = false;
            struct lws_vhost* vh = tjs__lws_select_policy_vhost(ctx, "https", "localhost", 443,
                                                                2999, 0xABCDEFULL, &single_use);
            if (vh != nullptr) {
                std::fprintf(stderr, "Expected fail-closed NULL when 32+8 Tier-1 budget is full\n");
                TJS_FreeRuntime(qrt);
                return 1;
            }
        }

        // 5. Pump the loop so deferred lws_vhost_destroy() callbacks run and clear slots,
        //    then verify a new scope succeeds again with a pooled partition.
        uv_run(TJS_GetLoop(qrt), UV_RUN_NOWAIT);
        uv_run(TJS_GetLoop(qrt), UV_RUN_NOWAIT);
        {
            bool single_use = true;
            struct lws_vhost* vh = tjs__lws_select_policy_vhost(ctx, "https", "localhost", 443,
                                                                3000, 0xABCDEFULL, &single_use);
            if (!vh || single_use) {
                std::fprintf(stderr, "Expected recovered pooled vhost after loop reap\n");
                TJS_FreeRuntime(qrt);
                return 1;
            }
        }

        TJS_FreeRuntime(qrt);
        std::fprintf(stdout, "{\"vhostPoolCapOk\":true}\n");
        std::fflush(stdout);
        return 0;
    }

    if (std::strcmp(script_path, "--test-scope-isolation") == 0) {
        if (argc < 4) {
            std::fprintf(stderr, "Usage: %s <ca> --test-scope-isolation <url>\n", argv[0]);
            return 2;
        }
        const std::string target_url = argv[3];
        uv_loop_t shared_loop;
        if (uv_loop_init(&shared_loop) != 0) {
            std::fprintf(stderr, "uv_loop_init failed\n");
            return 1;
        }
        g_policy.allowed_family.store(AF_INET, std::memory_order_relaxed);
        const std::string probe_js =
            "const client = new __core.HttpClient();\n"
            "const chunks = [];\n"
            "client.ondata = (b) => { if (b && b.byteLength) chunks.push(b); };\n"
            "client.oncomplete = (err, reason) => {\n"
            "  if (err) { __emitResult(JSON.stringify({ err: String(reason || err) })); return; }\n"
            "  let s = '';\n"
            "  for (const c of chunks) { const u = new Uint8Array(c); for (let i = 0; i < u.length; i++) s += String.fromCharCode(u[i]); }\n"
            "  __emitResult(s);\n"
            "};\n"
            "client.open('GET', '" +
            target_url + "');\n";

        struct IsoDoneState {
            uv_loop_t* loop;
            int done;
        } iso_state = {&shared_loop, 0};

        auto make_rt = [&]() -> TJSRuntime* {
            TJSRunOptions o;
            TJS_DefaultOptions(&o);
            o.skip_run_main = true;
            o.bootstrap = noop_bootstrap;
            o.shared_loop = &shared_loop;
            TJSRuntime* r = TJS_NewRuntimeOptions(&o);
            if (!r) {
                return nullptr;
            }
            if (workerlet_tjs_set_cookie_jar_path(r, "") != 0 ||
                workerlet_tjs_set_ca_bundle_path(r, ca_bundle) != 0 ||
                workerlet_tjs_set_egress_policy(r, egress_policy_check, &g_policy) != 0) {
                TJS_FreeRuntime(r);
                return nullptr;
            }
            JSContext* c = TJS_GetJSContext(r);
            JSValue g = JS_GetGlobalObject(c);
            JS_SetPropertyStr(c, g, "__core", JS_DupValue(c, TJS_GetInternalCore(r)));
            JSValue ptr_arg =
                JS_NewInt64(c, static_cast<int64_t>(reinterpret_cast<intptr_t>(&iso_state)));
            JS_SetPropertyStr(c, g, "__emitResult",
                              JS_NewCFunctionData(
                                  c,
                                  [](JSContext* jctx, JSValueConst, int jargc, JSValueConst* jargv,
                                     int, JSValue* data) -> JSValue {
                                      js_print_json(jctx, JS_UNDEFINED, jargc, jargv);
                                      int64_t ptr_val = 0;
                                      if (JS_ToInt64(jctx, &ptr_val, data[0]) == 0) {
                                          auto* st = reinterpret_cast<IsoDoneState*>(
                                              static_cast<intptr_t>(ptr_val));
                                          if (++st->done >= 2) {
                                              uv_stop(st->loop);
                                          }
                                      }
                                      return JS_UNDEFINED;
                                  },
                                  1, 0, 1, &ptr_arg));
            JS_FreeValue(c, ptr_arg);
            JS_FreeValue(c, g);
            return r;
        };

        TJSRuntime* rt1 = make_rt();
        TJSRuntime* rt2 = make_rt();
        if (!rt1 || !rt2) {
            if (rt1)
                TJS_FreeRuntime(rt1);
            if (rt2)
                TJS_FreeRuntime(rt2);
            uv_loop_close(&shared_loop);
            return 1;
        }
        JSValue e1 = TJS_EvalModuleContent(TJS_GetJSContext(rt1), "iso1.mjs", true, false,
                                           probe_js.c_str(), probe_js.size());
        JSValue e2 = TJS_EvalModuleContent(TJS_GetJSContext(rt2), "iso2.mjs", true, false,
                                           probe_js.c_str(), probe_js.size());
        bool ok = !JS_IsException(e1) && !JS_IsException(e2);
        JS_FreeValue(TJS_GetJSContext(rt1), e1);
        JS_FreeValue(TJS_GetJSContext(rt2), e2);
        if (ok) {
            uv_run(&shared_loop, UV_RUN_DEFAULT);
        }
        TJS_FreeRuntime(rt1);
        TJS_FreeRuntime(rt2);
        uv_run(&shared_loop, UV_RUN_DEFAULT);
        uv_loop_close(&shared_loop);
        return ok ? 0 : 1;
    }

    std::ifstream in(script_path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "Cannot open script: %s\n", script_path);
        return 2;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string code = ss.str();

    TJSRunOptions opts;
    TJS_DefaultOptions(&opts);
    opts.skip_run_main = true;
    opts.bootstrap = noop_bootstrap;
    TJSRuntime* qrt = TJS_NewRuntimeOptions(&opts);
    if (!qrt) {
        std::fprintf(stderr, "TJS_NewRuntimeOptions failed\n");
        return 2;
    }
    JSContext* ctx = TJS_GetJSContext(qrt);
    if (workerlet_tjs_set_cookie_jar_path(qrt, "") != 0 ||
        workerlet_tjs_set_ca_bundle_path(qrt, ca_bundle) != 0 ||
        workerlet_tjs_set_egress_policy(qrt, egress_policy_check, &g_policy) != 0) {
        std::fprintf(stderr, "Failed to configure TJS runtime hooks\n");
        TJS_FreeRuntime(qrt);
        return 2;
    }

    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__core", JS_DupValue(ctx, TJS_GetInternalCore(qrt)));
    JS_SetPropertyStr(ctx, global, "__setAllowedFamily",
                      JS_NewCFunction(ctx, js_set_allowed_family, "__setAllowedFamily", 1));
    JS_SetPropertyStr(ctx, global, "__emitResult",
                      JS_NewCFunction(ctx, js_print_json, "__emitResult", 1));
    JS_FreeValue(ctx, global);

    JSValue eval_res =
        TJS_EvalModuleContent(ctx, "stage4-h2-driver.mjs", true, false, code.c_str(), code.size());
    if (JS_IsException(eval_res)) {
        JSValue ex = JS_GetException(ctx);
        const char* msg = JS_ToCString(ctx, ex);
        std::fprintf(stderr, "Module eval failed: %s\n", msg ? msg : "(unknown)");
        JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, ex);
        TJS_FreeRuntime(qrt);
        return 1;
    }
    JS_FreeValue(ctx, eval_res);

    int rc = TJS_Run(qrt);
    TJS_FreeRuntime(qrt);
    return rc == 0 ? 0 : 1;
}
