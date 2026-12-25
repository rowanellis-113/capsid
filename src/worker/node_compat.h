#ifndef WORKERLET_WORKER_NODE_COMPAT_H
#define WORKERLET_WORKER_NODE_COMPAT_H

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "worker/node_crypto.h"

#include <quickjs.h>
#include <uv.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace workerlet {
namespace worker {

class WorkerRuntime;

// Holds per-WorkerRuntime state for v0.7.0 nodejs_compat and
// service_worker_syntax (User Runtime ONLY; never instantiated for pure-Web
// workers or Trusted Binding Runtimes).
class WorkerNodeCompatState {
  public:
    struct HolderAnchor {
        WorkerNodeCompatState* state = nullptr;
    };

    explicit WorkerNodeCompatState(WorkerRuntime* worker);
    ~WorkerNodeCompatState();

    WorkerNodeCompatState(const WorkerNodeCompatState&) = delete;
    WorkerNodeCompatState& operator=(const WorkerNodeCompatState&) = delete;

    // Initializes nodejs_compat startup globals (Buffer, process, global,
    // setImmediate/clearImmediate) and private primordial/native bridge.
    bool init_nodejs_compat(JSContext* ctx, uv_loop_t* loop, std::string* error);

    // Initializes service_worker_syntax (FetchEvent, addEventListener('fetch'),
    // removeEventListener('fetch'), non-enumerable read-only global Binding facades).
    bool init_service_worker_syntax(JSContext* ctx, std::string* error);

    // Loads or retrieves a canonical "node:<name>" ES module via lazy .rodata
    // bytecode slices.
    JSModuleDef* load_esm_module(JSContext* ctx, const char* canonical_name);

    // Returns the cached JS module exports object for a supported built-in
    // (canonical or bare name), or JS_UNDEFINED if unsupported/unknown.
    JSValue get_builtin_module_object(JSContext* ctx, const char* specifier);

    // True when at least one 'fetch' listener was registered via addEventListener.
    bool has_fetch_listeners() const;

    // Returns a callable function adapting incoming (request) -> Promise<Response>
    // through the strict FetchEvent state machine (V070-DELTA-P2-2).
    JSValue get_service_worker_fetch_adapter(JSContext* ctx);

    // Releases per-request COW process.env overlay when a RequestToken dies.
    void clear_request_env(uint64_t token_generation);

    // Marks async KDF quota state as shutting down and frees all retained JSValues.
    void shutdown(JSContext* ctx);

    WorkerRuntime* worker() const { return worker_; }
    const std::shared_ptr<NodeCryptoQuotaState>& crypto_quota() const { return crypto_quota_; }

    // Internal helpers invoked by C callbacks.
    JSValue env_get(JSContext* ctx, const std::string& key);
    bool env_set(JSContext* ctx, const std::string& key, const std::string& value);
    bool env_has(const std::string& key);
    bool env_delete(JSContext* ctx, const std::string& key);
    JSValue env_keys(JSContext* ctx);

    JSValue populate_c_module_exports(JSContext* ctx, JSModuleDef* m);

    JSValue dispatch_service_worker_fetch(JSContext* ctx, JSValueConst request,
                                          JSValueConst existing_exec_ctx);

  private:
    bool ensure_slice_loaded(JSContext* ctx, const std::string& canonical_name);
    JSValue eval_bytecode_slice_export(JSContext* ctx, const uint8_t* bytes, uint32_t size,
                                       const char* export_name);

    WorkerRuntime* worker_;
    JSContext* ctx_ = nullptr;
    std::shared_ptr<NodeCryptoQuotaState> crypto_quota_;
    std::shared_ptr<HolderAnchor> holder_anchor_;

    // Private JS state (never exposed on globalThis — PROTO-ISO-01).
    JSValue native_bridge_ = JS_UNDEFINED;
    JSValue globals_state_ = JS_UNDEFINED;
    JSValue primordials_ = JS_UNDEFINED;

    bool core_loaded_ = false;
    bool crypto_loaded_ = false;
    bool zlib_loaded_ = false;
    bool stream_loaded_ = false;

    // Canonical "node:<name>" -> module exports JSValue (owned).
    std::unordered_map<std::string, JSValue> module_cache_;

    struct EnvCowEntry {
        bool present = false;
        std::string value;
    };

    struct EnvCowOverlay {
        std::map<std::string, EnvCowEntry> entries;
        size_t bytes = 0;
    };

    // ENV-ISO-01: per-RequestToken generation COW overlay (present=false = deleted).
    std::unordered_map<uint64_t, EnvCowOverlay> env_cow_by_generation_;

    // Service Worker syntax state (V070-DELTA-P2-2, backed by real Event/EventTarget).
    JSValue sw_fetch_adapter_ = JS_UNDEFINED;
    JSValue sw_has_listeners_fn_ = JS_UNDEFINED;
    JSValue sw_dispatch_fn_ = JS_UNDEFINED;
};

} // namespace worker
} // namespace workerlet

#endif // WORKERLET_WORKER_NODE_COMPAT_H
