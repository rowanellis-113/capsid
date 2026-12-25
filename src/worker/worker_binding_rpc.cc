#include "worker/worker_runtime_internal.h"

namespace workerlet {
namespace worker {

void WorkerRuntime::free_binding_js_bridge(JSContext* ctx, BindingJsBridge* bridge) {
    if (ctx == NULL || bridge == NULL) {
        return;
    }
    JSValue* fields[] = {
        &bridge->is_readable_stream,
        &bridge->is_writable_stream,
        &bridge->check_readable_transferable,
        &bridge->check_writable_transferable,
        &bridge->extract_bytes,
        &bridge->attach_readable_source,
        &bridge->create_readable_proxy,
        &bridge->attach_writable_source,
        &bridge->create_writable_proxy,
        &bridge->is_request,
        &bridge->is_response,
        &bridge->inspect_request,
        &bridge->create_proxy_request,
        &bridge->inspect_response,
        &bridge->create_proxy_response,
        &bridge->prepare_http_body_consume_plan,
        &bridge->apply_http_body_consume_plan,
        &bridge->create_proxy_abort_controller,
        &bridge->rpc_target_ctor,
        &bridge->is_rpc_target,
        &bridge->get_rpc_target_lease_ms,
        &bridge->dispose_rpc_target,
        &bridge->dispose_late_value,
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        JS_FreeValue(ctx, *fields[i]);
        *fields[i] = JS_UNDEFINED;
    }
}

WorkerRuntime::StagedAdmitStatus
WorkerRuntime::admit_staged_chunk(uint64_t stream_id, workerlet::BindingStreamRecord* rec,
                                  StagedStreamChunk* chunk, std::string* err_msg) {
    if (chunk->is_bytes) {
        if (chunk->blocks.empty()) {
            const bool ok = binding_streams_.admit_staged_shared_bytes(
                stream_id, std::shared_ptr<const std::vector<std::uint8_t>>(), 0, 0, 0,
                chunk->staged_frames_remaining, err_msg);
            chunk->staged_frames_remaining = 0;
            return ok ? StagedAdmitStatus::kCompleted : StagedAdmitStatus::kError;
        }
        while (!chunk->blocks.empty() && rec->credit_bytes > 0) {
            StagedByteBlock& blk = chunk->blocks.front();
            const size_t blk_size = blk.data ? blk.data->size() : 0;
            const size_t remaining = blk_size - blk.offset;
            const size_t piece =
                (std::min)(remaining,
                           (std::min)(rec->credit_bytes, workerlet::kBindingStreamMaxChunkBytes));
            const bool completes_block = (blk.offset + piece >= blk_size);
            const size_t transfer_bytes = completes_block ? blk_size : 0;
            const size_t consume_frames =
                completes_block
                    ? (chunk->blocks.size() == 1 ? chunk->staged_frames_remaining
                                                 : (chunk->staged_frames_remaining > 1 ? 1 : 0))
                    : 0;
            if (!binding_streams_.admit_staged_shared_bytes(stream_id, blk.data, blk.offset, piece,
                                                            transfer_bytes, consume_frames,
                                                            err_msg)) {
                return StagedAdmitStatus::kError;
            }
            blk.offset += piece;
            chunk->staged_frames_remaining -= consume_frames;
            if (completes_block) {
                chunk->blocks.pop_front();
            }
        }
        return chunk->blocks.empty() ? StagedAdmitStatus::kCompleted : StagedAdmitStatus::kBlocked;
    }
    const size_t weight = chunk->accounted_bytes > 0 ? chunk->accounted_bytes : 1;
    if (rec->credit_bytes < weight) {
        return StagedAdmitStatus::kBlocked;
    }
    const bool ok =
        binding_streams_.admit_staged_value(stream_id, std::move(chunk->value), weight, err_msg);
    chunk->staged_frames_remaining = 0;
    return ok ? StagedAdmitStatus::kCompleted : StagedAdmitStatus::kError;
}

bool WorkerRuntime::binding_implementation_module(const std::string& public_name,
                                                  std::string* implementation_name) {
    if (!workerlet::binding_module_known(public_name) ||
        public_name.compare(0, 10, "workerlet:") != 0) {
        return false;
    }
    *implementation_name = "tjs:" + public_name.substr(10);
    return true;
}

// TJS bytecode retains its upstream internal import names. Only these
// audited dependency edges may cross the private alias boundary; package
// source itself can name only the public workerlet:* side.
bool WorkerRuntime::binding_internal_dependency(const char* base_name,
                                                const std::string& requested_name,
                                                std::string* public_name) {
    struct Dependency {
        const char* base;
        const char* requested;
        const char* public_alias;
    };
    static const Dependency dependencies[] = {
        {"tjs:hashing", "tjs:internal/core", "workerlet:internal/core"},
        {"tjs:path", "tjs:internal/path", "workerlet:internal/path"},
        {"tjs:sqlite", "tjs:internal/core", "workerlet:internal/core"},
        {"tjs:wasi", "tjs:internal/core", "workerlet:internal/core"},
    };
    if (base_name == nullptr) {
        return false;
    }
    for (const Dependency& dependency : dependencies) {
        if (std::strcmp(base_name, dependency.base) == 0 &&
            requested_name == dependency.requested) {
            *public_name = dependency.public_alias;
            return true;
        }
    }
    return false;
}

// The Binding Runtime module gate authorizes the public workerlet name, then
// normalizes it to the private TJS implementation module. The package
// contract and policy never contain tjs:* names.
char* WorkerRuntime::binding_normalize_module(JSContext* ctx, const char* base_name,
                                              const char* name, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const std::string module = name ? name : "";
    // Linking needs the package identity, but that identity must never
    // become a native-operation token. Dynamic imports during a method
    // dispatch use the active immutable Binding identity instead.
    const std::string& binding_id =
        !self->loading_binding_id_.empty() ? self->loading_binding_id_ : self->current_binding_id_;
    const workerlet::BindingPolicy* policy = self->binding_policies_.policy(binding_id);
    std::string public_module = module;
    std::string implementation_module;
    const bool public_import = binding_implementation_module(module, &implementation_module);
    const bool internal_dependency =
        !public_import && binding_internal_dependency(base_name, module, &public_module);
    if (internal_dependency) {
        implementation_module = module;
    }
    if ((!public_import && !internal_dependency) || policy == NULL ||
        policy->module_decision(public_module) != workerlet::kModuleGranted) {
        JS_ThrowReferenceError(ctx, "module is not authorized for this binding: %s",
                               module.c_str());
        return NULL;
    }
    return js_strdup(ctx, implementation_module.c_str());
}

JSModuleDef* WorkerRuntime::binding_module_load(JSContext* ctx, const char* name, void* opaque,
                                                JSValueConst attributes) {
    (void)opaque;
    // Normalization already authorized the public alias or an audited
    // internal dependency edge. The upstream loader sees only its private
    // implementation name.
    return tjs_module_loader(ctx, name, NULL, attributes);
}

WorkerRuntime* WorkerRuntime::binding_worker_from_context(JSContext* ctx) {
    TJSRuntime* runtime = TJS_GetRuntime(ctx);
    return runtime != NULL ? static_cast<WorkerRuntime*>(TJS_GetBootstrapOpaque(runtime)) : NULL;
}

std::string WorkerRuntime::json_escape_fragment(const std::string& value) {
    return workerlet::json_escape(value);
}

bool WorkerRuntime::decode_hex4(const char* p, uint16_t* out) {
    uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
        const char c = p[i];
        int d = -1;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = 10 + (c - 'a');
        else if (c >= 'A' && c <= 'F')
            d = 10 + (c - 'A');
        else
            return false;
        v = static_cast<uint16_t>((v << 4) | static_cast<uint16_t>(d));
    }
    *out = v;
    return true;
}

// JS_JSONStringify preserves JS unpaired UTF-16 surrogates (either as raw
// 3-byte WTF-8 sequences or \ud800..\udfff escapes); normalize any unpaired
// surrogate to U+FFFD so emitted log JSON is strictly valid UTF-8.
void WorkerRuntime::sanitize_json_lone_surrogates(std::string* json) {
    if (!json || json->empty()) {
        return;
    }
    std::string out;
    out.reserve(json->size());
    const size_t n = json->size();
    for (size_t i = 0; i < n;) {
        const unsigned char b0 = static_cast<unsigned char>((*json)[i]);
        if (b0 == '\\' && i + 1 < n) {
            if ((*json)[i + 1] == 'u' && i + 6 <= n) {
                uint16_t cp = 0;
                if (decode_hex4(&(*json)[i + 2], &cp) && cp >= 0xD800u && cp <= 0xDFFFu) {
                    if (cp <= 0xDBFFu && i + 12 <= n && (*json)[i + 6] == '\\' &&
                        (*json)[i + 7] == 'u') {
                        uint16_t low = 0;
                        if (decode_hex4(&(*json)[i + 8], &low) && low >= 0xDC00u &&
                            low <= 0xDFFFu) {
                            out.append(*json, i, 12);
                            i += 12;
                            continue;
                        }
                    }
                    out += "\\ufffd";
                    i += 6;
                    continue;
                }
            }
            out.append(*json, i, 2);
            i += 2;
            continue;
        }
        if (b0 == 0xEDu && i + 2 < n) {
            const unsigned char b1 = static_cast<unsigned char>((*json)[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>((*json)[i + 2]);
            if (b1 >= 0xA0u && b1 <= 0xBFu && (b2 & 0xC0u) == 0x80u) {
                out += "\xEF\xBF\xBD";
                i += 3;
                continue;
            }
        }
        out.push_back((*json)[i]);
        ++i;
    }
    if (out != *json) {
        json->swap(out);
    }
}

void WorkerRuntime::replace_all(std::string* text, const std::string& needle,
                                const char* replacement) {
    if (needle.empty()) {
        return;
    }
    size_t offset = 0;
    const size_t replacement_size = std::strlen(replacement);
    while ((offset = text->find(needle, offset)) != std::string::npos) {
        text->replace(offset, needle.size(), replacement);
        offset += replacement_size;
    }
}

void WorkerRuntime::redact_binding_log(const std::string& binding_id, std::string* text) const {
    const std::map<std::string, std::vector<std::string>>::const_iterator found =
        binding_log_secret_values_.find(binding_id);
    if (found == binding_log_secret_values_.end()) {
        return;
    }
    for (const std::string& secret : found->second) {
        replace_all(text, secret, "[REDACTED]");
        const std::string escaped = json_escape_fragment(secret);
        if (escaped != secret) {
            replace_all(text, escaped, "[REDACTED]");
        }
    }
}

void WorkerRuntime::redact_binding_log_fields(const std::string& binding_id,
                                              std::string* text) const {
    const std::map<std::string, std::vector<std::string>>::const_iterator found =
        binding_log_secret_values_.find(binding_id);
    if (found == binding_log_secret_values_.end()) {
        return;
    }
    // `text` is JSON. Replacing a raw secret such as `"` or `{` could
    // rewrite JSON syntax rather than a string value. Match the JSON
    // representation instead, then parse the redacted result below.
    // If an unescaped punctuation-only secret is ambiguous with JSON
    // syntax, the parse fails and the log call emits nothing: fail
    // closed rather than forwarding either a secret or malformed JSON.
    for (const std::string& secret : found->second) {
        replace_all(text, json_escape_fragment(secret), "[REDACTED]");
    }
}

JSValue WorkerRuntime::binding_log_fn(JSContext* ctx, JSValue this_val, int argc, JSValue* argv,
                                      int magic, JSValue* func_data) {
    (void)this_val;
    static const char* const levels[] = {"debug", "info", "warn", "error"};
    const char* level = levels[magic & 3];
    std::string message;
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        size_t length = 0;
        const char* text = JS_ToCStringLen(ctx, &length, argv[0]);
        if (text == NULL) {
            return JS_EXCEPTION;
        }
        message.assign(text, length);
        JS_FreeCString(ctx, text);
    }
    std::string fields = "{}";
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        const bool is_array = JS_IsArray(argv[1]);
        if (!JS_IsObject(argv[1]) || JS_IsNull(argv[1]) || is_array || JS_IsProxy(argv[1])) {
            return JS_ThrowTypeError(ctx, "binding log fields must be a non-Proxy object");
        }
        JSValue encoded = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(encoded)) {
            return encoded;
        }
        if (JS_IsUndefined(encoded)) {
            JS_FreeValue(ctx, encoded);
            return JS_ThrowTypeError(ctx, "binding log fields must serialize to an object");
        }
        size_t length = 0;
        const char* text = JS_ToCStringLen(ctx, &length, encoded);
        if (text == NULL) {
            JS_FreeValue(ctx, encoded);
            return JS_EXCEPTION;
        }
        fields.assign(text, length);
        JS_FreeCString(ctx, text);
        JS_FreeValue(ctx, encoded);
        sanitize_json_lone_surrogates(&fields);
    }
    if (message.size() > kStdioMessageLimit || fields.size() > kStdioMessageLimit) {
        return JS_ThrowRangeError(ctx, "binding log message or fields exceeds 16384 bytes");
    }
    WorkerRuntime* self = binding_worker_from_context(ctx);
    if (!self) {
        return JS_ThrowInternalError(ctx, "binding log runtime owner is unavailable");
    }
    size_t binding_id_size = 0;
    const char* binding_id_text = JS_ToCStringLen(ctx, &binding_id_size, func_data[0]);
    if (binding_id_text == NULL) {
        return JS_EXCEPTION;
    }
    const std::string binding_id(binding_id_text, binding_id_size);
    JS_FreeCString(ctx, binding_id_text);
    // The log object belongs to exactly one Binding. A call from another
    // Binding is rejected. During factory warm-up there is no dispatch
    // window; the loading identity is the authoritative owner there.
    const std::string& authoritative_binding =
        !self->current_binding_id_.empty() ? self->current_binding_id_ : self->loading_binding_id_;
    if (authoritative_binding != binding_id) {
        return JS_ThrowTypeError(ctx, "binding log object cannot be called from another binding");
    }
    self->redact_binding_log(binding_id, &message);
    self->redact_binding_log_fields(binding_id, &fields);
    if (message.size() > kStdioMessageLimit || fields.size() > kStdioMessageLimit) {
        return JS_ThrowRangeError(ctx, "redacted binding log exceeds 16384 bytes");
    }
    JSValue validated_fields =
        JS_ParseJSON(ctx, fields.data(), fields.size(), "<binding-log-fields>");
    if (JS_IsException(validated_fields)) {
        return validated_fields;
    }
    const bool fields_is_array = JS_IsArray(validated_fields);
    const bool fields_is_object =
        JS_IsObject(validated_fields) && !JS_IsNull(validated_fields) && !fields_is_array;
    JS_FreeValue(ctx, validated_fields);
    if (!fields_is_object) {
        return JS_ThrowTypeError(ctx, "binding log fields must serialize to an object");
    }
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kLog;
    frame.flags = workerlet::protocol::kFlagBindingLog;
    frame.request_id = self->current_binding_request_id_;
    append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(binding_id.data()),
                    binding_id.size());
    append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(level), std::strlen(level));
    append_string32(&frame.payload, reinterpret_cast<const uint8_t*>(message.data()),
                    message.size());
    append_string32(&frame.payload, reinterpret_cast<const uint8_t*>(fields.data()), fields.size());
    if (!self->queue_output(frame)) {
        return JS_ThrowInternalError(ctx, "binding log output queue is full");
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::build_binding_log_object(JSContext* ctx, const std::string& binding_id) {
    JSValue log = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(log)) {
        return log;
    }
    static const char* const names[] = {"debug", "info", "warn", "error"};
    for (int index = 0; index < 4; ++index) {
        JSValue data[1] = {JS_NewStringLen(ctx, binding_id.data(), binding_id.size())};
        if (JS_IsException(data[0])) {
            JS_FreeValue(ctx, log);
            return JS_EXCEPTION;
        }
        JSValue function =
            JS_NewCFunctionData2(ctx, binding_log_fn, names[index], 1, index, 1, data);
        JS_FreeValue(ctx, data[0]);
        if (JS_IsException(function)) {
            JS_FreeValue(ctx, log);
            return JS_EXCEPTION;
        }
        if (JS_SetPropertyStr(ctx, log, names[index], function) < 0) {
            JS_FreeValue(ctx, log);
            return JS_EXCEPTION;
        }
    }
    if (JS_FreezeObject(ctx, log) < 0) {
        JS_FreeValue(ctx, log);
        return JS_EXCEPTION;
    }
    return log;
}

JSValue WorkerRuntime::binding_on_shutdown_fn(JSContext* ctx, JSValue this_val, int argc,
                                              JSValue* argv, int magic, JSValue* func_data) {
    (void)this_val;
    (void)magic;
    WorkerRuntime* self = binding_worker_from_context(ctx);
    if (!self) {
        return JS_ThrowInternalError(ctx, "binding onShutdown runtime owner is unavailable");
    }
    size_t binding_id_size = 0;
    const char* binding_id_text = JS_ToCStringLen(ctx, &binding_id_size, func_data[0]);
    if (binding_id_text == NULL) {
        return JS_EXCEPTION;
    }
    const std::string binding_id(binding_id_text, binding_id_size);
    JS_FreeCString(ctx, binding_id_text);
    const std::string& authoritative_binding =
        !self->current_binding_id_.empty() ? self->current_binding_id_ : self->loading_binding_id_;
    BindingRuntimeMethodTable* table = NULL;
    if (self->loading_binding_table_ != NULL && self->loading_binding_id_ == binding_id) {
        table = self->loading_binding_table_;
    } else {
        std::map<std::string, size_t>::const_iterator found =
            self->binding_table_index_.find(binding_id);
        if (found != self->binding_table_index_.end() &&
            found->second < self->binding_tables_.size()) {
            table = &self->binding_tables_[found->second];
        }
    }
    return workerlet::register_binding_shutdown_callback(
        ctx, authoritative_binding, binding_id,
        self->shutting_down_ || self->binding_shutdown_in_progress_ || self->destroying_runtimes_ ||
            self->poisoned_,
        table && table->ctx == ctx ? &table->shutdown_callbacks : nullptr,
        argc > 0 ? argv[0] : JS_UNDEFINED);
}

JSValue WorkerRuntime::build_binding_on_shutdown_fn(JSContext* ctx, const std::string& binding_id) {
    JSValue data[1] = {JS_NewStringLen(ctx, binding_id.data(), binding_id.size())};
    if (JS_IsException(data[0])) {
        return JS_EXCEPTION;
    }
    JSValue function =
        JS_NewCFunctionData2(ctx, binding_on_shutdown_fn, "onShutdown", 1, 0, 1, data);
    JS_FreeValue(ctx, data[0]);
    return function;
}

// Prepares JSON-derived factory inputs without executing user-visible
// property access. Plain objects receive null prototypes recursively;
// arrays keep Array.prototype but are recursively frozen. JSON and the
// Host-created secrets object cannot contain cycles, proxies, symbols or
// accessors, nevertheless every one is rejected explicitly so this
// helper remains safe if its callers evolve.
bool WorkerRuntime::prepare_binding_init_value(JSContext* ctx, JSValueConst value, size_t depth,
                                               std::string* reason) {
    if (!JS_IsObject(value)) {
        return true;
    }
    if (depth > 64) {
        *reason = "factory input exceeds the nesting limit";
        return false;
    }
    if (JS_IsProxy(value)) {
        *reason = "factory input contains a Proxy";
        return false;
    }
    JSPropertyEnum* tab = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &count, value,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
        *reason = "factory input property enumeration failed";
        return false;
    }
    for (uint32_t index = 0; index < count; ++index) {
        JSValue atom_value = JS_AtomToValue(ctx, tab[index].atom);
        const bool is_symbol = JS_IsSymbol(atom_value);
        JS_FreeValue(ctx, atom_value);
        if (is_symbol) {
            JS_FreePropertyEnum(ctx, tab, count);
            *reason = "factory input contains a symbol property";
            return false;
        }
        JSPropertyDescriptor descriptor;
        const int present = JS_GetOwnProperty(ctx, &descriptor, value, tab[index].atom);
        if (present <= 0) {
            JS_FreePropertyEnum(ctx, tab, count);
            *reason = "factory input property is unreadable";
            return false;
        }
        const bool is_accessor =
            !JS_IsUndefined(descriptor.getter) || !JS_IsUndefined(descriptor.setter);
        if (is_accessor) {
            JS_FreeValue(ctx, descriptor.getter);
            JS_FreeValue(ctx, descriptor.setter);
            JS_FreeValue(ctx, descriptor.value);
            JS_FreePropertyEnum(ctx, tab, count);
            *reason = "factory input contains an accessor";
            return false;
        }
        const bool child_ok = prepare_binding_init_value(ctx, descriptor.value, depth + 1, reason);
        JS_FreeValue(ctx, descriptor.getter);
        JS_FreeValue(ctx, descriptor.setter);
        JS_FreeValue(ctx, descriptor.value);
        if (!child_ok) {
            JS_FreePropertyEnum(ctx, tab, count);
            return false;
        }
    }
    JS_FreePropertyEnum(ctx, tab, count);
    if (!JS_IsArray(value) && JS_SetPrototype(ctx, value, JS_NULL) < 0) {
        *reason = "factory input prototype could not be removed";
        return false;
    }
    if (JS_FreezeObject(ctx, value) < 0) {
        *reason = "factory input could not be frozen";
        return false;
    }
    return true;
}

std::string WorkerRuntime::js_error_text(JSContext* ctx) {
    JSValue exception = JS_GetException(ctx);
    const char* text = JS_ToCString(ctx, exception);
    std::string result = text ? text : "<unprintable>";
    if (text != NULL) {
        JS_FreeCString(ctx, text);
    }
    JS_FreeValue(ctx, exception);
    return result;
}

// Loads one binding package into the Binding Runtime: evaluate the
// module, call the synchronous factory with (config, secrets, log),
// and freeze the returned method table. Any violation fails the
// worker startup (generation warmup failure, §2.4).
bool WorkerRuntime::load_binding_package(const workerlet::WorkerBindingDescriptor& descriptor,
                                         BindingRuntimeMethodTable* table, std::string* error) {
    JSContext* ctx = table->ctx;
    StartupGCWindow gc_window(ctx);
    const std::string module_name = "workerlet:binding/" + descriptor.name;
    // Mirror the production bundle sequence: compile only, resolve the
    // module graph, evaluate, drain the job queue, then read the
    // exports from the namespace. The lexer contract is the same as
    // load_application: end-of-input lookahead expects a readable NUL
    // sentinel, so compile from a NUL-terminated copy.
    const std::string source_nul(reinterpret_cast<const char*>(descriptor.source.data()),
                                 descriptor.source.size());
    JSValue module = JS_Eval(ctx, source_nul.c_str(), source_nul.size(), module_name.c_str(),
                             JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(module)) {
        *error = "binding '" + descriptor.name + "' module compile failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, module);
        return false;
    }
    if (JS_ResolveModule(ctx, module) < 0) {
        *error =
            "binding '" + descriptor.name + "' module resolution failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, module);
        return false;
    }
    struct TopLevelEvalGuard {
        WorkerRuntime* self;
        explicit TopLevelEvalGuard(WorkerRuntime* s) : self(s) {
            self->in_user_top_level_eval_ = true;
        }
        ~TopLevelEvalGuard() { self->in_user_top_level_eval_ = false; }
    } top_level_guard(this);

    JSModuleDef* definition = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module));
    JSValue evaluation = JS_EvalFunction(ctx, JS_DupValue(ctx, module));
    if (JS_IsException(evaluation)) {
        JS_FreeValue(ctx, module);
        *error =
            "binding '" + descriptor.name + "' module evaluation failed: " + js_error_text(ctx);
        return false;
    }
    tjs__execute_jobs(ctx);
    if (JS_PromiseState(ctx, evaluation) == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        *error = "binding '" + descriptor.name +
                 "' module evaluation rejected: " + to_string(ctx, reason);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, evaluation);
        JS_FreeValue(ctx, module);
        return false;
    }
    if (JS_PromiseState(ctx, evaluation) == JS_PROMISE_PENDING) {
        *error =
            "binding '" + descriptor.name + "' top-level await must settle without external I/O";
        JS_FreeValue(ctx, evaluation);
        JS_FreeValue(ctx, module);
        return false;
    }
    JS_FreeValue(ctx, evaluation);
    JSValue module_namespace = JS_GetModuleNamespace(ctx, definition);
    JS_FreeValue(ctx, module);
    if (JS_IsException(module_namespace)) {
        *error =
            "binding '" + descriptor.name + "' namespace resolution failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, module_namespace);
        return false;
    }
    JSValue factory = JS_GetPropertyStr(ctx, module_namespace, "default");
    JS_FreeValue(ctx, module_namespace);
    if (!JS_IsFunction(ctx, factory)) {
        JS_FreeValue(ctx, factory);
        *error = "binding '" + descriptor.name + "' default export is not a synchronous factory";
        return false;
    }
    JSValue config = JS_ParseJSON(ctx, descriptor.config_json.data(), descriptor.config_json.size(),
                                  "binding-config");
    if (JS_IsException(config)) {
        *error =
            "binding '" + descriptor.name + "' config is not valid JSON: " + js_error_text(ctx);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    if (!JS_IsObject(config) || JS_IsArray(config)) {
        *error = "binding '" + descriptor.name + "' config must be a JSON object";
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    JSValue secrets = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(secrets)) {
        *error = "binding '" + descriptor.name + "' secrets object allocation failed";
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    for (size_t index = 0; index < descriptor.secrets.size(); ++index) {
        JSValue secret_value = JS_NewStringLen(
            ctx, reinterpret_cast<const char*>(descriptor.secrets[index].value.data()),
            descriptor.secrets[index].value.size());
        if (JS_IsException(secret_value) ||
            JS_SetPropertyStr(ctx, secrets, descriptor.secrets[index].key.c_str(), secret_value) <
                0) {
            *error = "binding '" + descriptor.name +
                     "' secrets object construction failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
    }
    std::vector<std::string>& log_secrets = binding_log_secret_values_[descriptor.name];
    log_secrets.clear();
    for (size_t index = 0; index < descriptor.secrets.size(); ++index) {
        const std::vector<uint8_t>& bytes = descriptor.secrets[index].value;
        if (!bytes.empty()) {
            log_secrets.push_back(
                std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
    }
    std::sort(log_secrets.begin(), log_secrets.end(),
              [](const std::string& left, const std::string& right) {
                  if (left.size() != right.size()) {
                      return left.size() > right.size();
                  }
                  return left < right;
              });
    log_secrets.erase(std::unique(log_secrets.begin(), log_secrets.end()), log_secrets.end());
    // §2.4: every plain object in config and secrets is
    // null-prototype and every reachable object/array is frozen. The
    // descriptor walk above never performs JS_GetProperty, so getters
    // cannot execute while the trust boundary is being prepared.
    std::string preparation_error;
    if (!prepare_binding_init_value(ctx, config, 1, &preparation_error) ||
        !prepare_binding_init_value(ctx, secrets, 1, &preparation_error)) {
        if (JS_HasException(ctx)) {
            preparation_error += ": " + js_error_text(ctx);
        }
        *error = "binding '" + descriptor.name + "' invalid factory input: " + preparation_error;
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    JSValue log = build_binding_log_object(ctx, descriptor.name);
    if (JS_IsException(log)) {
        *error = "binding '" + descriptor.name +
                 "' log object construction failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, log);
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    JSValue on_shutdown = build_binding_on_shutdown_fn(ctx, descriptor.name);
    if (JS_IsException(on_shutdown)) {
        *error = "binding '" + descriptor.name +
                 "' onShutdown construction failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, on_shutdown);
        JS_FreeValue(ctx, log);
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    // §2.4: the factory runs outside any binding context — factory
    // initialization is pure JavaScript, so every native gate fails
    // closed during it.
    current_binding_id_.clear();
    current_binding_request_id_ = 0;
    // §2.4: the factory receives one frozen object argument
    // { config, secrets, log, onShutdown }. Duplicates are transferred
    // into `init`; the local references are released immediately after
    // freezing it.
    JSValue init = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(init) ||
        JS_SetPropertyStr(ctx, init, "config", JS_DupValue(ctx, config)) < 0 ||
        JS_SetPropertyStr(ctx, init, "secrets", JS_DupValue(ctx, secrets)) < 0 ||
        JS_SetPropertyStr(ctx, init, "log", JS_DupValue(ctx, log)) < 0 ||
        JS_SetPropertyStr(ctx, init, "onShutdown", JS_DupValue(ctx, on_shutdown)) < 0 ||
        JS_FreezeObject(ctx, init) < 0) {
        *error = "binding '" + descriptor.name +
                 "' init object construction failed: " + js_error_text(ctx);
        JS_FreeValue(ctx, init);
        JS_FreeValue(ctx, on_shutdown);
        JS_FreeValue(ctx, log);
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JS_FreeValue(ctx, factory);
        return false;
    }
    JS_FreeValue(ctx, on_shutdown);
    JS_FreeValue(ctx, log);
    JS_FreeValue(ctx, secrets);
    JS_FreeValue(ctx, config);
    JSValue args[1] = {init};
    JSValue result = JS_Call(ctx, factory, JS_UNDEFINED, 1, args);
    JS_FreeValue(ctx, init);
    JS_FreeValue(ctx, factory);
    if (JS_IsException(result)) {
        *error = "binding '" + descriptor.name + "' factory threw: " + js_error_text(ctx);
        JS_FreeValue(ctx, result);
        return false;
    }
    if (!JS_IsObject(result)) {
        JS_FreeValue(ctx, result);
        *error = "binding '" + descriptor.name + "' factory must return an object";
        return false;
    }
    // A Proxy can execute arbitrary ownKeys/getOwnPropertyDescriptor
    // traps during discovery. Reject it before making any reflective
    // call, so even a hostile trap is never invoked.
    if (JS_IsProxy(result)) {
        JS_FreeValue(ctx, result);
        *error = "binding '" + descriptor.name + "' factory returned a Proxy method table";
        return false;
    }

    JSPropertyEnum* tab = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &count, result,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
        JS_FreeValue(ctx, result);
        *error = "binding '" + descriptor.name + "' method enumeration failed";
        return false;
    }
    std::vector<std::string> method_names;
    for (uint32_t index = 0; index < count; ++index) {
        JSValue atom_value = JS_AtomToValue(ctx, tab[index].atom);
        const bool is_symbol = JS_IsSymbol(atom_value);
        JS_FreeValue(ctx, atom_value);
        if (is_symbol) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' method table contains a symbol property";
            return false;
        }
        const char* name = JS_AtomToCString(ctx, tab[index].atom);
        if (name == NULL) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' method name is not printable";
            return false;
        }
        const std::string method_name(name);
        JS_FreeCString(ctx, name);
        JSPropertyDescriptor member_descriptor;
        if (JS_GetOwnProperty(ctx, &member_descriptor, result, tab[index].atom) != 1) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' method property is unreadable";
            return false;
        }
        const bool is_accessor =
            !JS_IsUndefined(member_descriptor.getter) || !JS_IsUndefined(member_descriptor.setter);
        const bool is_function = JS_IsFunction(ctx, member_descriptor.value);
        JS_FreeValue(ctx, member_descriptor.getter);
        JS_FreeValue(ctx, member_descriptor.setter);
        JS_FreeValue(ctx, member_descriptor.value);
        if (is_accessor) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name +
                     "' method table contains an accessor: " + method_name;
            return false;
        }
        if (!tab[index].is_enumerable) {
            continue;
        }
        if (!workerlet::valid_binding_method_name(method_name)) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error =
                "binding '" + descriptor.name + "' exposes an invalid method name: " + method_name;
            return false;
        }
        if (!is_function) {
            JS_FreePropertyEnum(ctx, tab, count);
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' method is not a function: " + method_name;
            return false;
        }
        // Method identifiers cross the Runtime boundary only as owned
        // bytes. QuickJS atoms belong to one JSRuntime; retaining a
        // Binding atom and decoding it in the User Runtime can address
        // an unrelated or invalid atom slot.
        method_names.push_back(method_name);
    }
    JS_FreePropertyEnum(ctx, tab, count);
    if (method_names.empty() || method_names.size() > 128) {
        JS_FreeValue(ctx, result);
        *error = "binding '" + descriptor.name + "' must expose between 1 and 128 methods";
        return false;
    }
    // Freeze before any queued Promise job can run. Dispatch resolves
    // methods from this exact object, so a package cannot change the
    // audited surface after factory return.
    if (JS_FreezeObject(ctx, result) < 0) {
        *error = "binding '" + descriptor.name +
                 "' method table could not be frozen: " + js_error_text(ctx);
        JS_FreeValue(ctx, result);
        return false;
    }
    table->id = descriptor.name;
    table->policy = binding_policies_.policy(descriptor.name);
    table->factory_object = JS_DupValue(ctx, result);
    table->method_names = std::move(method_names);
    JS_FreeValue(ctx, result);
    return true;
}

bool WorkerRuntime::init_binding_runtimes(std::string* error) {
    if (bindings_.empty()) {
        // §7.2: zero bindings keep the exact single-runtime path.
        return true;
    }
    const uint64_t heap_limit = workerlet::binding_heap_limit(config_, bindings_.size());
    if (heap_limit < 2 * 1024 * 1024) {
        *error = "insufficient worker memory for Binding heaps (minimum 2 MiB per Binding)";
        return false;
    }
    if (diag_enabled_) {
        std::fprintf(stderr, "BINDING_HEAP_DIAG count=%zu limit_bytes=%llu\n", bindings_.size(),
                     static_cast<unsigned long long>(heap_limit));
    }
    if (!workerlet::capture_binding_rpc_intrinsics(ctx_, &user_binding_intrinsics_)) {
        *error = "user runtime RPC intrinsics are unavailable";
        return false;
    }
    // M4D: register the User-side native RpcTarget stub class once per
    // worker runtime (never registered on zero-Binding workers).
    if (binding_handle_stub_class_id_ == 0) {
        JSRuntime* user_rt = JS_GetRuntime(ctx_);
        JS_NewClassID(user_rt, &binding_handle_stub_class_id_);
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "RpcHandleStub";
        def.finalizer = binding_handle_stub_finalizer;
        if (JS_NewClass(user_rt, binding_handle_stub_class_id_, &def) < 0) {
            *error = "failed to register RpcHandleStub class";
            return false;
        }
    }
    // §5.1: one runtime/context per Binding. Each table owns its
    // runtime, globals, module cache and job queue; nothing crosses
    // between Binding packages except the neutral C++ RPC queues.
    for (size_t index = 0; index < bindings_.size(); ++index) {
        BindingRuntimeMethodTable table;
        table.id = bindings_[index].name;
        table.policy = binding_policies_.policy(bindings_[index].name);
        TJSRunOptions options;
        TJS_DefaultOptions(&options);
        options.mem_limit = static_cast<int>(heap_limit);
        options.stack_size = config_.js_stack_size;
        options.skip_run_main = true;
        // The same bootstrap bytecode installs the profile global
        // surface; the bootstrapping_binding_runtime_ flag switches the
        // native layer to the bridge-less Binding shape.
        options.bootstrap = bootstrap;
        options.bootstrap_opaque = this;
        options.shared_loop = TJS_GetLoop(runtime_);
        pending_binding_bridge_ = BindingJsBridge();
        pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
        bootstrapping_binding_runtime_ = true;
        table.runtime = TJS_NewRuntimeOptions(&options);
        bootstrapping_binding_runtime_ = false;
        if (table.runtime == NULL) {
            pending_binding_bridge_ = BindingJsBridge();
            pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            *error = "binding runtime creation failed for " + table.id;
            return false;
        }
        table.ctx = TJS_GetJSContext(table.runtime);
        if (table.ctx == NULL) {
            pending_binding_bridge_ = BindingJsBridge();
            pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            release_binding_table(&table);
            *error = "binding runtime has no context: " + table.id;
            return false;
        }
        table.js_bridge = pending_binding_bridge_;
        table.clear_user_timing_scope = pending_binding_clear_user_timing_scope_;
        pending_binding_bridge_ = BindingJsBridge();
        pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
        JS_SetInterruptHandler(JS_GetRuntime(table.ctx), binding_interrupt_handler, this);
        // Capture this runtime's intrinsics before any Host package
        // evaluates. A package may mutate its own global, but RPC
        // plumbing for this package must continue to use the original
        // Promise and abort operations rather than attacker-visible
        // property lookups.
        JSValue global = JS_GetGlobalObject(table.ctx);
        table.promise_ctor = JS_GetPropertyStr(table.ctx, global, "Promise");
        table.abort_controller_ctor = JS_GetPropertyStr(table.ctx, global, "AbortController");
        // M4D: expose the frozen, unforgeable RpcTarget constructor ONLY on
        // the Binding Runtime globalThis (never in the User Runtime).
        if (JS_IsConstructor(table.ctx, table.js_bridge.rpc_target_ctor)) {
            table.rpc_target_proto =
                JS_GetPropertyStr(table.ctx, table.js_bridge.rpc_target_ctor, "prototype");
            JS_DefinePropertyValueStr(table.ctx, global, "RpcTarget",
                                      JS_DupValue(table.ctx, table.js_bridge.rpc_target_ctor), 0);
        }
        JS_FreeValue(table.ctx, global);
        if (JS_IsException(table.promise_ctor) ||
            !JS_IsConstructor(table.ctx, table.promise_ctor) ||
            JS_IsException(table.abort_controller_ctor) ||
            !JS_IsConstructor(table.ctx, table.abort_controller_ctor)) {
            release_binding_table(&table);
            *error = "binding runtime intrinsics are unavailable: " + table.id;
            return false;
        }
        table.promise_resolve = JS_GetPropertyStr(table.ctx, table.promise_ctor, "resolve");
        JSValue promise_prototype = JS_GetPropertyStr(table.ctx, table.promise_ctor, "prototype");
        if (!JS_IsException(promise_prototype)) {
            table.promise_then = JS_GetPropertyStr(table.ctx, promise_prototype, "then");
        }
        JS_FreeValue(table.ctx, promise_prototype);
        JSValue abort_prototype =
            JS_GetPropertyStr(table.ctx, table.abort_controller_ctor, "prototype");
        if (!JS_IsException(abort_prototype) && JS_IsObject(abort_prototype)) {
            table.abort = JS_GetPropertyStr(table.ctx, abort_prototype, "abort");
            JSAtom signal_atom = JS_NewAtom(table.ctx, "signal");
            JSPropertyDescriptor signal_desc;
            const int has_signal =
                JS_GetOwnProperty(table.ctx, &signal_desc, abort_prototype, signal_atom);
            JS_FreeAtom(table.ctx, signal_atom);
            if (has_signal > 0) {
                table.abort_signal_getter = signal_desc.getter;
                JS_FreeValue(table.ctx, signal_desc.setter);
                JS_FreeValue(table.ctx, signal_desc.value);
            }
        }
        JS_FreeValue(table.ctx, abort_prototype);
        if (!JS_IsFunction(table.ctx, table.promise_resolve) ||
            !JS_IsFunction(table.ctx, table.promise_then) ||
            !JS_IsFunction(table.ctx, table.abort) ||
            !JS_IsFunction(table.ctx, table.abort_signal_getter)) {
            release_binding_table(&table);
            *error = "binding runtime control intrinsics are unavailable: " + table.id;
            return false;
        }
        if (!workerlet::capture_binding_rpc_intrinsics(table.ctx, &table.intrinsics)) {
            release_binding_table(&table);
            *error = "binding runtime RPC intrinsics are unavailable: " + table.id;
            return false;
        }
        JS_SetModuleLoaderFunc2(JS_GetRuntime(table.ctx), binding_normalize_module,
                                binding_module_load, deny_attributes, this);
        install_binding_async_hooks(table.ctx);
        // Each Binding Runtime's job queue is pumped by the User
        // runtime's loop; it never calls TJS_Run itself.
        TJS_StartRuntimeJobs(table.runtime);
        binding_table_index_[table.id] = binding_tables_.size();
        binding_tables_.push_back(std::move(table));
    }
    return true;
}

bool WorkerRuntime::load_binding_packages(std::string* error) {
    if (binding_tables_.empty()) {
        return true;
    }
    for (size_t index = 0; index < binding_tables_.size(); ++index) {
        BindingRuntimeMethodTable& table = binding_tables_[index];
        // Resolve imports as this package, while module evaluation,
        // factory execution and method-table inspection retain no
        // native capability/owner token.
        loading_binding_id_ = table.id;
        loading_binding_table_ = &table;
        current_binding_id_.clear();
        current_binding_request_id_ = 0;
        const bool loaded = load_binding_package(bindings_[index], &table, error);
        loading_binding_table_ = NULL;
        loading_binding_id_.clear();
        current_binding_id_.clear();
        current_binding_request_id_ = 0;
        if (table.unscoped_has_user_timing) {
            clear_binding_user_timing_scope(table, 0);
            table.unscoped_has_user_timing = false;
        }
        if (!loaded) {
            return false;
        }
    }
    binding_scheduler_.configure_bindings(binding_tables_.size());
    if (!binding_scheduler_.attach(TJS_GetLoop(runtime_), binding_scheduler_turn, this)) {
        *error = "binding scheduler failed to attach to the shared loop";
        return false;
    }
    return true;
}

// The synthetic user facade: workerlet:binding/<id> resolves to a frozen
// default export whose methods enqueue neutral-value calls.
JSValue WorkerRuntime::rejected_promise(JSContext* ctx, JSValue error) {
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, error);
        return promise;
    }
    JSValue ignored = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &error);
    JS_FreeValue(ctx, ignored);
    JS_FreeValue(ctx, error);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, resolving[0]);
    return promise;
}

JSValue WorkerRuntime::build_binding_facade(JSContext* ctx, size_t table_index) {
    const BindingRuntimeMethodTable& table = binding_tables_[table_index];
    JSValue facade = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(facade)) {
        return facade;
    }
    for (size_t index = 0; index < table.method_names.size(); ++index) {
        JSValue data = JS_NewInt32(ctx, static_cast<int32_t>(table_index));
        JSValue function =
            JS_NewCFunctionData2(ctx, binding_facade_call, table.method_names[index].c_str(), 1,
                                 static_cast<int>(index), 1, &data);
        JS_FreeValue(ctx, data);
        if (JS_IsException(function)) {
            JS_FreeValue(ctx, facade);
            return JS_EXCEPTION;
        }
        if (JS_FreezeObject(ctx, function) < 0) {
            JS_FreeValue(ctx, function);
            JS_FreeValue(ctx, facade);
            return JS_EXCEPTION;
        }
        if (JS_SetPropertyStr(ctx, facade, table.method_names[index].c_str(), function) < 0) {
            JS_FreeValue(ctx, facade);
            return JS_EXCEPTION;
        }
    }
    if (JS_FreezeObject(ctx, facade) < 0) {
        JS_FreeValue(ctx, facade);
        return JS_EXCEPTION;
    }
    return facade;
}

int WorkerRuntime::binding_facade_init(JSContext* ctx, JSModuleDef* module) {
    WorkerRuntime* self = g_worker;
    if (self == NULL) {
        return -1;
    }
    const JSAtom name_atom = JS_GetModuleName(ctx, module);
    const char* name = JS_AtomToCString(ctx, name_atom);
    if (name == NULL) {
        return -1;
    }
    const std::string module_name(name);
    JS_FreeCString(ctx, name);
    JS_FreeAtom(ctx, name_atom);
    if (module_name.compare(0, 18, "workerlet:binding/") != 0) {
        return -1;
    }
    const std::string binding_id = module_name.substr(18);
    const std::map<std::string, size_t>::const_iterator found =
        self->binding_table_index_.find(binding_id);
    if (found == self->binding_table_index_.end()) {
        return -1;
    }
    JSValue facade = self->build_binding_facade(ctx, found->second);
    if (JS_IsException(facade)) {
        return -1;
    }
    if (JS_SetModuleExport(ctx, module, "default", facade) < 0) {
        return -1;
    }
    return 0;
}

uint64_t WorkerRuntime::allocate_binding_call_id() {
    return binding_call_id_allocator_.allocate_ordinary(
        pending_binding_calls_.size(),
        [this](uint64_t id) { return pending_binding_calls_.count(id) != 0; });
}

uint64_t WorkerRuntime::allocate_synth_cdp_call_id() {
    return binding_call_id_allocator_.allocate_synth(
        active_synth_eval_scopes_.size(),
        [this](uint64_t id) { return active_synth_eval_scopes_.count(id) != 0; });
}

JSValue WorkerRuntime::binding_facade_call(JSContext* ctx, JSValueConst this_val, int argc,
                                           JSValueConst* argv, int magic, JSValueConst* func_data) {
    (void)this_val;
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return JS_ThrowInternalError(ctx, "worker is not available");
    }
    int table_index = -1;
    if (JS_ToInt32(ctx, &table_index, func_data[0]) != 0 || table_index < 0 ||
        static_cast<size_t>(table_index) >= self->binding_tables_.size()) {
        return JS_ThrowInternalError(ctx, "binding facade is corrupt");
    }
    const size_t method_index = static_cast<size_t>(magic);
    const BindingRuntimeMethodTable& table = self->binding_tables_[table_index];
    if (method_index >= table.method_names.size()) {
        return JS_ThrowInternalError(ctx, "binding method is corrupt");
    }

    // §2.4: calls require an active request context; anything else
    // resolves to a rejected promise.
    RequestToken* token = self->require_active_request(ctx, 0, false, true);
    if (token == NULL) {
        JSValue error = JS_NewError(ctx);
        JS_DefinePropertyValueStr(ctx, error, "message",
                                  JS_NewString(ctx, "binding calls require an active request"),
                                  JS_PROP_C_W_E);
        return rejected_promise(ctx, error);
    }
    return self->enqueue_binding_rpc_call(ctx, token, static_cast<size_t>(table_index), 0, 0,
                                          table.method_names[method_index], argc, argv);
}

JSValue WorkerRuntime::enqueue_binding_rpc_call(JSContext* ctx, RequestToken* token,
                                                size_t table_index, uint64_t handle_id,
                                                uint64_t lease_deadline_ns,
                                                const std::string& method_name, int argc,
                                                JSValueConst* argv) {
    // U1: Reject new Binding calls once an HTTP request has timed out, been
    // canceled, or finished its response (`responses_` erased or marked
    // `kFailurePending`). Otherwise a continuation resuming inside
    // `expire_requests()`/`cancel_request()` could enqueue an orphan call
    // with `deadline_ns == 0` that keeps the RequestToken alive and later
    // triggers `WORKER POISONED: detached resource after response end`.
    const bool is_http_token = (token->connection_id == 0 && token->connection_dial_id == 0);
    const ResponseMap::const_iterator active_resp = responses_.find(token->request_id);
    const bool tail_or_draining =
        !token->terminal && !token->hard_terminated &&
        (token->phase == workerlet::InvocationPhase::kHttpDraining || token->tail_active);
    if (is_http_token &&
        (token->http_failed_hard || (active_resp == responses_.end() && !tail_or_draining) ||
         (active_resp != responses_.end() &&
          active_resp->second.phase == ResponsePhase::kFailurePending))) {
        JSValue error = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception(
                "InvalidStateError", "binding calls require an active request"),
            &user_binding_intrinsics_);
        return rejected_promise(ctx, error);
    }

    const BindingRuntimeMethodTable& table = binding_tables_[table_index];
    // Three-tier quota check precedes options parsing and payload cloning so
    // overflow fails closed before inspecting untrusted inputs.
    workerlet::BindingQuotaError quota_error = workerlet::BindingQuotaError::kOk;
    if (!binding_ledger_.reserve_call(token->request_id, table.id, &quota_error)) {
        JSValue error = JS_NewError(ctx);
        JS_DefinePropertyValueStr(
            ctx, error, "message",
            JS_NewString(ctx, workerlet::binding_quota_error_message(quota_error)), JS_PROP_C_W_E);
        return rejected_promise(ctx, error);
    }

    // Optional second argument: `{ signal?, timeoutMs? }`.
    // F1: `call_options.signal` holds an owned strong reference in `ctx`
    // across input cloning and listener registration; RAII frees it on
    // every exit path.
    workerlet::BindingCallOptions call_options;
    struct CallOptionsGuard {
        JSContext* ctx;
        workerlet::BindingCallOptions* opts;
        ~CallOptionsGuard() { workerlet::free_binding_call_options(ctx, opts); }
    } call_options_guard{ctx, &call_options};
    std::string options_error;
    JSValueConst options_value = argc > 1 ? argv[1] : JS_UNDEFINED;
    if (!workerlet::parse_binding_call_options(ctx, options_value, &user_binding_intrinsics_,
                                               &call_options, &options_error)) {
        binding_ledger_.release_call(token->request_id, table.id);
        JSValue error = workerlet::materialize_remote_error(
            ctx, workerlet::RemoteErrorInfo::make_type_error(options_error),
            &user_binding_intrinsics_);
        return rejected_promise(ctx, error);
    }

    auto reject_with_aborted_signal = [&]() -> JSValue {
        JSValue reason = JS_UNDEFINED;
        workerlet::binding_signal_read_reason(ctx, call_options.signal, &user_binding_intrinsics_,
                                              &reason);
        if (JS_IsUndefined(reason)) {
            reason =
                workerlet::materialize_remote_error(ctx,
                                                    workerlet::RemoteErrorInfo::make_dom_exception(
                                                        "AbortError", "The operation was aborted"),
                                                    &user_binding_intrinsics_);
        }
        return rejected_promise(ctx, reason);
    };

    // Pre-aborted signal fails immediately without cloning input or
    // entering the Binding Runtime.
    if (call_options.has_signal) {
        bool already_aborted = false;
        if (workerlet::binding_signal_is_aborted(ctx, call_options.signal,
                                                 &user_binding_intrinsics_, &already_aborted) &&
            already_aborted) {
            binding_ledger_.release_call(token->request_id, table.id);
            return reject_with_aborted_signal();
        }
    }

    uint64_t call_deadline_ns = token->deadline_ns;
    bool has_custom_timeout = false;
    if (lease_deadline_ns != 0 && (call_deadline_ns == 0 || lease_deadline_ns < call_deadline_ns)) {
        call_deadline_ns = lease_deadline_ns;
        has_custom_timeout = true;
    }
    if (call_options.has_timeout_ms) {
        if (call_options.timeout_ms == 0) {
            binding_ledger_.release_call(token->request_id, table.id);
            JSValue error =
                workerlet::materialize_remote_error(ctx,
                                                    workerlet::RemoteErrorInfo::make_dom_exception(
                                                        "TimeoutError", "binding call timed out"),
                                                    &user_binding_intrinsics_);
            return rejected_promise(ctx, error);
        }
        const uint64_t now_ns = uv_hrtime();
        const uint64_t delta_ns = call_options.timeout_ms * UINT64_C(1000000);
        const uint64_t tightened = ((std::numeric_limits<uint64_t>::max)() - now_ns >= delta_ns)
                                       ? (now_ns + delta_ns)
                                       : (std::numeric_limits<uint64_t>::max)();
        if (call_deadline_ns == 0 || tightened < call_deadline_ns) {
            call_deadline_ns = tightened;
            has_custom_timeout = true;
        }
    }

    // §5.3 + Binding RPC v2 (M4B/M4C/M4D/R2): reserve the queued RPC frame
    // slot upfront and charge payload bytes incrementally during cloning so
    // native retention never exceeds 3-tier byte caps even mid-clone.
    if (!binding_ledger_.reserve_frame(token->request_id, table.id, 0, &quota_error)) {
        binding_ledger_.release_call(token->request_id, table.id);
        JSValue error = JS_NewError(ctx);
        JS_DefinePropertyValueStr(
            ctx, error, "message",
            JS_NewString(ctx, workerlet::binding_quota_error_message(quota_error)), JS_PROP_C_W_E);
        return rejected_promise(ctx, error);
    }

    workerlet::NeutralValue input;
    std::string clone_error;
    JSValueConst input_value = argc > 0 ? argv[0] : JS_UNDEFINED;
    BindingCloneContext clone_ctx;
    clone_ctx.self = this;
    clone_ctx.request_id = token->request_id;
    clone_ctx.owner_generation = io_context_identity(token);
    clone_ctx.binding_id = table.id;
    clone_ctx.table_index = table_index;
    clone_ctx.side = workerlet::BindingStreamSide::kUser;
    clone_ctx.reserve_ledger_bytes = true;
    workerlet::BindingCloneHooks clone_hooks;
    clone_hooks.try_capture = try_capture_binding_object;
    clone_hooks.reserve_bytes = reserve_binding_clone_bytes;
    clone_hooks.opaque = &clone_ctx;
    if (!workerlet::neutral_from_js_ex(ctx, input_value, &input, &clone_error, &clone_hooks)) {
        rollback_opened_proxies(clone_ctx);
        binding_ledger_.release_frame(token->request_id, table.id, 0);
        binding_ledger_.release_call(token->request_id, table.id);
        const char* invalid_prefix = "InvalidStateError: ";
        if (clone_error.compare(0, std::strlen(invalid_prefix), invalid_prefix) == 0) {
            JSValue error = workerlet::materialize_remote_error(
                ctx,
                workerlet::RemoteErrorInfo::make_dom_exception(
                    "InvalidStateError", clone_error.substr(std::strlen(invalid_prefix))),
                &user_binding_intrinsics_);
            return rejected_promise(ctx, error);
        }
        JSValue error = JS_NewError(ctx);
        JS_DefinePropertyValueStr(ctx, error, "message", JS_NewString(ctx, clone_error.c_str()),
                                  JS_PROP_C_W_E);
        return rejected_promise(ctx, error);
    }

    // F1: Re-check abort state after input cloning (which may invoke JS
    // bridge helpers) so an abort occurring during clone is never lost.
    if (call_options.has_signal) {
        bool aborted_during_clone = false;
        if (workerlet::binding_signal_is_aborted(
                ctx, call_options.signal, &user_binding_intrinsics_, &aborted_during_clone) &&
            aborted_during_clone) {
            rollback_opened_proxies(clone_ctx);
            binding_ledger_.release_frame(token->request_id, table.id, 0);
            binding_ledger_.release_call(token->request_id, table.id);
            return reject_with_aborted_signal();
        }
    }

    // Transfer incrementally reserved clone bytes into the pending call
    // frame ownership (released on dispatch materialization or cancel).
    const size_t input_bytes = clone_ctx.reserved_bytes;
    clone_ctx.reserved_bytes = 0;

    if (!token->promise_creation_scope) {
        token->promise_creation_scope = new (std::nothrow) PromiseCreationScope(token);
        if (!token->promise_creation_scope) {
            binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
            rollback_opened_proxies(clone_ctx);
            binding_ledger_.release_call(token->request_id, table.id);
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
        rollback_opened_proxies(clone_ctx);
        binding_ledger_.release_call(token->request_id, table.id);
        return promise;
    }

    const uint64_t call_id = allocate_binding_call_id();
    if (call_id == 0) {
        binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
        rollback_opened_proxies(clone_ctx);
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, promise);
        binding_ledger_.release_call(token->request_id, table.id);
        return JS_ThrowInternalError(ctx, "binding call id space is exhausted");
    }

    PendingBindingCall call;
    call.binding_id = table.id;
    call.table_index = table_index;
    call.handle_id = handle_id;
    call.method = method_name;
    call.input = std::move(input);
    call.input_accounted_bytes = input_bytes;
    call.input_frame_reserved = true;
    call.request_id = token->request_id;
    call.owner_generation = io_context_identity(token);
    call.deadline_ns = call_deadline_ns;
    call.has_custom_timeout = has_custom_timeout;
    call.user_resolve = resolving[0];
    call.user_reject = resolving[1];
    call.abort_controller = new_binding_abort_controller(table);
    call.owner_scope = token->promise_creation_scope;
    ++call.owner_scope->refs;
    call.call_scope = new (std::nothrow) BindingCallScope(table.id, token->request_id, call_id,
                                                          on_binding_scope_final_release, this);
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    if (inspector_app_step_into_request_id_ != 0 &&
        inspector_app_step_into_request_id_ == token->request_id) {
        call.step_into_binding = true;
        inspector_app_step_into_request_id_ = 0;
    }
#endif

    if (call_options.has_signal) {
        JSValue call_id_js = workerlet::binding_call_id_to_js(ctx, call_id);
        JSValue listener = JS_NewCFunctionData2(ctx, on_user_binding_call_abort, "onBindingAbort",
                                                0, 0, 1, &call_id_js);
        JS_FreeValue(ctx, call_id_js);
        if (JS_IsException(listener) ||
            !workerlet::binding_signal_add_abort_listener(ctx, call_options.signal, listener,
                                                          &user_binding_intrinsics_)) {
            if (JS_IsException(listener)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, listener);
            }
            rollback_opened_proxies(clone_ctx);
            self_finish_binding_call(call);
            JS_FreeValue(ctx, promise);
            binding_ledger_.release_call(token->request_id, table.id);
            return JS_ThrowInternalError(ctx, "failed to attach binding call abort listener");
        }
        call.user_signal = JS_DupValue(ctx, call_options.signal);
        call.user_abort_listener = listener;
        // F1: Final abort re-check after listener registration so no race
        // window exists before the call enters the scheduler queue.
        bool aborted_after_attach = false;
        if (workerlet::binding_signal_is_aborted(
                ctx, call_options.signal, &user_binding_intrinsics_, &aborted_after_attach) &&
            aborted_after_attach) {
            rollback_opened_proxies(clone_ctx);
            self_finish_binding_call(call);
            JS_FreeValue(ctx, promise);
            binding_ledger_.release_call(token->request_id, table.id);
            return reject_with_aborted_signal();
        }
    }

    // U2: Two-phase atomic HTTP inline-body commit:
    // Phase 1 prepares the shared commit token and all terminal consumed
    // streams BEFORE changing any observable source Request/Response state
    // or enqueueing.
    std::string commit_err;
    if (!prepare_opened_proxies(clone_ctx, &commit_err)) {
        rollback_opened_proxies(clone_ctx);
        self_finish_binding_call(call);
        JS_FreeValue(ctx, promise);
        binding_ledger_.release_call(token->request_id, table.id);
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_error(
                commit_err.empty() ? "failed to prepare HTTP body consumption" : commit_err),
            &user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    auto inserted = pending_binding_calls_.emplace(call_id, std::move(call));
    binding_scheduler_.enqueue_call(table_index, call_id);
    // Phase 2 publishes the prepared batch in a single native property store,
    // then runs best-effort retryable eager sync; only missing commit state
    // or native publication failure cancels the queued call and rejects.
    if (!commit_opened_proxies(clone_ctx, &commit_err)) {
        binding_scheduler_.cancel_call(table_index, call_id);
        rollback_opened_proxies(clone_ctx);
        finish_binding_call(inserted.first);
        JS_FreeValue(ctx, promise);
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_error(
                commit_err.empty() ? "failed to commit HTTP body consumption" : commit_err),
            &user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    ensure_deadline_timer_armed();
    return promise;
}

void WorkerRuntime::binding_handle_stub_finalizer(JSRuntime*, JSValue val) {
    WorkerRuntime* worker = g_worker;
    if (worker == NULL || worker->binding_handle_stub_class_id_ == 0) {
        return;
    }
    BindingHandleStubOpaque* op = static_cast<BindingHandleStubOpaque*>(
        JS_GetOpaque(val, worker->binding_handle_stub_class_id_));
    if (op == NULL) {
        return;
    }
    const uint64_t handle_id = op->handle_id;
    delete op;
    JS_SetOpaque(val, NULL);
    // Never invoke JS from a finalizer: only enqueue async disposal when
    // the worker is live and not tearing down runtimes.
    if (!worker->shutting_down_ && !worker->destroying_runtimes_) {
        worker->enqueue_handle_disposal(handle_id);
    }
}

void WorkerRuntime::enqueue_handle_disposal(uint64_t handle_id) {
    if (handle_id == 0 || shutting_down_ || destroying_runtimes_) {
        return;
    }
    if (binding_handles_.find(handle_id) == NULL && active_binding_handles_.count(handle_id) == 0) {
        return;
    }
    if (pending_handle_disposal_set_.insert(handle_id).second) {
        pending_handle_disposals_.push_back(handle_id);
    }
    binding_scheduler_.wake();
}

// F2: Single bounded (100 ms interrupt-enforced) entry point shared by
// explicit handle disposal, lease expiry, GC disposal, and late-result
// cleanup so runaway Binding cleanup can never monopolize the worker.
void WorkerRuntime::run_bounded_binding_disposal(size_t table_index, uint64_t owner_request_id,
                                                 JSValueConst dispose_fn, JSValueConst arg_val,
                                                 const char* poison_msg) {
    if (shutting_down_ || destroying_runtimes_ || poisoned_ ||
        table_index >= binding_tables_.size()) {
        return;
    }
    const BindingRuntimeMethodTable& table = binding_tables_[table_index];
    if (table.ctx == NULL || !JS_IsFunction(table.ctx, dispose_fn) || !JS_IsObject(arg_val)) {
        return;
    }
    BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_, table.id,
                                      owner_request_id);
    const bool prev_interrupted = binding_disposal_state_.interrupted;
    const uint64_t prev_deadline = binding_disposal_state_.enter_scope(uv_hrtime());
    JSValue arg = JS_DupValue(table.ctx, arg_val);
    JSValue ret = JS_Call(table.ctx, dispose_fn, JS_UNDEFINED, 1, &arg);
    const bool interrupted = binding_disposal_state_.leave_async(prev_deadline);
    if (prev_interrupted || interrupted) {
        binding_disposal_state_.interrupted = true;
    }
    JS_FreeValue(table.ctx, arg);
    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(table.ctx);
        JS_FreeValue(table.ctx, exc);
    } else {
        JS_FreeValue(table.ctx, ret);
    }
    flush_unscoped_binding_user_timing_by_index(table_index);
    if (interrupted) {
        enter_poison(poison_msg);
    }
}

void WorkerRuntime::dispose_binding_handle_now(uint64_t handle_id, bool invoke_js_dispose) {
    pending_handle_disposal_set_.erase(handle_id);
    binding_handles_.close_and_erase(handle_id);
    auto it = active_binding_handles_.find(handle_id);
    if (it == active_binding_handles_.end()) {
        return;
    }
    ActiveBindingHandle handle = std::move(it->second);
    active_binding_handles_.erase(it);
    if (handle.table_index >= binding_tables_.size()) {
        return;
    }
    const BindingRuntimeMethodTable& table = binding_tables_[handle.table_index];
    if (table.ctx == NULL) {
        return;
    }
    if (invoke_js_dispose) {
        run_bounded_binding_disposal(handle.table_index, handle.owner_request_id,
                                     table.js_bridge.dispose_rpc_target, handle.target_obj,
                                     "binding handle disposal interrupted");
    }
    for (auto mit = handle.method_fns.begin(); mit != handle.method_fns.end(); ++mit) {
        JS_FreeValue(table.ctx, mit->second);
    }
    handle.method_fns.clear();
    JS_FreeValue(table.ctx, handle.target_obj);
}

bool WorkerRuntime::expire_binding_handles(size_t* control_budget) {
    if (binding_handles_.empty() || control_budget == NULL) {
        return false;
    }
    const std::vector<uint64_t> expired = binding_handles_.collect_expired(uv_hrtime());
    size_t processed = 0;
    for (; processed < expired.size() && *control_budget > 0 && !shutting_down_; ++processed) {
        --(*control_budget);
        binding_handles_.mark_disposed(expired[processed]);
        dispose_binding_handle_now(expired[processed], true);
    }
    return processed < expired.size() && !shutting_down_;
}

bool WorkerRuntime::pump_binding_handle_disposals(size_t* control_budget) {
    if (control_budget == NULL) {
        return false;
    }
    while (*control_budget > 0 && !pending_handle_disposals_.empty() && !shutting_down_) {
        --(*control_budget);
        const uint64_t handle_id = pending_handle_disposals_.front();
        pending_handle_disposals_.pop_front();
        pending_handle_disposal_set_.erase(handle_id);
        dispose_binding_handle_now(handle_id, true);
    }
    return !pending_handle_disposals_.empty() && !shutting_down_;
}

void WorkerRuntime::teardown_binding_handles_for_owner(uint64_t request_id,
                                                       uint64_t owner_generation) {
    const std::vector<uint64_t> ids =
        binding_handles_.collect_for_owner(request_id, owner_generation);
    for (size_t i = 0; i < ids.size(); ++i) {
        dispose_binding_handle_now(ids[i], !shutting_down_ && !poisoned_);
    }
}

void WorkerRuntime::teardown_all_binding_handles_for_request(uint64_t request_id) {
    const std::vector<uint64_t> ids = binding_handles_.collect_for_request(request_id);
    for (size_t i = 0; i < ids.size(); ++i) {
        dispose_binding_handle_now(ids[i], !shutting_down_ && !poisoned_);
    }
}

void WorkerRuntime::teardown_all_binding_handles(bool invoke_js_dispose) {
    const std::vector<uint64_t> ids = binding_handles_.collect_all();
    for (size_t i = 0; i < ids.size(); ++i) {
        dispose_binding_handle_now(ids[i], invoke_js_dispose);
    }
    while (!active_binding_handles_.empty()) {
        dispose_binding_handle_now(active_binding_handles_.begin()->first, false);
    }
    pending_handle_disposals_.clear();
    pending_handle_disposal_set_.clear();
}

JSValue WorkerRuntime::binding_handle_method_call(JSContext* ctx, JSValueConst, int argc,
                                                  JSValueConst* argv, int,
                                                  JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return JS_ThrowInternalError(ctx, "worker is not available");
    }
    uint64_t handle_id = 0;
    if (!workerlet::binding_call_id_from_js(ctx, func_data[0], &handle_id)) {
        return JS_ThrowInternalError(ctx, "binding handle stub is corrupt");
    }
    const char* raw_method = JS_ToCString(ctx, func_data[1]);
    if (raw_method == NULL) {
        return JS_ThrowInternalError(ctx, "binding handle method name is corrupt");
    }
    const std::string method_name(raw_method);
    JS_FreeCString(ctx, raw_method);

    RequestToken* token = self->require_active_request(ctx, 0, false, true);
    if (token == NULL) {
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception(
                "InvalidStateError", "binding handle calls require an active request"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    workerlet::BindingHandleRecord* rec = self->binding_handles_.find(handle_id);
    if (rec == NULL) {
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                           "binding handle is disposed"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    if (rec->owner_request_id != token->request_id) {
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception(
                "InvalidStateError", "Cannot use binding handle outside its owning request"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    if (rec->state != workerlet::BindingHandleState::kActive) {
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                           "binding handle is disposed"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    if (rec->lease_deadline_ns != 0 && uv_hrtime() >= rec->lease_deadline_ns) {
        if (self->binding_handles_.mark_disposed(handle_id)) {
            self->enqueue_handle_disposal(handle_id);
        }
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                           "binding handle lease expired"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    if (!self->binding_handles_.has_method(handle_id, method_name) ||
        rec->table_index >= self->binding_tables_.size()) {
        JSValue err = workerlet::materialize_remote_error(
            ctx,
            workerlet::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                           "binding handle method unavailable"),
            &self->user_binding_intrinsics_);
        return rejected_promise(ctx, err);
    }
    return self->enqueue_binding_rpc_call(ctx, token, rec->table_index, handle_id,
                                          rec->lease_deadline_ns, method_name, argc, argv);
}

JSValue WorkerRuntime::binding_handle_dispose_call(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                   int magic, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
    }
    uint64_t handle_id = 0;
    if (!workerlet::binding_call_id_from_js(ctx, func_data[0], &handle_id)) {
        return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
    }
    workerlet::BindingHandleRecord* rec = self->binding_handles_.find(handle_id);
    if (rec != NULL) {
        RequestToken* token = self->require_active_request(ctx, 0, false, true);
        if (token == NULL || token->request_id != rec->owner_request_id) {
            JSValue err = workerlet::materialize_remote_error(
                ctx,
                workerlet::RemoteErrorInfo::make_dom_exception(
                    "InvalidStateError",
                    "Cannot dispose binding handle outside its owning request"),
                &self->user_binding_intrinsics_);
            if (magic == 1) {
                return rejected_promise(ctx, err);
            }
            return JS_Throw(ctx, err);
        }
        if (self->binding_handles_.mark_disposed(handle_id)) {
            self->enqueue_handle_disposal(handle_id);
        }
    }
    return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
}

// Creates an AbortController inside the target Binding Runtime; cancel
// and deadline abort it, and the call object exposes its signal.
JSValue WorkerRuntime::new_binding_abort_controller(const BindingRuntimeMethodTable& table) {
    if (table.ctx == NULL || !JS_IsConstructor(table.ctx, table.abort_controller_ctor)) {
        return JS_UNDEFINED;
    }
    return JS_CallConstructor(table.ctx, table.abort_controller_ctor, 0, NULL);
}

JSValue WorkerRuntime::binding_abort_signal(const BindingRuntimeMethodTable& table,
                                            JSValueConst controller) {
    JSContext* ctx = table.ctx;
    // Invoke the intrinsic AbortController.prototype.signal getter captured
    // before any Binding package evaluates so a package cannot replace the
    // prototype getter and execute code inside the RPC setup path.
    if (ctx == NULL || !JS_IsFunction(ctx, table.abort_signal_getter)) {
        return JS_EXCEPTION;
    }
    return JS_Call(ctx, table.abort_signal_getter, controller, 0, NULL);
}

void WorkerRuntime::abort_binding_controller(PendingBindingCall& call, bool use_custom_reason) {
    if (call.call_scope) {
        call.call_scope->cancelled = true;
    }
    if (call.table_index >= binding_tables_.size() || JS_IsUndefined(call.abort_controller)) {
        return;
    }
    const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
    if (table.ctx == NULL) {
        return;
    }
    // AbortSignal listeners run synchronously. They are Binding code and
    // may close owned sockets/files, so restore the same immutable owner
    // token and per-call timing scope used by the original dispatch.
    BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                      current_binding_call_scope_, call.binding_id, call.request_id,
                                      call.call_scope);
    JSValue ignored = JS_UNDEFINED;
    if (use_custom_reason) {
        JSValue reason =
            workerlet::materialize_abort_reason(table.ctx, call.cancel_reason, &table.intrinsics);
        if (JS_IsException(reason)) {
            JSValue exc = JS_GetException(table.ctx);
            JS_FreeValue(table.ctx, exc);
            ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 0, NULL);
        } else {
            ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 1, &reason);
            JS_FreeValue(table.ctx, reason);
        }
    } else {
        ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 0, NULL);
    }
    if (JS_IsException(ignored)) {
        JSValue exception = JS_GetException(table.ctx);
        JS_FreeValue(table.ctx, exception);
    }
    JS_FreeValue(table.ctx, ignored);
}

// Invoked inside the Binding Runtime when a Promise for an already
// canceled/expired call fulfills late. Runs under the same 100 ms bounded
// disposal interrupt window as explicit handle disposal (F2).
void WorkerRuntime::dispose_late_binding_result(JSContext* binding_ctx, JSValueConst value) {
    if (binding_ctx == NULL || !JS_IsObject(value)) {
        return;
    }
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (binding_tables_[i].ctx == binding_ctx) {
            run_bounded_binding_disposal(i, current_binding_request_id_,
                                         binding_tables_[i].js_bridge.dispose_late_value, value,
                                         "binding late-result disposal interrupted");
            return;
        }
    }
}

bool WorkerRuntime::is_pending_consume_target(const BindingCloneContext* cctx, JSValueConst value) {
    return cctx != NULL && cctx->consume_batch.contains(value);
}

bool WorkerRuntime::reserve_binding_clone_bytes(size_t delta, std::string* error, void* opaque) {
    BindingCloneContext* cctx = static_cast<BindingCloneContext*>(opaque);
    if (delta == 0 || cctx == NULL || cctx->self == NULL || !cctx->reserve_ledger_bytes) {
        return true;
    }
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    if (!cctx->self->binding_ledger_.reserve_bytes(cctx->request_id, cctx->binding_id, delta,
                                                   &qerr)) {
        if (error != NULL) {
            *error = workerlet::binding_quota_error_message(qerr);
        }
        return false;
    }
    cctx->reserved_bytes += delta;
    return true;
}

bool WorkerRuntime::read_js_string_prop(JSContext* ctx, JSValueConst obj, const char* name,
                                        std::string* out) {
    JSValue val = JS_GetPropertyStr(ctx, obj, name);
    if (JS_IsException(val)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        return false;
    }
    if (!JS_IsString(val)) {
        JS_FreeValue(ctx, val);
        return false;
    }
    size_t len = 0;
    const char* s = JS_ToCStringLen(ctx, &len, val);
    if (s == NULL) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, val);
        return false;
    }
    out->assign(s, len);
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, val);
    return true;
}

JSValue WorkerRuntime::make_js_flat_headers(
    JSContext* ctx, const std::vector<std::pair<std::string, std::string>>& headers) {
    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) {
        return arr;
    }
    uint32_t idx = 0;
    for (size_t i = 0; i < headers.size(); ++i) {
        JSValue k = JS_NewStringLen(ctx, headers[i].first.data(), headers[i].first.size());
        JSValue v = JS_NewStringLen(ctx, headers[i].second.data(), headers[i].second.size());
        if (JS_IsException(k) || JS_IsException(v) ||
            JS_SetPropertyUint32(ctx, arr, idx++, k) < 0 ||
            JS_SetPropertyUint32(ctx, arr, idx++, v) < 0) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
    }
    return arr;
}

uint64_t WorkerRuntime::allocate_signal_bridge_id() {
    for (size_t probe = 0; probe <= active_signal_bridges_.size(); ++probe) {
        const uint64_t id = next_signal_bridge_id_++;
        if (next_signal_bridge_id_ == 0)
            next_signal_bridge_id_ = 1;
        if (id != 0 && active_signal_bridges_.count(id) == 0) {
            return id;
        }
    }
    return 0;
}

JSValue WorkerRuntime::on_binding_request_signal_abort(JSContext* ctx, JSValueConst, int,
                                                       JSValueConst*, int,
                                                       JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t bridge_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &bridge_id)) {
        return JS_UNDEFINED;
    }
    auto it = self->active_signal_bridges_.find(bridge_id);
    if (it == self->active_signal_bridges_.end() || it->second.aborted) {
        return JS_UNDEFINED;
    }
    ActiveBindingSignalBridge& sb = it->second;
    const workerlet::BindingRpcIntrinsics* intr =
        (sb.source_side == workerlet::BindingStreamSide::kUser)
            ? &self->user_binding_intrinsics_
            : (sb.table_index < self->binding_tables_.size()
                   ? &self->binding_tables_[sb.table_index].intrinsics
                   : NULL);
    JSValue reason_val = JS_UNDEFINED;
    workerlet::binding_signal_read_reason(ctx, sb.source_signal, intr, &reason_val);
    workerlet::capture_abort_reason(ctx, reason_val, intr, &sb.reason);
    JS_FreeValue(ctx, reason_val);
    sb.aborted = true;
    sb.abort_pending = true;
    self->signal_work_queue_.push_back(bridge_id);
    self->binding_scheduler_.wake();
    return JS_UNDEFINED;
}

void WorkerRuntime::teardown_signal_bridge(uint64_t bridge_id) {
    auto it = active_signal_bridges_.find(bridge_id);
    if (it == active_signal_bridges_.end()) {
        return;
    }
    ActiveBindingSignalBridge sb = std::move(it->second);
    active_signal_bridges_.erase(it);
    JSContext* src_ctx =
        (sb.source_side == workerlet::BindingStreamSide::kUser)
            ? ctx_
            : (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                       : NULL);
    JSContext* dst_ctx =
        (sb.source_side == workerlet::BindingStreamSide::kUser)
            ? (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx : NULL)
            : ctx_;
    const workerlet::BindingRpcIntrinsics* src_intr =
        (sb.source_side == workerlet::BindingStreamSide::kUser)
            ? &user_binding_intrinsics_
            : (sb.table_index < binding_tables_.size() ? &binding_tables_[sb.table_index].intrinsics
                                                       : NULL);
    if (src_ctx != NULL) {
        if (!JS_IsUndefined(sb.source_signal) && !JS_IsUndefined(sb.source_listener)) {
            workerlet::binding_signal_remove_abort_listener(src_ctx, sb.source_signal,
                                                            sb.source_listener, src_intr);
        }
        JS_FreeValue(src_ctx, sb.source_listener);
        JS_FreeValue(src_ctx, sb.source_signal);
    }
    if (dst_ctx != NULL) {
        JS_FreeValue(dst_ctx, sb.target_controller);
    }
}

bool WorkerRuntime::pump_binding_signal_bridges(size_t* control_budget) {
    if (control_budget == NULL) {
        return false;
    }
    while (*control_budget > 0 && !signal_work_queue_.empty() && !shutting_down_) {
        --(*control_budget);
        const uint64_t bridge_id = signal_work_queue_.front();
        signal_work_queue_.pop_front();
        auto it = active_signal_bridges_.find(bridge_id);
        if (it == active_signal_bridges_.end() || !it->second.abort_pending) {
            continue;
        }
        ActiveBindingSignalBridge& sb = it->second;
        sb.abort_pending = false;
        const workerlet::BindingStreamSide dst_side =
            (sb.source_side == workerlet::BindingStreamSide::kUser)
                ? workerlet::BindingStreamSide::kBinding
                : workerlet::BindingStreamSide::kUser;
        JSContext* dst_ctx =
            (dst_side == workerlet::BindingStreamSide::kUser)
                ? ctx_
                : (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                           : NULL);
        const workerlet::BindingRpcIntrinsics* dst_intr =
            (dst_side == workerlet::BindingStreamSide::kUser)
                ? &user_binding_intrinsics_
                : (sb.table_index < binding_tables_.size()
                       ? &binding_tables_[sb.table_index].intrinsics
                       : NULL);
        if (dst_ctx != NULL && JS_IsObject(sb.target_controller)) {
            auto fire = [&]() {
                JSValue reason = workerlet::materialize_abort_reason(dst_ctx, sb.reason, dst_intr);
                if (JS_IsException(reason)) {
                    JSValue exc = JS_GetException(dst_ctx);
                    JS_FreeValue(dst_ctx, exc);
                    call_js_method_ignore(dst_ctx, sb.target_controller, "abort", 0, NULL);
                } else {
                    call_js_method_ignore(dst_ctx, sb.target_controller, "abort", 1, &reason);
                    JS_FreeValue(dst_ctx, reason);
                }
            };
            run_in_stream_side(dst_side, sb.owner_binding_id, sb.owner_request_id,
                               sb.owner_generation, fire);
            teardown_signal_bridge(bridge_id);
        } else {
            // F6: Target proxy controller has not materialized yet (call is
            // still queued). Detach source listener now, but retain
            // `sb.aborted == true` and `sb.reason` until target
            // materialization delivers the abort once (or request/call
            // teardown cleans it up).
            JSContext* src_ctx =
                (sb.source_side == workerlet::BindingStreamSide::kUser)
                    ? ctx_
                    : (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                               : NULL);
            const workerlet::BindingRpcIntrinsics* src_intr =
                (sb.source_side == workerlet::BindingStreamSide::kUser)
                    ? &user_binding_intrinsics_
                    : (sb.table_index < binding_tables_.size()
                           ? &binding_tables_[sb.table_index].intrinsics
                           : NULL);
            if (src_ctx != NULL) {
                if (!JS_IsUndefined(sb.source_signal) && !JS_IsUndefined(sb.source_listener)) {
                    workerlet::binding_signal_remove_abort_listener(src_ctx, sb.source_signal,
                                                                    sb.source_listener, src_intr);
                }
                JS_FreeValue(src_ctx, sb.source_listener);
                sb.source_listener = JS_UNDEFINED;
                JS_FreeValue(src_ctx, sb.source_signal);
                sb.source_signal = JS_UNDEFINED;
            }
        }
    }
    return !signal_work_queue_.empty() && !shutting_down_;
}

JSContext* WorkerRuntime::stream_side_ctx(const workerlet::BindingStreamRecord& rec,
                                          workerlet::BindingStreamSide side) const {
    if (side == workerlet::BindingStreamSide::kUser) {
        return ctx_;
    }
    return rec.table_index < binding_tables_.size() ? binding_tables_[rec.table_index].ctx : NULL;
}

const WorkerRuntime::BindingJsBridge*
WorkerRuntime::stream_side_bridge(const workerlet::BindingStreamRecord& rec,
                                  workerlet::BindingStreamSide side) const {
    if (side == workerlet::BindingStreamSide::kUser) {
        return &user_binding_bridge_;
    }
    return rec.table_index < binding_tables_.size() ? &binding_tables_[rec.table_index].js_bridge
                                                    : NULL;
}

const workerlet::BindingRpcIntrinsics*
WorkerRuntime::stream_side_intrinsics(const workerlet::BindingStreamRecord& rec,
                                      workerlet::BindingStreamSide side) const {
    if (side == workerlet::BindingStreamSide::kUser) {
        return &user_binding_intrinsics_;
    }
    return rec.table_index < binding_tables_.size() ? &binding_tables_[rec.table_index].intrinsics
                                                    : NULL;
}

void WorkerRuntime::schedule_stream_work(uint64_t stream_id) {
    if (stream_id == 0 || shutting_down_) {
        return;
    }
    if (stream_work_set_.insert(stream_id).second) {
        stream_work_queue_.push_back(stream_id);
    }
    binding_scheduler_.wake();
}

JSValue WorkerRuntime::resolved_undefined_promise(JSContext* ctx) {
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JSValue undef = JS_UNDEFINED;
    JSValue ignored = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &undef);
    JS_FreeValue(ctx, ignored);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return promise;
}

void WorkerRuntime::call_js_method_ignore(JSContext* ctx, JSValueConst obj, const char* name,
                                          int argc, JSValueConst* argv) {
    if (ctx == NULL || !JS_IsObject(obj)) {
        return;
    }
    JSValue fn = JS_GetPropertyStr(ctx, obj, name);
    if (JS_IsException(fn)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        return;
    }
    if (JS_IsFunction(ctx, fn)) {
        JSValue ret = JS_Call(ctx, fn, obj, argc, argv);
        if (JS_IsException(ret)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else {
            JS_FreeValue(ctx, ret);
        }
    }
    JS_FreeValue(ctx, fn);
}

void WorkerRuntime::settle_and_clear_promise(JSContext* ctx, JSValue* resolve_slot,
                                             JSValue* reject_slot, bool is_reject,
                                             JSValueConst arg) {
    if (ctx == NULL) {
        return;
    }
    JSValue fn = is_reject ? *reject_slot : *resolve_slot;
    JSValue other = is_reject ? *resolve_slot : *reject_slot;
    *resolve_slot = JS_UNDEFINED;
    *reject_slot = JS_UNDEFINED;
    JS_FreeValue(ctx, other);
    if (JS_IsFunction(ctx, fn)) {
        JSValue val = JS_DupValue(ctx, arg);
        JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, &val);
        JS_FreeValue(ctx, val);
        if (JS_IsException(ret)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else {
            JS_FreeValue(ctx, ret);
        }
    }
    JS_FreeValue(ctx, fn);
}

// F4: Synchronous native owner predicate invoked by User-side stream proxy
// guards BEFORE js/streams.js mutates stream, reader, writer, or controller
// state.
JSValue WorkerRuntime::js_binding_stream_check_owner(JSContext* ctx, JSValueConst, int,
                                                     JSValueConst*, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t owner_request_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &owner_request_id)) {
        return JS_FALSE;
    }
    if (ctx != self->ctx_) {
        return JS_TRUE;
    }
    RequestToken* token = self->require_active_request(ctx, 0, false, true);
    if (JS_HasException(ctx)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        return JS_FALSE;
    }
    return (token != NULL && token->request_id == owner_request_id) ? JS_TRUE : JS_FALSE;
}

bool WorkerRuntime::verify_user_stream_owner(JSContext* ctx,
                                             const workerlet::BindingStreamRecord& rec,
                                             JSValue* out_rejection) {
    if (ctx != ctx_) {
        return true;
    }
    RequestToken* token = require_active_request(ctx, 0, false, true);
    if (token != NULL && token->request_id == rec.owner_request_id) {
        return true;
    }
    JSValue err = workerlet::materialize_remote_error(
        ctx,
        workerlet::RemoteErrorInfo::make_dom_exception(
            "InvalidStateError", "Cannot use Binding stream proxy outside its owning request"),
        &user_binding_intrinsics_);
    *out_rejection = rejected_promise(ctx, err);
    return false;
}

workerlet::BindingCloneHookResult
WorkerRuntime::try_capture_binding_object(JSContext* ctx, JSValueConst value,
                                          workerlet::NeutralValue* out, std::string* error,
                                          void* opaque) {
    BindingCloneContext* cctx = static_cast<BindingCloneContext*>(opaque);
    if (cctx == NULL || cctx->self == NULL) {
        return workerlet::BindingCloneHookResult::kUnhandled;
    }
    WorkerRuntime* self = cctx->self;
    const BindingJsBridge* bridge = (cctx->side == workerlet::BindingStreamSide::kUser)
                                        ? &self->user_binding_bridge_
                                        : (cctx->table_index < self->binding_tables_.size()
                                               ? &self->binding_tables_[cctx->table_index].js_bridge
                                               : NULL);
    if (bridge == NULL) {
        return workerlet::BindingCloneHookResult::kUnhandled;
    }
    // Internal stream/HTTP brand checks execute precompiled bootstrap JS
    // (including intentional caught TypeErrors for non-stream objects) and
    // must never pause stepping or pause-on-caught-exceptions.
    InspectorSkipPausesGuard skip_pauses(ctx);

    // 1. ReadableStream transfer check (brand + unlocked + undisturbed).
    if (JS_IsFunction(ctx, bridge->check_readable_transferable)) {
        JSValue arg = JS_DupValue(ctx, value);
        JSValue rc = JS_Call(ctx, bridge->check_readable_transferable, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(rc)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else {
            int32_t status = -1;
            JS_ToInt32(ctx, &status, rc);
            JS_FreeValue(ctx, rc);
            if (status == 1) {
                if (error != NULL)
                    *error = "ReadableStream is locked";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 2) {
                if (error != NULL)
                    *error = "ReadableStream is disturbed or errored";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 3) {
                if (error != NULL)
                    *error = "InvalidStateError: Cannot transfer Binding stream proxy outside "
                             "its owning request";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 0) {
                if (!reserve_binding_clone_bytes(16, error, opaque)) {
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                uint64_t stream_id = 0;
                workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
                if (!self->binding_streams_.open_stream(
                        workerlet::BindingStreamKind::kReadable, cctx->side, cctx->request_id,
                        cctx->binding_id, cctx->table_index, &stream_id, &qerr,
                        workerlet::kBindingStreamInitialCreditBytes, cctx->owner_generation)) {
                    if (error != NULL)
                        *error = workerlet::binding_quota_error_message(qerr);
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                JSValue id_js = workerlet::binding_call_id_to_js(ctx, stream_id);
                JSValue on_chunk = JS_NewCFunctionData2(ctx, on_binding_readable_chunk,
                                                        "onStreamChunk", 1, 0, 1, &id_js);
                JSValue on_end = JS_NewCFunctionData2(ctx, on_binding_readable_end, "onStreamEnd",
                                                      0, 0, 1, &id_js);
                JSValue on_err = JS_NewCFunctionData2(ctx, on_binding_readable_error,
                                                      "onStreamError", 1, 0, 1, &id_js);
                JS_FreeValue(ctx, id_js);
                if (JS_IsException(on_chunk) || JS_IsException(on_end) || JS_IsException(on_err)) {
                    JS_FreeValue(ctx, on_chunk);
                    JS_FreeValue(ctx, on_end);
                    JS_FreeValue(ctx, on_err);
                    self->binding_streams_.close_and_erase(stream_id);
                    if (error != NULL)
                        *error = "failed to allocate stream callbacks";
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                JSValue args[4] = {JS_DupValue(ctx, value), on_chunk, on_end, on_err};
                JSValue src_handle =
                    JS_Call(ctx, bridge->attach_readable_source, JS_UNDEFINED, 4, args);
                JS_FreeValue(ctx, args[0]);
                if (JS_IsException(src_handle) || !JS_IsObject(src_handle)) {
                    if (JS_IsException(src_handle)) {
                        JSValue exc = JS_GetException(ctx);
                        JS_FreeValue(ctx, exc);
                    } else {
                        JS_FreeValue(ctx, src_handle);
                    }
                    JS_FreeValue(ctx, on_chunk);
                    JS_FreeValue(ctx, on_end);
                    JS_FreeValue(ctx, on_err);
                    self->binding_streams_.close_and_erase(stream_id);
                    if (error != NULL)
                        *error = "failed to lock ReadableStream source";
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                ActiveBindingStream ep;
                ep.readable_source = src_handle;
                ep.on_chunk_cb = on_chunk;
                ep.on_end_cb = on_end;
                ep.on_error_cb = on_err;
                self->active_binding_streams_.emplace(stream_id, std::move(ep));
                cctx->opened_streams.push_back(stream_id);
                out->kind = workerlet::NeutralValue::Kind::kReadableStreamProxy;
                out->stream_id = stream_id;
                return workerlet::BindingCloneHookResult::kCaptured;
            }
        }
    }

    // 2. WritableStream transfer check (brand + unlocked + writable).
    if (JS_IsFunction(ctx, bridge->check_writable_transferable)) {
        JSValue arg = JS_DupValue(ctx, value);
        JSValue rc = JS_Call(ctx, bridge->check_writable_transferable, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(rc)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else {
            int32_t status = -1;
            JS_ToInt32(ctx, &status, rc);
            JS_FreeValue(ctx, rc);
            if (status == 1) {
                if (error != NULL)
                    *error = "WritableStream is locked";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 2) {
                if (error != NULL)
                    *error = "WritableStream is closed or errored";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 3) {
                if (error != NULL)
                    *error = "InvalidStateError: Cannot transfer Binding stream proxy outside "
                             "its owning request";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (status == 0) {
                if (!reserve_binding_clone_bytes(16, error, opaque)) {
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                // For WritableStream, the transferring side owns the sink
                // (consumer) while the receiving side gets the writer proxy
                // (producer).
                const workerlet::BindingStreamSide producer_side =
                    (cctx->side == workerlet::BindingStreamSide::kUser)
                        ? workerlet::BindingStreamSide::kBinding
                        : workerlet::BindingStreamSide::kUser;
                uint64_t stream_id = 0;
                workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
                if (!self->binding_streams_.open_stream(
                        workerlet::BindingStreamKind::kWritable, producer_side, cctx->request_id,
                        cctx->binding_id, cctx->table_index, &stream_id, &qerr,
                        workerlet::kBindingStreamInitialCreditBytes, cctx->owner_generation)) {
                    if (error != NULL)
                        *error = workerlet::binding_quota_error_message(qerr);
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                JSValue id_js = workerlet::binding_call_id_to_js(ctx, stream_id);
                JSValue on_wdone = JS_NewCFunctionData2(ctx, on_binding_writable_write_done,
                                                        "onSinkWriteDone", 0, 0, 1, &id_js);
                JSValue on_werr = JS_NewCFunctionData2(ctx, on_binding_writable_write_err,
                                                       "onSinkWriteErr", 1, 0, 1, &id_js);
                JSValue on_cdone = JS_NewCFunctionData2(ctx, on_binding_writable_close_done,
                                                        "onSinkCloseDone", 0, 0, 1, &id_js);
                JSValue on_cerr = JS_NewCFunctionData2(ctx, on_binding_writable_close_err,
                                                       "onSinkCloseErr", 1, 0, 1, &id_js);
                JS_FreeValue(ctx, id_js);
                if (JS_IsException(on_wdone) || JS_IsException(on_werr) ||
                    JS_IsException(on_cdone) || JS_IsException(on_cerr)) {
                    JS_FreeValue(ctx, on_wdone);
                    JS_FreeValue(ctx, on_werr);
                    JS_FreeValue(ctx, on_cdone);
                    JS_FreeValue(ctx, on_cerr);
                    self->binding_streams_.close_and_erase(stream_id);
                    if (error != NULL)
                        *error = "failed to allocate writable sink callbacks";
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                JSValue sink_arg = JS_DupValue(ctx, value);
                JSValue sink_handle =
                    JS_Call(ctx, bridge->attach_writable_source, JS_UNDEFINED, 1, &sink_arg);
                JS_FreeValue(ctx, sink_arg);
                if (JS_IsException(sink_handle) || !JS_IsObject(sink_handle)) {
                    if (JS_IsException(sink_handle)) {
                        JSValue exc = JS_GetException(ctx);
                        JS_FreeValue(ctx, exc);
                    } else {
                        JS_FreeValue(ctx, sink_handle);
                    }
                    JS_FreeValue(ctx, on_wdone);
                    JS_FreeValue(ctx, on_werr);
                    JS_FreeValue(ctx, on_cdone);
                    JS_FreeValue(ctx, on_cerr);
                    self->binding_streams_.close_and_erase(stream_id);
                    if (error != NULL)
                        *error = "failed to lock WritableStream sink";
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                ActiveBindingStream ep;
                ep.writable_sink = sink_handle;
                ep.on_write_done_cb = on_wdone;
                ep.on_write_err_cb = on_werr;
                ep.on_close_done_cb = on_cdone;
                ep.on_close_err_cb = on_cerr;
                self->active_binding_streams_.emplace(stream_id, std::move(ep));
                cctx->opened_streams.push_back(stream_id);
                out->kind = workerlet::NeutralValue::Kind::kWritableStreamProxy;
                out->stream_id = stream_id;
                return workerlet::BindingCloneHookResult::kCaptured;
            }
        }
    }

    // 3. Controlled Request proxy (M4C).
    if (JS_IsFunction(ctx, bridge->inspect_request)) {
        JSValue arg = JS_DupValue(ctx, value);
        JSValue info = JS_Call(ctx, bridge->inspect_request, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(info)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            if (error != NULL)
                *error = "Request inspection failed";
            return workerlet::BindingCloneHookResult::kFailed;
        }
        if (JS_IsObject(info)) {
            std::string inspect_err;
            if (read_js_string_prop(ctx, info, "error", &inspect_err)) {
                JS_FreeValue(ctx, info);
                if (error != NULL)
                    *error = inspect_err;
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (is_pending_consume_target(cctx, value)) {
                JS_FreeValue(ctx, info);
                if (error != NULL)
                    *error = "Request body is already used";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            workerlet::NeutralHttpRequest req;
            if (!workerlet::extract_neutral_http_request_meta(
                    ctx, info, &req, reserve_binding_clone_bytes, opaque, error)) {
                JS_FreeValue(ctx, info);
                return workerlet::BindingCloneHookResult::kFailed;
            }
            JSValue headers_val = JS_GetPropertyStr(ctx, info, "headers");
            const bool headers_ok = workerlet::extract_neutral_header_pairs(
                ctx, headers_val, &req.headers, reserve_binding_clone_bytes, opaque, error);
            JS_FreeValue(ctx, headers_val);
            if (!headers_ok) {
                JS_FreeValue(ctx, info);
                return workerlet::BindingCloneHookResult::kFailed;
            }

            JSValue body_kind_val = JS_GetPropertyStr(ctx, info, "bodyKind");
            int32_t body_kind = 0;
            JS_ToInt32(ctx, &body_kind, body_kind_val);
            JS_FreeValue(ctx, body_kind_val);
            req.body_kind = body_kind;
            if (body_kind == 1) {
                JSValue bytes_val = JS_GetPropertyStr(ctx, info, "inlineBytes");
                size_t blen = 0;
                uint8_t* bptr = JS_GetUint8Array(ctx, &blen, bytes_val);
                if (bptr != NULL && blen > 0) {
                    if (!reserve_binding_clone_bytes(blen, error, opaque)) {
                        JS_FreeValue(ctx, bytes_val);
                        JS_FreeValue(ctx, info);
                        return workerlet::BindingCloneHookResult::kFailed;
                    }
                    req.inline_bytes.assign(bptr, bptr + blen);
                }
                JS_FreeValue(ctx, bytes_val);
            } else if (body_kind == 2) {
                JSValue bstream = JS_GetPropertyStr(ctx, info, "bodyStream");
                workerlet::NeutralValue stream_nv;
                const workerlet::BindingCloneHookResult sres =
                    try_capture_binding_object(ctx, bstream, &stream_nv, error, opaque);
                JS_FreeValue(ctx, bstream);
                if (sres != workerlet::BindingCloneHookResult::kCaptured ||
                    stream_nv.kind != workerlet::NeutralValue::Kind::kReadableStreamProxy) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL && error->empty()) {
                        *error = "Request body stream is not transferable";
                    }
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                req.body_stream_id = stream_nv.stream_id;
            }

            JSValue sig_val = JS_GetPropertyStr(ctx, info, "signal");
            if (JS_IsObject(sig_val)) {
                const workerlet::BindingRpcIntrinsics* src_intr =
                    (cctx->side == workerlet::BindingStreamSide::kUser)
                        ? &self->user_binding_intrinsics_
                        : (cctx->table_index < self->binding_tables_.size()
                               ? &self->binding_tables_[cctx->table_index].intrinsics
                               : NULL);
                bool is_aborted = false;
                if (workerlet::binding_signal_is_aborted(ctx, sig_val, src_intr, &is_aborted)) {
                    const uint64_t bid = self->allocate_signal_bridge_id();
                    if (bid != 0) {
                        ActiveBindingSignalBridge sb;
                        sb.bridge_id = bid;
                        sb.owner_request_id = cctx->request_id;
                        sb.owner_generation = cctx->owner_generation;
                        sb.owner_binding_id = cctx->binding_id;
                        sb.table_index = cctx->table_index;
                        sb.source_side = cctx->side;
                        if (is_aborted) {
                            JSValue reason_val = JS_UNDEFINED;
                            workerlet::binding_signal_read_reason(ctx, sig_val, src_intr,
                                                                  &reason_val);
                            workerlet::capture_abort_reason(ctx, reason_val, src_intr, &sb.reason);
                            JS_FreeValue(ctx, reason_val);
                            sb.aborted = true;
                            req.signal_pre_aborted = true;
                        } else {
                            JSValue bid_js = workerlet::binding_call_id_to_js(ctx, bid);
                            JSValue listener =
                                JS_NewCFunctionData2(ctx, on_binding_request_signal_abort,
                                                     "onReqSignalAbort", 0, 0, 1, &bid_js);
                            JS_FreeValue(ctx, bid_js);
                            if (!JS_IsException(listener) &&
                                workerlet::binding_signal_add_abort_listener(ctx, sig_val, listener,
                                                                             src_intr)) {
                                sb.source_signal = JS_DupValue(ctx, sig_val);
                                sb.source_listener = listener;
                            } else {
                                if (JS_IsException(listener)) {
                                    JSValue exc = JS_GetException(ctx);
                                    JS_FreeValue(ctx, exc);
                                } else {
                                    JS_FreeValue(ctx, listener);
                                }
                            }
                        }
                        self->active_signal_bridges_.emplace(bid, std::move(sb));
                        cctx->opened_signals.push_back(bid);
                        req.signal_bridge_id = bid;
                    }
                }
            }
            JS_FreeValue(ctx, sig_val);
            JSValue needs_consume_val = JS_GetPropertyStr(ctx, info, "needsCommitConsume");
            const bool needs_commit_consume =
                !JS_IsException(needs_consume_val) && JS_ToBool(ctx, needs_consume_val) != 0;
            if (JS_IsException(needs_consume_val)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, needs_consume_val);
            }
            if (needs_commit_consume) {
                cctx->consume_batch.add_target(ctx, value);
            }
            JS_FreeValue(ctx, info);
            out->kind = workerlet::NeutralValue::Kind::kRequestProxy;
            out->request = std::move(req);
            return workerlet::BindingCloneHookResult::kCaptured;
        }
        JS_FreeValue(ctx, info);
    }

    // 4. Controlled Response proxy (M4C).
    if (JS_IsFunction(ctx, bridge->inspect_response)) {
        JSValue arg = JS_DupValue(ctx, value);
        JSValue info = JS_Call(ctx, bridge->inspect_response, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(info)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            if (error != NULL)
                *error = "Response inspection failed";
            return workerlet::BindingCloneHookResult::kFailed;
        }
        if (JS_IsObject(info)) {
            std::string inspect_err;
            if (read_js_string_prop(ctx, info, "error", &inspect_err)) {
                JS_FreeValue(ctx, info);
                if (error != NULL)
                    *error = inspect_err;
                return workerlet::BindingCloneHookResult::kFailed;
            }
            if (is_pending_consume_target(cctx, value)) {
                JS_FreeValue(ctx, info);
                if (error != NULL)
                    *error = "Response body is already used";
                return workerlet::BindingCloneHookResult::kFailed;
            }
            workerlet::NeutralHttpResponse res;
            if (!workerlet::extract_neutral_http_response_meta(
                    ctx, info, &res, reserve_binding_clone_bytes, opaque, error)) {
                JS_FreeValue(ctx, info);
                return workerlet::BindingCloneHookResult::kFailed;
            }
            JSValue headers_val = JS_GetPropertyStr(ctx, info, "headers");
            const bool headers_ok = workerlet::extract_neutral_header_pairs(
                ctx, headers_val, &res.headers, reserve_binding_clone_bytes, opaque, error);
            JS_FreeValue(ctx, headers_val);
            if (!headers_ok) {
                JS_FreeValue(ctx, info);
                return workerlet::BindingCloneHookResult::kFailed;
            }

            JSValue body_kind_val = JS_GetPropertyStr(ctx, info, "bodyKind");
            int32_t body_kind = 0;
            JS_ToInt32(ctx, &body_kind, body_kind_val);
            JS_FreeValue(ctx, body_kind_val);
            res.body_kind = body_kind;
            if (body_kind == 1) {
                JSValue bytes_val = JS_GetPropertyStr(ctx, info, "inlineBytes");
                size_t blen = 0;
                uint8_t* bptr = JS_GetUint8Array(ctx, &blen, bytes_val);
                if (bptr != NULL && blen > 0) {
                    if (!reserve_binding_clone_bytes(blen, error, opaque)) {
                        JS_FreeValue(ctx, bytes_val);
                        JS_FreeValue(ctx, info);
                        return workerlet::BindingCloneHookResult::kFailed;
                    }
                    res.inline_bytes.assign(bptr, bptr + blen);
                }
                JS_FreeValue(ctx, bytes_val);
            } else if (body_kind == 2) {
                JSValue bstream = JS_GetPropertyStr(ctx, info, "bodyStream");
                workerlet::NeutralValue stream_nv;
                const workerlet::BindingCloneHookResult sres =
                    try_capture_binding_object(ctx, bstream, &stream_nv, error, opaque);
                JS_FreeValue(ctx, bstream);
                if (sres != workerlet::BindingCloneHookResult::kCaptured ||
                    stream_nv.kind != workerlet::NeutralValue::Kind::kReadableStreamProxy) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL && error->empty()) {
                        *error = "Response body stream is not transferable";
                    }
                    return workerlet::BindingCloneHookResult::kFailed;
                }
                res.body_stream_id = stream_nv.stream_id;
            }
            JSValue needs_consume_val = JS_GetPropertyStr(ctx, info, "needsCommitConsume");
            const bool needs_commit_consume =
                !JS_IsException(needs_consume_val) && JS_ToBool(ctx, needs_consume_val) != 0;
            if (JS_IsException(needs_consume_val)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, needs_consume_val);
            }
            if (needs_commit_consume) {
                cctx->consume_batch.add_target(ctx, value);
            }
            JS_FreeValue(ctx, info);
            out->kind = workerlet::NeutralValue::Kind::kResponseProxy;
            out->response = std::move(res);
            return workerlet::BindingCloneHookResult::kCaptured;
        }
        JS_FreeValue(ctx, info);
    }

    // 5. Reject passing User RpcHandleStub values across Binding calls
    // (and fence foreign-request handle misuse fail-closed).
    if (cctx->side == workerlet::BindingStreamSide::kUser &&
        self->binding_handle_stub_class_id_ != 0) {
        BindingHandleStubOpaque* op = static_cast<BindingHandleStubOpaque*>(
            JS_GetOpaque(value, self->binding_handle_stub_class_id_));
        if (op != NULL) {
            if (op->owner_request_id != cctx->request_id) {
                if (error != NULL) {
                    *error = "InvalidStateError: Cannot pass binding handle outside its "
                             "owning request";
                }
            } else {
                if (error != NULL) {
                    *error = "RpcTarget handle stub cannot be passed back to Binding";
                }
            }
            return workerlet::BindingCloneHookResult::kFailed;
        }
    }

    // 6. Native-branded RpcTarget capture (M4D: Binding -> User).
    if (cctx->side == workerlet::BindingStreamSide::kBinding &&
        JS_IsFunction(ctx, bridge->is_rpc_target) &&
        cctx->table_index < self->binding_tables_.size()) {
        JSValue arg = JS_DupValue(ctx, value);
        JSValue is_target = JS_Call(ctx, bridge->is_rpc_target, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(is_target)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            if (error != NULL)
                *error = "RpcTarget brand check failed";
            return workerlet::BindingCloneHookResult::kFailed;
        }
        const bool matched = JS_ToBool(ctx, is_target) != 0;
        JS_FreeValue(ctx, is_target);
        if (matched) {
            const BindingRuntimeMethodTable& table = self->binding_tables_[cctx->table_index];
            std::vector<std::string> methods;
            std::map<std::string, JSValue> method_fns;
            if (!workerlet::inspect_rpc_target_methods(
                    ctx, value, table.rpc_target_proto, table.intrinsics.object_proto,
                    workerlet::kBindingHandleMaxMethods, &methods, &method_fns,
                    reserve_binding_clone_bytes, opaque, error)) {
                return workerlet::BindingCloneHookResult::kFailed;
            }
            auto free_method_fns = [&]() {
                for (auto mit = method_fns.begin(); mit != method_fns.end(); ++mit) {
                    JS_FreeValue(ctx, mit->second);
                }
                method_fns.clear();
            };
            // Lease deadline is strictly clamped <= request_deadline_ns (or active tail
            // deadline_ns when responses_ is already erased).
            uint64_t lease_deadline_ns = 0;
            const auto resp_it = self->responses_.find(cctx->request_id);
            if (resp_it != self->responses_.end()) {
                lease_deadline_ns = resp_it->second.deadline_ns;
            } else {
                const auto tok_it = self->token_registry_.find(cctx->owner_generation);
                if (tok_it != self->token_registry_.end() && tok_it->second != NULL) {
                    lease_deadline_ns = tok_it->second->deadline_ns;
                }
            }
            if (JS_IsFunction(ctx, bridge->get_rpc_target_lease_ms)) {
                JSValue larg = JS_DupValue(ctx, value);
                JSValue lval =
                    JS_Call(ctx, bridge->get_rpc_target_lease_ms, JS_UNDEFINED, 1, &larg);
                JS_FreeValue(ctx, larg);
                if (!JS_IsException(lval)) {
                    double lms = 0;
                    if (JS_ToFloat64(ctx, &lms, lval) == 0 && std::isfinite(lms) && lms > 0.0) {
                        const uint64_t now_ns = uv_hrtime();
                        const uint64_t max_ms =
                            (std::numeric_limits<uint64_t>::max)() / UINT64_C(1000000);
                        const uint64_t clamped_ms = (lms >= static_cast<double>(max_ms))
                                                        ? max_ms
                                                        : static_cast<uint64_t>(lms);
                        const uint64_t delta_ns = clamped_ms * UINT64_C(1000000);
                        const uint64_t requested_deadline =
                            ((std::numeric_limits<uint64_t>::max)() - now_ns >= delta_ns)
                                ? (now_ns + delta_ns)
                                : (std::numeric_limits<uint64_t>::max)();
                        if (lease_deadline_ns == 0 || requested_deadline < lease_deadline_ns) {
                            lease_deadline_ns = requested_deadline;
                        }
                    }
                } else {
                    JSValue exc = JS_GetException(ctx);
                    JS_FreeValue(ctx, exc);
                }
                JS_FreeValue(ctx, lval);
            }

            uint64_t handle_id = 0;
            workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
            if (!self->binding_handles_.open_handle(cctx->request_id, cctx->binding_id,
                                                    cctx->table_index, lease_deadline_ns, methods,
                                                    &handle_id, &qerr, cctx->owner_generation)) {
                free_method_fns();
                if (error != NULL) {
                    *error = (qerr != workerlet::BindingQuotaError::kOk)
                                 ? workerlet::binding_quota_error_message(qerr)
                                 : "failed to open RpcTarget handle";
                }
                return workerlet::BindingCloneHookResult::kFailed;
            }
            ActiveBindingHandle active;
            active.handle_id = handle_id;
            active.owner_request_id = cctx->request_id;
            active.owner_binding_id = cctx->binding_id;
            active.table_index = cctx->table_index;
            active.target_obj = JS_DupValue(ctx, value);
            active.method_fns = std::move(method_fns);
            self->active_binding_handles_.emplace(handle_id, std::move(active));
            cctx->opened_handles.push_back(handle_id);
            out->kind = workerlet::NeutralValue::Kind::kRpcHandleProxy;
            out->handle_id = handle_id;
            out->handle_methods = std::move(methods);
            return workerlet::BindingCloneHookResult::kCaptured;
        }
    }
    return workerlet::BindingCloneHookResult::kUnhandled;
}

JSValue WorkerRuntime::materialize_binding_object(JSContext* ctx,
                                                  const workerlet::NeutralValue& value,
                                                  void* opaque) {
    BindingCloneContext* mctx = static_cast<BindingCloneContext*>(opaque);
    if (mctx == NULL || mctx->self == NULL) {
        return JS_ThrowInternalError(ctx, "binding proxy context missing");
    }
    WorkerRuntime* self = mctx->self;
    const BindingJsBridge* bridge = (mctx->side == workerlet::BindingStreamSide::kUser)
                                        ? &self->user_binding_bridge_
                                        : (mctx->table_index < self->binding_tables_.size()
                                               ? &self->binding_tables_[mctx->table_index].js_bridge
                                               : NULL);
    if (bridge == NULL) {
        return JS_ThrowInternalError(ctx, "binding js bridge missing");
    }

    if (value.kind == workerlet::NeutralValue::Kind::kReadableStreamProxy) {
        workerlet::BindingStreamRecord* rec = self->binding_streams_.find(value.stream_id);
        auto ep_it = self->active_binding_streams_.find(value.stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_ThrowInternalError(ctx, "binding readable stream proxy expired");
        }
        JSValue id_js = workerlet::binding_call_id_to_js(ctx, value.stream_id);
        JSValue on_pull =
            JS_NewCFunctionData2(ctx, js_binding_readable_pull, "onProxyPull", 0, 0, 1, &id_js);
        JSValue on_cancel =
            JS_NewCFunctionData2(ctx, js_binding_readable_cancel, "onProxyCancel", 1, 0, 1, &id_js);
        JS_FreeValue(ctx, id_js);
        JSValue check_owner = JS_NULL;
        if (mctx->side == workerlet::BindingStreamSide::kUser) {
            JSValue owner_js = workerlet::binding_call_id_to_js(ctx, rec->owner_request_id);
            check_owner = JS_NewCFunctionData2(ctx, js_binding_stream_check_owner,
                                               "checkStreamOwner", 0, 0, 1, &owner_js);
            JS_FreeValue(ctx, owner_js);
        }
        if (JS_IsException(on_pull) || JS_IsException(on_cancel) || JS_IsException(check_owner)) {
            JS_FreeValue(ctx, on_pull);
            JS_FreeValue(ctx, on_cancel);
            JS_FreeValue(ctx, check_owner);
            return JS_EXCEPTION;
        }
        JSValue args[3] = {on_pull, on_cancel, check_owner};
        JSValue created = JS_Call(ctx, bridge->create_readable_proxy, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, on_pull);
        JS_FreeValue(ctx, on_cancel);
        JS_FreeValue(ctx, check_owner);
        if (JS_IsException(created) || !JS_IsObject(created)) {
            JS_FreeValue(ctx, created);
            return JS_EXCEPTION;
        }
        JSValue stream = JS_GetPropertyStr(ctx, created, "stream");
        if (JS_IsException(stream)) {
            JS_FreeValue(ctx, created);
            return stream;
        }
        ep_it->second.readable_proxy_ctrl = created;
        self->schedule_stream_work(value.stream_id);
        return stream;
    }

    if (value.kind == workerlet::NeutralValue::Kind::kWritableStreamProxy) {
        workerlet::BindingStreamRecord* rec = self->binding_streams_.find(value.stream_id);
        auto ep_it = self->active_binding_streams_.find(value.stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_ThrowInternalError(ctx, "binding writable stream proxy expired");
        }
        JSValue id_js = workerlet::binding_call_id_to_js(ctx, value.stream_id);
        JSValue on_write =
            JS_NewCFunctionData2(ctx, js_binding_writable_write, "onProxyWrite", 1, 0, 1, &id_js);
        JSValue on_close =
            JS_NewCFunctionData2(ctx, js_binding_writable_close, "onProxyClose", 0, 0, 1, &id_js);
        JSValue on_abort =
            JS_NewCFunctionData2(ctx, js_binding_writable_abort, "onProxyAbort", 1, 0, 1, &id_js);
        JS_FreeValue(ctx, id_js);
        JSValue check_owner = JS_NULL;
        if (mctx->side == workerlet::BindingStreamSide::kUser) {
            JSValue owner_js = workerlet::binding_call_id_to_js(ctx, rec->owner_request_id);
            check_owner = JS_NewCFunctionData2(ctx, js_binding_stream_check_owner,
                                               "checkStreamOwner", 0, 0, 1, &owner_js);
            JS_FreeValue(ctx, owner_js);
        }
        if (JS_IsException(on_write) || JS_IsException(on_close) || JS_IsException(on_abort) ||
            JS_IsException(check_owner)) {
            JS_FreeValue(ctx, on_write);
            JS_FreeValue(ctx, on_close);
            JS_FreeValue(ctx, on_abort);
            JS_FreeValue(ctx, check_owner);
            return JS_EXCEPTION;
        }
        JSValue args[4] = {on_write, on_close, on_abort, check_owner};
        JSValue created = JS_Call(ctx, bridge->create_writable_proxy, JS_UNDEFINED, 4, args);
        JS_FreeValue(ctx, on_write);
        JS_FreeValue(ctx, on_close);
        JS_FreeValue(ctx, on_abort);
        JS_FreeValue(ctx, check_owner);
        if (JS_IsException(created) || !JS_IsObject(created)) {
            JS_FreeValue(ctx, created);
            return JS_EXCEPTION;
        }
        JSValue stream = JS_GetPropertyStr(ctx, created, "stream");
        if (JS_IsException(stream)) {
            JS_FreeValue(ctx, created);
            return stream;
        }
        ep_it->second.writable_proxy_ctrl = created;
        return stream;
    }

    if (value.kind == workerlet::NeutralValue::Kind::kRequestProxy) {
        const workerlet::NeutralHttpRequest& req = value.request;
        JSValue meta = JS_NewObjectProto(ctx, JS_NULL);
        JSValue flat_headers = make_js_flat_headers(ctx, req.headers);
        if (JS_IsException(meta) || JS_IsException(flat_headers)) {
            JS_FreeValue(ctx, meta);
            JS_FreeValue(ctx, flat_headers);
            return JS_EXCEPTION;
        }
        bool ok =
            JS_SetPropertyStr(ctx, meta, "url",
                              JS_NewStringLen(ctx, req.url.data(), req.url.size())) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "method",
                              JS_NewStringLen(ctx, req.method.data(), req.method.size())) >= 0 &&
            JS_SetPropertyStr(
                ctx, meta, "credentials",
                JS_NewStringLen(ctx, req.credentials.data(), req.credentials.size())) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "redirect",
                              JS_NewStringLen(ctx, req.redirect.data(), req.redirect.size())) >=
                0 &&
            JS_SetPropertyStr(ctx, meta, "headers", flat_headers) >= 0;
        if (req.has_mode) {
            ok = ok &&
                 JS_SetPropertyStr(ctx, meta, "mode",
                                   JS_NewStringLen(ctx, req.mode.data(), req.mode.size())) >= 0;
        } else {
            ok = ok && JS_SetPropertyStr(ctx, meta, "mode", JS_NULL) >= 0;
        }
        ok = ok &&
             JS_SetPropertyStr(ctx, meta, "referrer",
                               JS_NewStringLen(ctx, req.referrer.data(), req.referrer.size())) >= 0;
        if (!ok) {
            JS_FreeValue(ctx, meta);
            return JS_EXCEPTION;
        }

        JSValue body = JS_NULL;
        if (req.body_kind == 1) {
            body = JS_NewUint8ArrayCopy(ctx, req.inline_bytes.data(), req.inline_bytes.size());
            if (JS_IsException(body)) {
                JS_FreeValue(ctx, meta);
                return body;
            }
        } else if (req.body_kind == 2 && req.body_stream_id != 0) {
            workerlet::NeutralValue snv;
            snv.kind = workerlet::NeutralValue::Kind::kReadableStreamProxy;
            snv.stream_id = req.body_stream_id;
            body = materialize_binding_object(ctx, snv, opaque);
            if (JS_IsException(body)) {
                JS_FreeValue(ctx, meta);
                return body;
            }
        }

        JSValue signal = JS_NULL;
        if (req.signal_bridge_id != 0) {
            auto sb_it = self->active_signal_bridges_.find(req.signal_bridge_id);
            if (sb_it != self->active_signal_bridges_.end() &&
                JS_IsFunction(ctx, bridge->create_proxy_abort_controller)) {
                JSValue ctrl =
                    JS_Call(ctx, bridge->create_proxy_abort_controller, JS_UNDEFINED, 0, NULL);
                if (!JS_IsException(ctrl) && JS_IsObject(ctrl)) {
                    signal = JS_GetPropertyStr(ctx, ctrl, "signal");
                    if (sb_it->second.aborted) {
                        const workerlet::BindingRpcIntrinsics* dst_intr =
                            (mctx->side == workerlet::BindingStreamSide::kUser)
                                ? &self->user_binding_intrinsics_
                                : (mctx->table_index < self->binding_tables_.size()
                                       ? &self->binding_tables_[mctx->table_index].intrinsics
                                       : NULL);
                        JSValue reason = workerlet::materialize_abort_reason(
                            ctx, sb_it->second.reason, dst_intr);
                        if (JS_IsException(reason)) {
                            JSValue exc = JS_GetException(ctx);
                            JS_FreeValue(ctx, exc);
                            call_js_method_ignore(ctx, ctrl, "abort", 0, NULL);
                        } else {
                            call_js_method_ignore(ctx, ctrl, "abort", 1, &reason);
                            JS_FreeValue(ctx, reason);
                        }
                        JS_FreeValue(ctx, ctrl);
                        self->teardown_signal_bridge(req.signal_bridge_id);
                    } else {
                        sb_it->second.target_controller = ctrl;
                    }
                } else {
                    if (JS_IsException(ctrl)) {
                        JSValue exc = JS_GetException(ctx);
                        JS_FreeValue(ctx, exc);
                    } else {
                        JS_FreeValue(ctx, ctrl);
                    }
                }
            }
        }

        JSValue args[3] = {meta, body, signal};
        JSValue req_obj = JS_Call(ctx, bridge->create_proxy_request, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, meta);
        JS_FreeValue(ctx, body);
        JS_FreeValue(ctx, signal);
        return req_obj;
    }

    if (value.kind == workerlet::NeutralValue::Kind::kResponseProxy) {
        const workerlet::NeutralHttpResponse& res = value.response;
        JSValue meta = JS_NewObjectProto(ctx, JS_NULL);
        JSValue flat_headers = make_js_flat_headers(ctx, res.headers);
        if (JS_IsException(meta) || JS_IsException(flat_headers)) {
            JS_FreeValue(ctx, meta);
            JS_FreeValue(ctx, flat_headers);
            return JS_EXCEPTION;
        }
        const bool ok =
            JS_SetPropertyStr(ctx, meta, "status", JS_NewInt32(ctx, res.status)) >= 0 &&
            JS_SetPropertyStr(
                ctx, meta, "statusText",
                JS_NewStringLen(ctx, res.status_text.data(), res.status_text.size())) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "url",
                              JS_NewStringLen(ctx, res.url.data(), res.url.size())) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "redirected", res.redirected ? JS_TRUE : JS_FALSE) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "type",
                              JS_NewStringLen(ctx, res.type.data(), res.type.size())) >= 0 &&
            JS_SetPropertyStr(ctx, meta, "headers", flat_headers) >= 0;
        if (!ok) {
            JS_FreeValue(ctx, meta);
            return JS_EXCEPTION;
        }

        JSValue body = JS_NULL;
        if (res.body_kind == 1) {
            body = JS_NewUint8ArrayCopy(ctx, res.inline_bytes.data(), res.inline_bytes.size());
            if (JS_IsException(body)) {
                JS_FreeValue(ctx, meta);
                return body;
            }
        } else if (res.body_kind == 2 && res.body_stream_id != 0) {
            workerlet::NeutralValue snv;
            snv.kind = workerlet::NeutralValue::Kind::kReadableStreamProxy;
            snv.stream_id = res.body_stream_id;
            body = materialize_binding_object(ctx, snv, opaque);
            if (JS_IsException(body)) {
                JS_FreeValue(ctx, meta);
                return body;
            }
        }

        JSValue args[2] = {meta, body};
        JSValue res_obj = JS_Call(ctx, bridge->create_proxy_response, JS_UNDEFINED, 2, args);
        JS_FreeValue(ctx, meta);
        JS_FreeValue(ctx, body);
        return res_obj;
    }

    if (value.kind == workerlet::NeutralValue::Kind::kRpcHandleProxy) {
        if (mctx->side != workerlet::BindingStreamSide::kUser ||
            self->binding_handle_stub_class_id_ == 0) {
            return JS_ThrowInternalError(ctx, "RpcHandleStub cannot materialize outside User");
        }
        JSValue stub = JS_NewObjectProtoClass(ctx, JS_NULL, self->binding_handle_stub_class_id_);
        if (JS_IsException(stub)) {
            return stub;
        }
        BindingHandleStubOpaque* op = new (std::nothrow) BindingHandleStubOpaque();
        if (op == NULL) {
            JS_FreeValue(ctx, stub);
            return JS_ThrowOutOfMemory(ctx);
        }
        op->worker = self;
        op->handle_id = value.handle_id;
        op->owner_request_id = mctx->request_id;
        op->table_index = mctx->table_index;
        JS_SetOpaque(stub, op);

        JSValue id_js = workerlet::binding_call_id_to_js(ctx, value.handle_id);
        if (JS_IsException(id_js)) {
            JS_FreeValue(ctx, stub);
            return id_js;
        }

        bool ok = true;
        for (size_t i = 0; i < value.handle_methods.size(); ++i) {
            JSValue mname = JS_NewStringLen(ctx, value.handle_methods[i].data(),
                                            value.handle_methods[i].size());
            if (JS_IsException(mname)) {
                ok = false;
                break;
            }
            JSValue fdata[2] = {id_js, mname};
            JSValue fn = JS_NewCFunctionData2(ctx, binding_handle_method_call,
                                              value.handle_methods[i].c_str(), 1, 0, 2, fdata);
            JS_FreeValue(ctx, mname);
            if (JS_IsException(fn) ||
                JS_DefinePropertyValueStr(ctx, stub, value.handle_methods[i].c_str(), fn,
                                          JS_PROP_ENUMERABLE) < 0) {
                if (JS_IsException(fn)) {
                    JSValue exc = JS_GetException(ctx);
                    JS_FreeValue(ctx, exc);
                }
                ok = false;
                break;
            }
        }

        // Explicit .dispose(), [Symbol.dispose](), and [Symbol.asyncDispose]().
        if (ok) {
            JSValue sync_disp =
                JS_NewCFunctionData2(ctx, binding_handle_dispose_call, "dispose", 0, 0, 1, &id_js);
            JSValue async_disp = JS_NewCFunctionData2(ctx, binding_handle_dispose_call,
                                                      "asyncDispose", 0, 1, 1, &id_js);
            if (JS_IsException(sync_disp) || JS_IsException(async_disp)) {
                JS_FreeValue(ctx, sync_disp);
                JS_FreeValue(ctx, async_disp);
                ok = false;
            } else {
                if (JS_DefinePropertyValueStr(ctx, stub, "dispose", JS_DupValue(ctx, sync_disp),
                                              0) < 0) {
                    ok = false;
                }
                if (ok && JS_IsSymbol(self->user_binding_intrinsics_.symbol_dispose)) {
                    JSAtom sym_atom =
                        JS_ValueToAtom(ctx, self->user_binding_intrinsics_.symbol_dispose);
                    if (sym_atom != JS_ATOM_NULL) {
                        if (JS_DefinePropertyValue(ctx, stub, sym_atom, JS_DupValue(ctx, sync_disp),
                                                   0) < 0) {
                            ok = false;
                        }
                        JS_FreeAtom(ctx, sym_atom);
                    }
                }
                if (ok && JS_IsSymbol(self->user_binding_intrinsics_.symbol_async_dispose)) {
                    JSAtom sym_atom =
                        JS_ValueToAtom(ctx, self->user_binding_intrinsics_.symbol_async_dispose);
                    if (sym_atom != JS_ATOM_NULL) {
                        if (JS_DefinePropertyValue(ctx, stub, sym_atom,
                                                   JS_DupValue(ctx, async_disp), 0) < 0) {
                            ok = false;
                        }
                        JS_FreeAtom(ctx, sym_atom);
                    }
                }
                JS_FreeValue(ctx, sync_disp);
                JS_FreeValue(ctx, async_disp);
            }
        }
        JS_FreeValue(ctx, id_js);
        if (!ok || JS_FreezeObject(ctx, stub) < 0) {
            JS_FreeValue(ctx, stub);
            return JS_ThrowInternalError(ctx, "failed to build RpcHandleStub");
        }
        return stub;
    }

    return JS_ThrowInternalError(ctx, "unsupported binding proxy kind");
}

bool WorkerRuntime::prepare_opened_proxies(BindingCloneContext& cctx, std::string* error) {
    if (cctx.consume_batch.empty()) {
        return true;
    }
    const BindingJsBridge* bridge = (cctx.side == workerlet::BindingStreamSide::kUser)
                                        ? &user_binding_bridge_
                                        : (cctx.table_index < binding_tables_.size()
                                               ? &binding_tables_[cctx.table_index].js_bridge
                                               : NULL);
    if (bridge == NULL) {
        if (error != NULL) {
            *error = "HTTP body consumption prepare bridge missing";
        }
        return false;
    }
    return cctx.consume_batch.prepare(bridge->prepare_http_body_consume_plan, error);
}

bool WorkerRuntime::commit_opened_proxies(BindingCloneContext& cctx, std::string* error) {
    if (cctx.consume_batch.empty()) {
        cctx.consume_batch.reset();
        return true;
    }
    const BindingJsBridge* bridge = (cctx.side == workerlet::BindingStreamSide::kUser)
                                        ? &user_binding_bridge_
                                        : (cctx.table_index < binding_tables_.size()
                                               ? &binding_tables_[cctx.table_index].js_bridge
                                               : NULL);
    if (bridge == NULL) {
        cctx.consume_batch.reset();
        if (error != NULL) {
            *error = "HTTP body consumption commit bridge missing";
        }
        return false;
    }
    return cctx.consume_batch.commit(bridge->apply_http_body_consume_plan, error);
}

void WorkerRuntime::rollback_opened_proxies(BindingCloneContext& cctx) {
    cctx.consume_batch.reset();
    if (cctx.reserved_bytes > 0) {
        binding_ledger_.release_bytes(cctx.request_id, cctx.binding_id, cctx.reserved_bytes);
        cctx.reserved_bytes = 0;
    }
    for (size_t i = 0; i < cctx.opened_streams.size(); ++i) {
        teardown_binding_stream(cctx.opened_streams[i], true, true);
    }
    cctx.opened_streams.clear();
    for (size_t i = 0; i < cctx.opened_signals.size(); ++i) {
        teardown_signal_bridge(cctx.opened_signals[i]);
    }
    cctx.opened_signals.clear();
    for (size_t i = 0; i < cctx.opened_handles.size(); ++i) {
        dispose_binding_handle_now(cctx.opened_handles[i], true);
    }
    cctx.opened_handles.clear();
}

void WorkerRuntime::teardown_unmaterialized_streams_in_value(const workerlet::NeutralValue& value) {
    if (value.kind == workerlet::NeutralValue::Kind::kReadableStreamProxy ||
        value.kind == workerlet::NeutralValue::Kind::kWritableStreamProxy) {
        teardown_binding_stream(value.stream_id, true);
        return;
    }
    if (value.kind == workerlet::NeutralValue::Kind::kRpcHandleProxy) {
        dispose_binding_handle_now(value.handle_id, true);
        return;
    }
    if (value.kind == workerlet::NeutralValue::Kind::kRequestProxy) {
        if (value.request.body_kind == 2 && value.request.body_stream_id != 0) {
            teardown_binding_stream(value.request.body_stream_id, true);
        }
        if (value.request.signal_bridge_id != 0) {
            teardown_signal_bridge(value.request.signal_bridge_id);
        }
        return;
    }
    if (value.kind == workerlet::NeutralValue::Kind::kResponseProxy) {
        if (value.response.body_kind == 2 && value.response.body_stream_id != 0) {
            teardown_binding_stream(value.response.body_stream_id, true);
        }
        return;
    }
    if (value.kind == workerlet::NeutralValue::Kind::kArray) {
        for (size_t i = 0; i < value.array.size(); ++i) {
            teardown_unmaterialized_streams_in_value(value.array[i]);
        }
    } else if (value.kind == workerlet::NeutralValue::Kind::kObject) {
        for (size_t i = 0; i < value.object.size(); ++i) {
            teardown_unmaterialized_streams_in_value(value.object[i].second);
        }
    }
}

size_t WorkerRuntime::binding_stream_frames_for_bytes(size_t bytes) {
    if (bytes == 0) {
        return 1;
    }
    return (bytes + workerlet::kBindingStreamMaxChunkBytes - 1) /
           workerlet::kBindingStreamMaxChunkBytes;
}

void WorkerRuntime::split_staged_byte_blocks(const uint8_t* ptr, size_t len,
                                             std::deque<StagedByteBlock>* out) {
    out->clear();
    if (ptr == NULL || len == 0) {
        return;
    }
    size_t pos = 0;
    while (pos < len) {
        const size_t piece = (std::min)(len - pos, workerlet::kBindingStreamMaxChunkBytes);
        StagedByteBlock blk;
        blk.data.reset(new std::vector<std::uint8_t>(ptr + pos, ptr + pos + piece));
        blk.offset = 0;
        out->push_back(std::move(blk));
        pos += piece;
    }
}

// ReadableStream producer callbacks
JSValue WorkerRuntime::on_binding_readable_chunk(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return JS_UNDEFINED;
    }
    rec->producer_pull_inflight = false;
    if (rec->state != workerlet::BindingStreamState::kOpen) {
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }
    JSValueConst chunk = argc > 0 ? argv[0] : JS_UNDEFINED;
    const BindingJsBridge* bridge = self->stream_side_bridge(*rec, rec->producer_side);
    bool enqueued_ok = false;
    std::string err_msg;

    if (bridge != NULL && JS_IsFunction(ctx, bridge->extract_bytes)) {
        JSValue arg = JS_DupValue(ctx, chunk);
        JSValue bytes_val = JS_Call(ctx, bridge->extract_bytes, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(bytes_val)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else if (!JS_IsNull(bytes_val) && !JS_IsUndefined(bytes_val)) {
            size_t len = 0;
            uint8_t* ptr = JS_GetUint8Array(ctx, &len, bytes_val);
            if (ptr != NULL || len == 0) {
                if (len == 0) {
                    enqueued_ok =
                        self->binding_streams_.enqueue_bytes(stream_id, NULL, 0, &err_msg);
                } else if (!ep_it->second.staged_read.active && len <= rec->credit_bytes &&
                           len <= workerlet::kBindingStreamMaxChunkBytes) {
                    enqueued_ok =
                        self->binding_streams_.enqueue_bytes(stream_id, ptr, len, &err_msg);
                } else if (!ep_it->second.staged_read.active) {
                    // F3 + F5: Stage oversized/over-credit chunks against
                    // the stream ceiling and 3-tier ledger BEFORE copying
                    // bytes natively; `advance_binding_stream` will slice
                    // strictly within `rec->credit_bytes`.
                    const size_t frames_needed = binding_stream_frames_for_bytes(len);
                    if (self->binding_streams_.stage_pending(stream_id, len, frames_needed,
                                                             &err_msg)) {
                        PendingStreamRead& sr = ep_it->second.staged_read;
                        sr.active = true;
                        sr.staged.is_bytes = true;
                        split_staged_byte_blocks(ptr, len, &sr.staged.blocks);
                        sr.staged.accounted_bytes = len;
                        sr.staged.staged_frames_remaining = frames_needed;
                        enqueued_ok = true;
                    }
                } else {
                    err_msg = "readable stream producer already has staged bytes";
                }
            }
            JS_FreeValue(ctx, bytes_val);
            if (!enqueued_ok) {
                self->binding_streams_.fail_from_producer(
                    stream_id, workerlet::RemoteErrorInfo::make_error(
                                   err_msg.empty() ? "stream chunk failed" : err_msg));
                self->schedule_stream_work(stream_id);
                return JS_UNDEFINED;
            }
            self->schedule_stream_work(stream_id);
            return JS_UNDEFINED;
        } else {
            JS_FreeValue(ctx, bytes_val);
        }
    }

    // Non-byte chunk: structured clone as bounded NeutralValue.
    workerlet::NeutralValue nv;
    if (!workerlet::neutral_from_js(ctx, chunk, &nv, &err_msg)) {
        self->binding_streams_.fail_from_producer(stream_id,
                                                  workerlet::RemoteErrorInfo::make_type_error(
                                                      "stream chunk is not cloneable: " + err_msg));
    } else {
        const size_t raw_weight = workerlet::estimate_neutral_value_bytes(nv);
        const size_t weight = raw_weight > 0 ? raw_weight : 1;
        if (weight > workerlet::kBindingStreamMaxChunkBytes) {
            self->binding_streams_.fail_from_producer(
                stream_id, workerlet::RemoteErrorInfo::make_error(
                               "binding stream chunk exceeds maximum frame size"));
        } else if (!ep_it->second.staged_read.active && weight <= rec->credit_bytes) {
            if (!self->binding_streams_.enqueue_value(stream_id, std::move(nv), weight, &err_msg)) {
                self->binding_streams_.fail_from_producer(
                    stream_id, workerlet::RemoteErrorInfo::make_error(err_msg));
            }
        } else if (!ep_it->second.staged_read.active) {
            if (!self->binding_streams_.stage_pending(stream_id, weight, 1, &err_msg)) {
                self->binding_streams_.fail_from_producer(
                    stream_id, workerlet::RemoteErrorInfo::make_error(err_msg));
            } else {
                PendingStreamRead& sr = ep_it->second.staged_read;
                sr.active = true;
                sr.staged.is_bytes = false;
                sr.staged.value = std::move(nv);
                sr.staged.accounted_bytes = weight;
                sr.staged.staged_frames_remaining = 1;
            }
        } else {
            self->binding_streams_.fail_from_producer(
                stream_id, workerlet::RemoteErrorInfo::make_error(
                               "readable stream producer already has staged chunk"));
        }
    }
    self->schedule_stream_work(stream_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::on_binding_readable_end(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                               int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    if (rec == NULL) {
        return JS_UNDEFINED;
    }
    rec->producer_pull_inflight = false;
    self->binding_streams_.enqueue_end(stream_id);
    self->schedule_stream_work(stream_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::on_binding_readable_error(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    if (rec == NULL) {
        return JS_UNDEFINED;
    }
    rec->producer_pull_inflight = false;
    workerlet::RemoteErrorInfo info;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                    self->stream_side_intrinsics(*rec, rec->producer_side),
                                    "binding stream errored", &info);
    self->binding_streams_.fail_from_producer(stream_id, info);
    self->schedule_stream_work(stream_id);
    return JS_UNDEFINED;
}

// ReadableStream consumer proxy callbacks
JSValue WorkerRuntime::js_binding_readable_pull(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return resolved_undefined_promise(ctx);
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return resolved_undefined_promise(ctx);
    }
    JSValue rejection = JS_UNDEFINED;
    if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
        return rejection;
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JS_FreeValue(ctx, ep_it->second.pull_resolve);
    JS_FreeValue(ctx, ep_it->second.pull_reject);
    ep_it->second.pull_resolve = resolving[0];
    ep_it->second.pull_reject = resolving[1];
    rec->consumer_waiting = true;
    self->schedule_stream_work(stream_id);
    return promise;
}

JSValue WorkerRuntime::js_binding_readable_cancel(JSContext* ctx, JSValueConst, int argc,
                                                  JSValueConst* argv, int,
                                                  JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return resolved_undefined_promise(ctx);
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return resolved_undefined_promise(ctx);
    }
    JSValue rejection = JS_UNDEFINED;
    if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
        return rejection;
    }
    workerlet::RemoteErrorInfo reason;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                    self->stream_side_intrinsics(*rec, rec->consumer_side),
                                    "stream canceled", &reason);
    self->binding_streams_.cancel_from_consumer(stream_id, reason);
    rec->consumer_waiting = false;
    settle_and_clear_promise(ctx, &ep_it->second.pull_resolve, &ep_it->second.pull_reject, false,
                             JS_UNDEFINED);
    self->schedule_stream_work(stream_id);
    return resolved_undefined_promise(ctx);
}

// WritableStream producer proxy callbacks
JSValue WorkerRuntime::js_binding_writable_write(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return rejected_promise(ctx, workerlet::materialize_remote_error(
                                         ctx,
                                         workerlet::RemoteErrorInfo::make_dom_exception(
                                             "InvalidStateError", "binding writable stream closed"),
                                         NULL));
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return rejected_promise(ctx,
                                workerlet::materialize_remote_error(
                                    ctx,
                                    workerlet::RemoteErrorInfo::make_dom_exception(
                                        "InvalidStateError", "binding writable stream closed"),
                                    ctx == self->ctx_ ? &self->user_binding_intrinsics_ : NULL));
    }
    JSValue rejection = JS_UNDEFINED;
    if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
        return rejection;
    }
    const workerlet::BindingRpcIntrinsics* intr =
        self->stream_side_intrinsics(*rec, rec->producer_side);
    if (rec->state != workerlet::BindingStreamState::kOpen) {
        const workerlet::RemoteErrorInfo err =
            rec->has_terminal_error ? rec->terminal_error
                                    : workerlet::RemoteErrorInfo::make_dom_exception(
                                          "InvalidStateError", "binding writable stream closed");
        return rejected_promise(ctx, workerlet::materialize_remote_error(ctx, err, intr));
    }

    PendingStreamWrite pw;
    JSValueConst chunk = argc > 0 ? argv[0] : JS_UNDEFINED;
    const BindingJsBridge* bridge = self->stream_side_bridge(*rec, rec->producer_side);
    bool parsed_bytes = false;
    std::string stage_err;
    if (bridge != NULL && JS_IsFunction(ctx, bridge->extract_bytes)) {
        JSValue arg = JS_DupValue(ctx, chunk);
        JSValue bytes_val = JS_Call(ctx, bridge->extract_bytes, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsException(bytes_val)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else if (!JS_IsNull(bytes_val) && !JS_IsUndefined(bytes_val)) {
            size_t len = 0;
            uint8_t* ptr = JS_GetUint8Array(ctx, &len, bytes_val);
            if (ptr != NULL || len == 0) {
                // F3: Reserve staged bytes & frames against the 2 MiB
                // per-stream cap and 3-tier ledger BEFORE allocating the
                // native byte copy.
                const size_t frames_needed = binding_stream_frames_for_bytes(len);
                if (!self->binding_streams_.stage_pending(stream_id, len, frames_needed,
                                                          &stage_err)) {
                    JS_FreeValue(ctx, bytes_val);
                    return rejected_promise(
                        ctx, workerlet::materialize_remote_error(
                                 ctx, workerlet::RemoteErrorInfo::make_error(stage_err), intr));
                }
                pw.staged.is_bytes = true;
                split_staged_byte_blocks(ptr, len, &pw.staged.blocks);
                pw.staged.accounted_bytes = len;
                pw.staged.staged_frames_remaining = frames_needed;
                parsed_bytes = true;
            }
            JS_FreeValue(ctx, bytes_val);
        } else {
            JS_FreeValue(ctx, bytes_val);
        }
    }
    if (!parsed_bytes) {
        std::string clone_err;
        if (!workerlet::neutral_from_js(ctx, chunk, &pw.staged.value, &clone_err)) {
            return rejected_promise(ctx,
                                    workerlet::materialize_remote_error(
                                        ctx,
                                        workerlet::RemoteErrorInfo::make_type_error(
                                            "writable stream chunk is not cloneable: " + clone_err),
                                        intr));
        }
        const size_t raw_weight = workerlet::estimate_neutral_value_bytes(pw.staged.value);
        const size_t weight = raw_weight > 0 ? raw_weight : 1;
        if (weight > workerlet::kBindingStreamMaxChunkBytes) {
            return rejected_promise(ctx, workerlet::materialize_remote_error(
                                             ctx,
                                             workerlet::RemoteErrorInfo::make_error(
                                                 "binding stream chunk exceeds maximum frame size"),
                                             intr));
        }
        if (!self->binding_streams_.stage_pending(stream_id, weight, 1, &stage_err)) {
            return rejected_promise(
                ctx, workerlet::materialize_remote_error(
                         ctx, workerlet::RemoteErrorInfo::make_error(stage_err), intr));
        }
        pw.staged.accounted_bytes = weight;
        pw.staged.staged_frames_remaining = 1;
    }

    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        self->binding_streams_.release_staged(stream_id, pw.staged.accounted_bytes,
                                              pw.staged.staged_frames_remaining);
        return promise;
    }
    pw.resolve = resolving[0];
    pw.reject = resolving[1];
    ep_it->second.pending_writes.push_back(std::move(pw));
    self->schedule_stream_work(stream_id);
    return promise;
}

JSValue WorkerRuntime::js_binding_writable_close(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                 int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return resolved_undefined_promise(ctx);
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return resolved_undefined_promise(ctx);
    }
    JSValue rejection = JS_UNDEFINED;
    if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
        return rejection;
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JS_FreeValue(ctx, ep_it->second.close_resolve);
    JS_FreeValue(ctx, ep_it->second.close_reject);
    ep_it->second.close_resolve = resolving[0];
    ep_it->second.close_reject = resolving[1];
    ep_it->second.close_waiting = true;
    self->schedule_stream_work(stream_id);
    return promise;
}

JSValue WorkerRuntime::js_binding_writable_abort(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return resolved_undefined_promise(ctx);
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    if (rec == NULL) {
        return resolved_undefined_promise(ctx);
    }
    JSValue rejection = JS_UNDEFINED;
    if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
        return rejection;
    }
    workerlet::RemoteErrorInfo reason;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                    self->stream_side_intrinsics(*rec, rec->producer_side),
                                    "writable stream aborted", &reason);
    self->binding_streams_.fail_from_producer(stream_id, reason);
    self->schedule_stream_work(stream_id);
    return resolved_undefined_promise(ctx);
}

// WritableStream consumer sink callbacks
JSValue WorkerRuntime::on_binding_writable_write_done(JSContext* ctx, JSValueConst, int,
                                                      JSValueConst*, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (ep_it == self->active_binding_streams_.end()) {
        return JS_UNDEFINED;
    }
    ep_it->second.sink_write_inflight = false;
    const size_t drained = ep_it->second.last_sink_write_bytes;
    ep_it->second.last_sink_write_bytes = 0;
    if (drained > 0) {
        self->binding_streams_.grant_credit(stream_id, drained);
    }
    self->schedule_stream_work(stream_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::on_binding_writable_write_err(JSContext* ctx, JSValueConst, int argc,
                                                     JSValueConst* argv, int,
                                                     JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return JS_UNDEFINED;
    }
    ep_it->second.sink_write_inflight = false;
    workerlet::RemoteErrorInfo err;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                    self->stream_side_intrinsics(*rec, rec->consumer_side),
                                    "writable sink write failed", &err);
    self->binding_streams_.cancel_from_consumer(stream_id, err);
    self->schedule_stream_work(stream_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::on_binding_writable_close_done(JSContext* ctx, JSValueConst, int,
                                                      JSValueConst*, int, JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return JS_UNDEFINED;
    }
    ep_it->second.sink_close_inflight = false;
    JSContext* producer_ctx = self->stream_side_ctx(*rec, rec->producer_side);
    if (producer_ctx != NULL) {
        self->run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                                 rec->owner_generation, [&]() {
                                     settle_and_clear_promise(
                                         producer_ctx, &ep_it->second.close_resolve,
                                         &ep_it->second.close_reject, false, JS_UNDEFINED);
                                 });
    }
    self->teardown_binding_stream(stream_id, false);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::on_binding_writable_close_err(JSContext* ctx, JSValueConst, int argc,
                                                     JSValueConst* argv, int,
                                                     JSValueConst* func_data) {
    WorkerRuntime* self = g_worker;
    uint64_t stream_id = 0;
    if (self == NULL || func_data == NULL ||
        !workerlet::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
        return JS_UNDEFINED;
    }
    workerlet::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
    auto ep_it = self->active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
        return JS_UNDEFINED;
    }
    ep_it->second.sink_close_inflight = false;
    workerlet::RemoteErrorInfo err;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                    self->stream_side_intrinsics(*rec, rec->consumer_side),
                                    "writable sink close failed", &err);
    JSContext* producer_ctx = self->stream_side_ctx(*rec, rec->producer_side);
    if (producer_ctx != NULL) {
        JSValue mat = workerlet::materialize_remote_error(
            producer_ctx, err, self->stream_side_intrinsics(*rec, rec->producer_side));
        self->run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                                 rec->owner_generation, [&]() {
                                     settle_and_clear_promise(
                                         producer_ctx, &ep_it->second.close_resolve,
                                         &ep_it->second.close_reject, true, mat);
                                 });
        JS_FreeValue(producer_ctx, mat);
    }
    self->teardown_binding_stream(stream_id, false);
    return JS_UNDEFINED;
}

bool WorkerRuntime::pump_binding_streams(size_t* control_budget) {
    if (control_budget == NULL) {
        return false;
    }
    while (*control_budget > 0 && !stream_work_queue_.empty() && !shutting_down_) {
        --(*control_budget);
        const uint64_t stream_id = stream_work_queue_.front();
        stream_work_queue_.pop_front();
        stream_work_set_.erase(stream_id);
        advance_binding_stream(stream_id);
    }
    return !stream_work_queue_.empty() && !shutting_down_;
}

void WorkerRuntime::advance_binding_stream(uint64_t stream_id) {
    workerlet::BindingStreamRecord* rec = binding_streams_.find(stream_id);
    auto ep_it = active_binding_streams_.find(stream_id);
    if (rec == NULL || ep_it == active_binding_streams_.end()) {
        return;
    }
    ActiveBindingStream& ep = ep_it->second;
    JSContext* producer_ctx = stream_side_ctx(*rec, rec->producer_side);
    JSContext* consumer_ctx = stream_side_ctx(*rec, rec->consumer_side);
    if (producer_ctx == NULL || consumer_ctx == NULL) {
        teardown_binding_stream(stream_id, false);
        return;
    }

    if (rec->kind == workerlet::BindingStreamKind::kReadable) {
        if (rec->state == workerlet::BindingStreamState::kCanceled) {
            teardown_binding_stream(stream_id, true);
            return;
        }
        auto admit_staged_read = [&]() {
            if (rec == NULL || ep_it == active_binding_streams_.end()) {
                return;
            }
            PendingStreamRead& sr = ep_it->second.staged_read;
            if (!sr.active || rec->state != workerlet::BindingStreamState::kOpen) {
                return;
            }
            std::string err_msg;
            const StagedAdmitStatus st = admit_staged_chunk(stream_id, rec, &sr.staged, &err_msg);
            if (st == StagedAdmitStatus::kCompleted) {
                sr = PendingStreamRead();
            } else if (st == StagedAdmitStatus::kError) {
                sr = PendingStreamRead();
                binding_streams_.fail_from_producer(
                    stream_id, workerlet::RemoteErrorInfo::make_error(err_msg));
            }
        };

        // 0. Admit staged readable slices strictly within available credit.
        admit_staged_read();

        // 1. Deliver 1 frame to waiting consumer.
        if (rec->consumer_waiting && !rec->queue.empty() && JS_IsObject(ep.readable_proxy_ctrl)) {
            workerlet::BindingStreamFrame frame;
            if (binding_streams_.pop_frame(stream_id, &frame)) {
                rec->consumer_waiting = false;
                auto deliver = [&]() {
                    if (frame.type == workerlet::BindingStreamFrame::Type::kBytes) {
                        JSValue chunk =
                            JS_NewUint8ArrayCopy(consumer_ctx, frame.data(), frame.size());
                        call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "enqueue", 1,
                                              &chunk);
                        JS_FreeValue(consumer_ctx, chunk);
                        if (frame.credit_bytes > 0) {
                            binding_streams_.grant_credit(stream_id, frame.credit_bytes);
                        }
                        settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject,
                                                 false, JS_UNDEFINED);
                    } else if (frame.type == workerlet::BindingStreamFrame::Type::kValue) {
                        JSValue chunk = workerlet::neutral_to_js(consumer_ctx, frame.value);
                        if (JS_IsException(chunk)) {
                            JSValue exc = JS_GetException(consumer_ctx);
                            call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error", 1,
                                                  &exc);
                            JS_FreeValue(consumer_ctx, exc);
                        } else {
                            call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "enqueue",
                                                  1, &chunk);
                            JS_FreeValue(consumer_ctx, chunk);
                        }
                        if (frame.credit_bytes > 0) {
                            binding_streams_.grant_credit(stream_id, frame.credit_bytes);
                        }
                        settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject,
                                                 false, JS_UNDEFINED);
                    } else if (frame.type == workerlet::BindingStreamFrame::Type::kEnd) {
                        call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "close", 0,
                                              NULL);
                        settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject,
                                                 false, JS_UNDEFINED);
                    } else if (frame.type == workerlet::BindingStreamFrame::Type::kError) {
                        JSValue err = workerlet::materialize_remote_error(
                            consumer_ctx, frame.error,
                            stream_side_intrinsics(*rec, rec->consumer_side));
                        call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error", 1,
                                              &err);
                        JS_FreeValue(consumer_ctx, err);
                        settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject,
                                                 false, JS_UNDEFINED);
                    }
                };
                run_in_stream_side(rec->consumer_side, rec->owner_binding_id, rec->owner_request_id,
                                   rec->owner_generation, deliver);
                if (frame.type == workerlet::BindingStreamFrame::Type::kEnd ||
                    frame.type == workerlet::BindingStreamFrame::Type::kError) {
                    teardown_binding_stream(stream_id, false);
                    return;
                }
            }
        }
        // Re-lookup in case consumer callback mutated stream state.
        rec = binding_streams_.find(stream_id);
        ep_it = active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == active_binding_streams_.end()) {
            return;
        }
        // Admit next slice immediately if delivery replenished credit.
        admit_staged_read();
        if (rec->state == workerlet::BindingStreamState::kErrored && !rec->queue.empty() &&
            rec->consumer_waiting) {
            schedule_stream_work(stream_id);
            return;
        }
        // 2. Pull next chunk from producer ONLY when no staged read remains
        // and credit > 0.
        if (rec->state == workerlet::BindingStreamState::kOpen &&
            !ep_it->second.staged_read.active && rec->credit_bytes > 0 &&
            !rec->producer_pull_inflight &&
            (rec->queued_frames + rec->staged_frames) < workerlet::kBindingStreamMaxQueuedFrames &&
            JS_IsObject(ep_it->second.readable_source)) {
            rec->producer_pull_inflight = true;
            run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                               rec->owner_generation, [&]() {
                                   call_js_method_ignore(producer_ctx,
                                                         ep_it->second.readable_source, "pull", 0,
                                                         NULL);
                               });
        }
        return;
    }

    // WritableStream state machine
    if (rec->state == workerlet::BindingStreamState::kCanceled ||
        rec->state == workerlet::BindingStreamState::kErrored) {
        teardown_binding_stream(stream_id, true);
        return;
    }

    // 1. Admit backpressured staged producer writes strictly within
    // `rec->credit_bytes` (F3 + F5). Large chunks slice progressively
    // across credit refills without double-charging the 3-tier ledger.
    while (!ep_it->second.pending_writes.empty() &&
           rec->state == workerlet::BindingStreamState::kOpen && rec->credit_bytes > 0) {
        PendingStreamWrite& pw = ep_it->second.pending_writes.front();
        std::string err_msg;
        const StagedAdmitStatus st = admit_staged_chunk(stream_id, rec, &pw.staged, &err_msg);
        if (st == StagedAdmitStatus::kBlocked) {
            break;
        }
        const bool ok = (st == StagedAdmitStatus::kCompleted);
        PendingStreamWrite done_pw = std::move(ep_it->second.pending_writes.front());
        ep_it->second.pending_writes.pop_front();
        auto settle_pw = [&]() {
            if (ok) {
                settle_and_clear_promise(producer_ctx, &done_pw.resolve, &done_pw.reject, false,
                                         JS_UNDEFINED);
            } else {
                JSValue err = workerlet::materialize_remote_error(
                    producer_ctx, workerlet::RemoteErrorInfo::make_error(err_msg),
                    stream_side_intrinsics(*rec, rec->producer_side));
                settle_and_clear_promise(producer_ctx, &done_pw.resolve, &done_pw.reject, true,
                                         err);
                JS_FreeValue(producer_ctx, err);
            }
        };
        run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                           rec->owner_generation, settle_pw);
        if (!ok) {
            binding_streams_.fail_from_producer(stream_id,
                                                workerlet::RemoteErrorInfo::make_error(err_msg));
            teardown_binding_stream(stream_id, true);
            return;
        }
        rec = binding_streams_.find(stream_id);
        ep_it = active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == active_binding_streams_.end()) {
            return;
        }
    }

    // 2. If producer called close() and all pending writes are admitted, enqueue END.
    if (ep_it->second.close_waiting && ep_it->second.pending_writes.empty() &&
        rec->state == workerlet::BindingStreamState::kOpen) {
        binding_streams_.enqueue_end(stream_id);
    }

    // 3. Drive consumer sink write/close one frame at a time.
    if (!ep_it->second.sink_write_inflight && !ep_it->second.sink_close_inflight &&
        !rec->queue.empty() && JS_IsObject(ep_it->second.writable_sink)) {
        ActiveBindingStream& writable_ep = ep_it->second;
        workerlet::BindingStreamFrame frame;
        if (binding_streams_.pop_frame(stream_id, &frame)) {
            auto drive_sink = [&]() {
                if (frame.type == workerlet::BindingStreamFrame::Type::kBytes) {
                    writable_ep.sink_write_inflight = true;
                    writable_ep.last_sink_write_bytes = frame.credit_bytes;
                    JSValue chunk = JS_NewUint8ArrayCopy(consumer_ctx, frame.data(), frame.size());
                    JSValue args[3] = {chunk, writable_ep.on_write_done_cb,
                                       writable_ep.on_write_err_cb};
                    call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "write", 3,
                                          args);
                    JS_FreeValue(consumer_ctx, chunk);
                } else if (frame.type == workerlet::BindingStreamFrame::Type::kValue) {
                    writable_ep.sink_write_inflight = true;
                    writable_ep.last_sink_write_bytes = frame.credit_bytes;
                    JSValue chunk = workerlet::neutral_to_js(consumer_ctx, frame.value);
                    JSValue args[3] = {chunk, writable_ep.on_write_done_cb,
                                       writable_ep.on_write_err_cb};
                    call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "write", 3,
                                          args);
                    JS_FreeValue(consumer_ctx, chunk);
                } else if (frame.type == workerlet::BindingStreamFrame::Type::kEnd) {
                    writable_ep.sink_close_inflight = true;
                    JSValue args[2] = {writable_ep.on_close_done_cb, writable_ep.on_close_err_cb};
                    call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "close", 2,
                                          args);
                }
            };
            run_in_stream_side(rec->consumer_side, rec->owner_binding_id, rec->owner_request_id,
                               rec->owner_generation, drive_sink);
        }
    }
}

void WorkerRuntime::teardown_binding_stream(uint64_t stream_id, bool notify_endpoints,
                                            bool release_only) {
    workerlet::BindingStreamRecord* rec_ptr = binding_streams_.find(stream_id);
    auto ep_it = active_binding_streams_.find(stream_id);
    if (rec_ptr == NULL && ep_it == active_binding_streams_.end()) {
        return;
    }
    workerlet::BindingStreamRecord rec_copy;
    bool had_rec = false;
    if (rec_ptr != NULL) {
        rec_copy = *rec_ptr;
        had_rec = true;
    }
    ActiveBindingStream ep;
    bool had_ep = false;
    if (ep_it != active_binding_streams_.end()) {
        ep = std::move(ep_it->second);
        active_binding_streams_.erase(ep_it);
        had_ep = true;
    }
    binding_streams_.close_and_erase(stream_id);

    if (!had_rec || !had_ep) {
        return;
    }
    JSContext* producer_ctx = stream_side_ctx(rec_copy, rec_copy.producer_side);
    JSContext* consumer_ctx = stream_side_ctx(rec_copy, rec_copy.consumer_side);
    const workerlet::RemoteErrorInfo reason =
        rec_copy.has_terminal_error ? rec_copy.terminal_error
                                    : workerlet::RemoteErrorInfo::make_dom_exception(
                                          "AbortError", "binding stream was canceled");

    if (notify_endpoints && !shutting_down_) {
        if (producer_ctx != NULL) {
            auto notify_prod = [&]() {
                if (release_only) {
                    if (JS_IsObject(ep.readable_source)) {
                        call_js_method_ignore(producer_ctx, ep.readable_source, "detach", 0, NULL);
                    }
                    return;
                }
                JSValue err = workerlet::materialize_remote_error(
                    producer_ctx, reason, stream_side_intrinsics(rec_copy, rec_copy.producer_side));
                if (JS_IsObject(ep.readable_source)) {
                    call_js_method_ignore(producer_ctx, ep.readable_source, "cancel", 1, &err);
                }
                if (JS_IsObject(ep.writable_proxy_ctrl)) {
                    call_js_method_ignore(producer_ctx, ep.writable_proxy_ctrl, "error", 1, &err);
                }
                while (!ep.pending_writes.empty()) {
                    PendingStreamWrite pw = std::move(ep.pending_writes.front());
                    ep.pending_writes.pop_front();
                    settle_and_clear_promise(producer_ctx, &pw.resolve, &pw.reject, true, err);
                }
                if (!JS_IsUndefined(ep.close_reject) || !JS_IsUndefined(ep.close_resolve)) {
                    settle_and_clear_promise(producer_ctx, &ep.close_resolve, &ep.close_reject,
                                             true, err);
                }
                JS_FreeValue(producer_ctx, err);
            };
            run_in_stream_side(rec_copy.producer_side, rec_copy.owner_binding_id,
                               rec_copy.owner_request_id, rec_copy.owner_generation, notify_prod);
        }
        if (consumer_ctx != NULL) {
            auto notify_cons = [&]() {
                if (release_only) {
                    if (JS_IsObject(ep.writable_sink)) {
                        call_js_method_ignore(consumer_ctx, ep.writable_sink, "detach", 0, NULL);
                    }
                    return;
                }
                JSValue err = workerlet::materialize_remote_error(
                    consumer_ctx, reason, stream_side_intrinsics(rec_copy, rec_copy.consumer_side));
                if (JS_IsObject(ep.readable_proxy_ctrl)) {
                    call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error", 1, &err);
                }
                if (!JS_IsUndefined(ep.pull_resolve) || !JS_IsUndefined(ep.pull_reject)) {
                    settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject, false,
                                             JS_UNDEFINED);
                }
                if (JS_IsObject(ep.writable_sink)) {
                    call_js_method_ignore(consumer_ctx, ep.writable_sink, "abort", 1, &err);
                }
                JS_FreeValue(consumer_ctx, err);
            };
            run_in_stream_side(rec_copy.consumer_side, rec_copy.owner_binding_id,
                               rec_copy.owner_request_id, rec_copy.owner_generation, notify_cons);
        }
    }

    // Unconditionally free every JSValue owned in producer_ctx and consumer_ctx.
    if (producer_ctx != NULL) {
        JS_FreeValue(producer_ctx, ep.readable_source);
        JS_FreeValue(producer_ctx, ep.writable_proxy_ctrl);
        JS_FreeValue(producer_ctx, ep.on_chunk_cb);
        JS_FreeValue(producer_ctx, ep.on_end_cb);
        JS_FreeValue(producer_ctx, ep.on_error_cb);
        while (!ep.pending_writes.empty()) {
            JS_FreeValue(producer_ctx, ep.pending_writes.front().resolve);
            JS_FreeValue(producer_ctx, ep.pending_writes.front().reject);
            ep.pending_writes.pop_front();
        }
        JS_FreeValue(producer_ctx, ep.close_resolve);
        JS_FreeValue(producer_ctx, ep.close_reject);
    }
    if (consumer_ctx != NULL) {
        JS_FreeValue(consumer_ctx, ep.readable_proxy_ctrl);
        JS_FreeValue(consumer_ctx, ep.pull_resolve);
        JS_FreeValue(consumer_ctx, ep.pull_reject);
        JS_FreeValue(consumer_ctx, ep.writable_sink);
        JS_FreeValue(consumer_ctx, ep.on_write_done_cb);
        JS_FreeValue(consumer_ctx, ep.on_write_err_cb);
        JS_FreeValue(consumer_ctx, ep.on_close_done_cb);
        JS_FreeValue(consumer_ctx, ep.on_close_err_cb);
    }
}

void WorkerRuntime::teardown_binding_streams_for_owner(uint64_t request_id,
                                                       uint64_t owner_generation) {
    const std::vector<uint64_t> ids =
        binding_streams_.collect_for_owner(request_id, owner_generation);
    for (size_t i = 0; i < ids.size(); ++i) {
        teardown_binding_stream(ids[i], true);
    }
    std::vector<uint64_t> sig_ids;
    for (auto it = active_signal_bridges_.begin(); it != active_signal_bridges_.end(); ++it) {
        if (it->second.owner_request_id == request_id &&
            it->second.owner_generation == owner_generation) {
            sig_ids.push_back(it->first);
        }
    }
    for (size_t i = 0; i < sig_ids.size(); ++i) {
        teardown_signal_bridge(sig_ids[i]);
    }
}

void WorkerRuntime::teardown_all_binding_streams_for_request(uint64_t request_id) {
    const std::vector<uint64_t> ids = binding_streams_.collect_for_request(request_id);
    for (size_t i = 0; i < ids.size(); ++i) {
        teardown_binding_stream(ids[i], true);
    }
    std::vector<uint64_t> sig_ids;
    for (auto it = active_signal_bridges_.begin(); it != active_signal_bridges_.end(); ++it) {
        if (it->second.owner_request_id == request_id) {
            sig_ids.push_back(it->first);
        }
    }
    for (size_t i = 0; i < sig_ids.size(); ++i) {
        teardown_signal_bridge(sig_ids[i]);
    }
}

void WorkerRuntime::teardown_all_binding_streams() {
    const std::vector<uint64_t> ids = binding_streams_.collect_all();
    for (size_t i = 0; i < ids.size(); ++i) {
        teardown_binding_stream(ids[i], false);
    }
    stream_work_queue_.clear();
    stream_work_set_.clear();
    while (!active_signal_bridges_.empty()) {
        teardown_signal_bridge(active_signal_bridges_.begin()->first);
    }
    signal_work_queue_.clear();
}

JSValue WorkerRuntime::on_user_binding_call_abort(JSContext* ctx, JSValueConst this_val, int argc,
                                                  JSValueConst* argv, int magic,
                                                  JSValueConst* func_data) {
    (void)this_val;
    (void)argc;
    (void)argv;
    (void)magic;
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return JS_UNDEFINED;
    }
    uint64_t call_id = 0;
    if (!workerlet::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
        return JS_UNDEFINED;
    }
    std::map<uint64_t, PendingBindingCall>::iterator found =
        self->pending_binding_calls_.find(call_id);
    if (found == self->pending_binding_calls_.end()) {
        return JS_UNDEFINED;
    }
    PendingBindingCall& call = found->second;
    if (call.state == BindingCallState::kSettled || call.state == BindingCallState::kCanceling) {
        return JS_UNDEFINED;
    }

    JSValue user_reason = JS_UNDEFINED;
    if (!JS_IsUndefined(call.user_signal)) {
        workerlet::binding_signal_read_reason(ctx, call.user_signal,
                                              &self->user_binding_intrinsics_, &user_reason);
    }
    if (JS_IsUndefined(user_reason)) {
        user_reason =
            workerlet::materialize_remote_error(ctx,
                                                workerlet::RemoteErrorInfo::make_dom_exception(
                                                    "AbortError", "The operation was aborted"),
                                                &self->user_binding_intrinsics_);
    }
    workerlet::capture_abort_reason(ctx, user_reason, &self->user_binding_intrinsics_,
                                    &call.cancel_reason);

    if (!JS_IsUndefined(call.user_reject)) {
        JSValue settle = JS_Call(ctx, call.user_reject, JS_UNDEFINED, 1, &user_reason);
        if (JS_IsException(settle)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, settle);
        JS_FreeValue(ctx, call.user_resolve);
        call.user_resolve = JS_UNDEFINED;
        JS_FreeValue(ctx, call.user_reject);
        call.user_reject = JS_UNDEFINED;
    }
    JS_FreeValue(ctx, user_reason);

    if (call.state == BindingCallState::kQueued) {
        self->binding_scheduler_.cancel_call(call.table_index, call_id);
        self->finish_binding_call(found);
        return JS_UNDEFINED;
    }

    if (!self->binding_scheduler_.in_turn()) {
        self->abort_binding_controller(call, true);
        self->finish_binding_call(found);
        return JS_UNDEFINED;
    }

    // Reentrancy guard active: defer Binding-side abort to the next turn.
    if (call.call_scope) {
        call.call_scope->cancelled = true;
    }
    call.state = BindingCallState::kCanceling;
    self->binding_scheduler_.enqueue_control(call_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::binding_fulfilled(JSContext* ctx, JSValueConst this_val, int argc,
                                         JSValueConst* argv, int magic, JSValueConst* func_data) {
    (void)this_val;
    (void)magic;
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return JS_UNDEFINED;
    }
    uint64_t call_id = 0;
    if (!workerlet::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
        return JS_UNDEFINED;
    }
    std::map<uint64_t, PendingBindingCall>::iterator found =
        self->pending_binding_calls_.find(call_id);
    if (found == self->pending_binding_calls_.end() ||
        found->second.state != BindingCallState::kDispatched) {
        self->dispose_late_binding_result(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
        return JS_UNDEFINED;
    }
    PendingBindingCall& call = found->second;
    JS_FreeValue(ctx, call.binding_result);
    call.binding_result = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    call.has_binding_error = false;
    call.state = BindingCallState::kSettled;
    self->binding_scheduler_.enqueue_result(call_id);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::binding_rejected(JSContext* ctx, JSValueConst this_val, int argc,
                                        JSValueConst* argv, int magic, JSValueConst* func_data) {
    (void)this_val;
    (void)magic;
    WorkerRuntime* self = g_worker;
    if (self == NULL || func_data == NULL) {
        return JS_UNDEFINED;
    }
    uint64_t call_id = 0;
    if (!workerlet::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
        return JS_UNDEFINED;
    }
    std::map<uint64_t, PendingBindingCall>::iterator found =
        self->pending_binding_calls_.find(call_id);
    if (found == self->pending_binding_calls_.end() ||
        found->second.state != BindingCallState::kDispatched) {
        return JS_UNDEFINED;
    }
    PendingBindingCall& call = found->second;
    const workerlet::BindingRpcIntrinsics* intrinsics =
        call.table_index < self->binding_tables_.size()
            ? &self->binding_tables_[call.table_index].intrinsics
            : NULL;
    workerlet::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, intrinsics,
                                    "binding call failed", &call.binding_error);
    call.has_binding_error = true;
    JS_FreeValue(ctx, call.binding_result);
    call.binding_result = JS_UNDEFINED;
    call.state = BindingCallState::kSettled;
    self->binding_scheduler_.enqueue_result(call_id);
    return JS_UNDEFINED;
}

// Takes ownership of `error`. Only a live dispatched call may enter the
// result queue; cancellation erases the table entry, so a late Promise
// reaction is an idempotent no-op.
void WorkerRuntime::settle_binding_call_error(uint64_t call_id,
                                              const BindingRuntimeMethodTable& table,
                                              JSValue error) {
    JSContext* ctx = table.ctx;
    std::map<uint64_t, PendingBindingCall>::iterator found = pending_binding_calls_.find(call_id);
    if (found == pending_binding_calls_.end() ||
        found->second.state != BindingCallState::kDispatched) {
        JS_FreeValue(ctx, error);
        return;
    }
    PendingBindingCall& call = found->second;
    workerlet::capture_remote_error(ctx, error, &table.intrinsics, "binding call failed",
                                    &call.binding_error);
    JS_FreeValue(ctx, error);
    call.has_binding_error = true;
    JS_FreeValue(ctx, call.binding_result);
    call.binding_result = JS_UNDEFINED;
    call.state = BindingCallState::kSettled;
    binding_scheduler_.enqueue_result(call_id);
}

JSValue WorkerRuntime::take_binding_exception(const BindingRuntimeMethodTable& table,
                                              const char* fallback) {
    JSContext* ctx = table.ctx;
    JSValue exception = JS_GetException(ctx);
    if (!JS_IsUndefined(exception) && !JS_IsNull(exception)) {
        return exception;
    }
    JS_FreeValue(ctx, exception);
    JSValue error = JS_NewError(ctx);
    JS_DefinePropertyValueStr(ctx, error, "message", JS_NewString(ctx, fallback), JS_PROP_C_W_E);
    return error;
}

// Binding RPC v2 (M4A/F10/R5): fair single-turn scheduler entry point
// invoked by BindingScheduler::on_check (immediate wake) or
// deadline_timer_callback. ALL six control-plane stages (including per-call
// timeout expirations and stale-entry dequeues) share one bounded per-turn
// `control_budget` (32) via `BindingScheduler::run_control_stages` with a
// rotating start cursor so control backlogs defer cleanly across turns
// while ordinary RPC dispatch/results proceed in the current turn.
bool WorkerRuntime::stage_expire_binding_calls(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->expire_binding_calls(budget);
}

bool WorkerRuntime::stage_expire_binding_handles(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->expire_binding_handles(budget);
}

bool WorkerRuntime::stage_pump_binding_control_frames(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->pump_binding_control_frames(budget);
}

bool WorkerRuntime::stage_pump_binding_signal_bridges(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->pump_binding_signal_bridges(budget);
}

bool WorkerRuntime::stage_pump_binding_handle_disposals(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->pump_binding_handle_disposals(budget);
}

bool WorkerRuntime::stage_pump_binding_streams(size_t* budget, void* opaque) {
    return static_cast<WorkerRuntime*>(opaque)->pump_binding_streams(budget);
}

void WorkerRuntime::binding_scheduler_turn(void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (self == NULL || self->shutting_down_ || self->binding_tables_.empty()) {
        return;
    }
    static const workerlet::BindingScheduler::ControlStageCallback kStages[6] = {
        stage_expire_binding_calls,          stage_expire_binding_handles,
        stage_pump_binding_control_frames,   stage_pump_binding_signal_bridges,
        stage_pump_binding_handle_disposals, stage_pump_binding_streams,
    };
    self->binding_scheduler_.run_control_stages(kStages, 6, self);
    if (!self->shutting_down_) {
        self->pump_binding_calls();
        self->pump_binding_results();
    }
    self->flush_all_unscoped_binding_user_timing();
}

bool WorkerRuntime::has_expired_binding_call(uint64_t now) const {
    for (std::map<uint64_t, PendingBindingCall>::const_iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end(); ++it) {
        const PendingBindingCall& call = it->second;
        if (call.has_custom_timeout && call.deadline_ns != 0 && now >= call.deadline_ns &&
            call.state != BindingCallState::kCanceling &&
            call.state != BindingCallState::kSettled) {
            return true;
        }
    }
    return false;
}

void WorkerRuntime::expire_single_binding_call(
    std::map<uint64_t, PendingBindingCall>::iterator found, bool cancel_from_scheduler) {
    if (found == pending_binding_calls_.end()) {
        return;
    }
    PendingBindingCall& call = found->second;
    if (cancel_from_scheduler && call.state == BindingCallState::kQueued) {
        binding_scheduler_.cancel_call(call.table_index, found->first);
    }
    call.cancel_reason.kind = workerlet::BindingAbortReason::Kind::kRemoteError;
    call.cancel_reason.error =
        workerlet::RemoteErrorInfo::make_dom_exception("TimeoutError", "binding call timed out");
    if (call.state == BindingCallState::kDispatched) {
        abort_binding_controller(call, true);
    }
    if (!JS_IsUndefined(call.user_reject)) {
        UserRequestTokenGuard token_guard(this, call.request_id, call.owner_generation);
        JSValue error = workerlet::materialize_remote_error(ctx_, call.cancel_reason.error,
                                                            &user_binding_intrinsics_);
        JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
        if (JS_IsException(settle)) {
            JSValue exc = JS_GetException(ctx_);
            JS_FreeValue(ctx_, exc);
        }
        JS_FreeValue(ctx_, settle);
        JS_FreeValue(ctx_, error);
    }
    finish_binding_call(found);
}

// Cancels up to `*control_budget` calls whose per-call `timeoutMs` deadline
// has elapsed with a structured TimeoutError DOMException without aborting
// the parent request. Returns true if additional expired calls remain for
// the next scheduler turn.
bool WorkerRuntime::expire_binding_calls(size_t* control_budget) {
    if (pending_binding_calls_.empty() || control_budget == NULL) {
        return false;
    }
    const uint64_t now = uv_hrtime();
    bool more_expired = false;
    for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end() && !shutting_down_;) {
        PendingBindingCall& call = it->second;
        if (!call.has_custom_timeout ||
            !workerlet::is_binding_call_expired(now, call.deadline_ns) ||
            call.state == BindingCallState::kCanceling ||
            call.state == BindingCallState::kSettled) {
            ++it;
            continue;
        }
        if (*control_budget == 0) {
            more_expired = true;
            break;
        }
        --(*control_budget);
        std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
        expire_single_binding_call(doomed, true);
    }
    return more_expired && !shutting_down_;
}

bool WorkerRuntime::pump_binding_control_frames(size_t* control_budget) {
    if (control_budget == NULL) {
        return false;
    }
    while (*control_budget > 0 && !shutting_down_) {
        uint64_t item_id = 0;
        if (!binding_scheduler_.pop_next_control(&item_id)) {
            break;
        }
        --(*control_budget);
        std::map<uint64_t, PendingBindingCall>::iterator found =
            pending_binding_calls_.find(item_id);
        if (found == pending_binding_calls_.end() ||
            found->second.state != BindingCallState::kCanceling) {
            continue;
        }
        abort_binding_controller(found->second, true);
        finish_binding_call(found);
    }
    return binding_scheduler_.pending_controls() > 0 && !shutting_down_;
}

// Dispatches up to `max_dispatches_per_turn` queued calls round-robin
// across Binding runtimes on the worker's single thread.
void WorkerRuntime::pump_binding_calls() {
    if (binding_tables_.empty() || binding_scheduler_.pending_calls() == 0) {
        return;
    }
    const size_t budget = binding_scheduler_.config().max_dispatches_per_turn;
    for (size_t dispatched = 0; dispatched < budget && !poisoned_ && !shutting_down_;
         ++dispatched) {
        uint64_t call_id = 0;
        if (!binding_scheduler_.pop_next_call(&call_id)) {
            break;
        }
        std::map<uint64_t, PendingBindingCall>::iterator found =
            pending_binding_calls_.find(call_id);
        if (found == pending_binding_calls_.end()) {
            continue;
        }
        PendingBindingCall& call = found->second;
        if (call.state != BindingCallState::kQueued) {
            continue;
        }
        // T2/R5: Re-check the effective call deadline at dequeue time so a
        // queued call deferred by a saturated control budget never enters
        // its Binding provider method after expiry.
        if (workerlet::is_binding_call_expired(uv_hrtime(), call.deadline_ns)) {
            expire_single_binding_call(found, false);
            continue;
        }
        call.state = BindingCallState::kDispatched;
        BindingDispatchScope dispatch_scope(this);
        BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                          current_binding_call_scope_, call.binding_id,
                                          call.request_id, call.call_scope);
        const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
        JSContext* ctx = table.ctx;
        JSValueConst receiver = table.factory_object;
        JSValue method = JS_UNDEFINED;
        if (call.handle_id != 0) {
            const workerlet::BindingHandleRecord* hrec = binding_handles_.find(call.handle_id);
            auto hit = active_binding_handles_.find(call.handle_id);
            if (hrec == NULL || hrec->state != workerlet::BindingHandleState::kActive ||
                (hrec->lease_deadline_ns != 0 && uv_hrtime() >= hrec->lease_deadline_ns) ||
                hit == active_binding_handles_.end() || !JS_IsObject(hit->second.target_obj)) {
                JSValue err = workerlet::materialize_remote_error(
                    ctx,
                    workerlet::RemoteErrorInfo::make_dom_exception(
                        "InvalidStateError", "binding handle is disposed or expired"),
                    &table.intrinsics);
                settle_binding_call_error(call_id, table, err);
                continue;
            }
            receiver = hit->second.target_obj;
            // F7: Dispatch strictly through the callable snapshotted at
            // export time without touching mutable properties/getters.
            auto mit = hit->second.method_fns.find(call.method);
            if (mit == hit->second.method_fns.end() || !JS_IsFunction(ctx, mit->second)) {
                JSValue error = JS_NewError(ctx);
                JS_DefinePropertyValueStr(ctx, error, "message",
                                          JS_NewString(ctx, "binding method is unavailable"),
                                          JS_PROP_C_W_E);
                settle_binding_call_error(call_id, table, error);
                continue;
            }
            method = JS_DupValue(ctx, mit->second);
        } else {
            method = JS_GetPropertyStr(ctx, receiver, call.method.c_str());
            if (JS_IsException(method)) {
                JS_FreeValue(ctx, method);
                settle_binding_call_error(
                    call_id, table, take_binding_exception(table, "binding method lookup failed"));
                continue;
            }
            if (!JS_IsFunction(ctx, method)) {
                JS_FreeValue(ctx, method);
                JSValue error = JS_NewError(ctx);
                JS_DefinePropertyValueStr(ctx, error, "message",
                                          JS_NewString(ctx, "binding method is unavailable"),
                                          JS_PROP_C_W_E);
                settle_binding_call_error(call_id, table, error);
                continue;
            }
        }
        BindingCloneContext mat_ctx;
        mat_ctx.self = this;
        mat_ctx.request_id = call.request_id;
        mat_ctx.owner_generation = call.owner_generation;
        mat_ctx.binding_id = call.binding_id;
        mat_ctx.table_index = call.table_index;
        mat_ctx.side = workerlet::BindingStreamSide::kBinding;
        workerlet::BindingCloneHooks mat_hooks;
        mat_hooks.materialize = materialize_binding_object;
        mat_hooks.opaque = &mat_ctx;
        JSValue input = workerlet::neutral_to_js_ex(ctx, call.input, &mat_hooks);
        if (JS_IsException(input)) {
            teardown_unmaterialized_streams_in_value(call.input);
        }
        // F3: Release the queued input neutral payload and its 3-tier
        // ledger reservation immediately upon materialization.
        call.input = workerlet::NeutralValue();
        if (call.input_frame_reserved) {
            binding_ledger_.release_frame(call.request_id, call.binding_id,
                                          call.input_accounted_bytes);
            call.input_frame_reserved = false;
            call.input_accounted_bytes = 0;
        }
        JSValue call_object = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(input) || JS_IsException(call_object)) {
            JS_FreeValue(ctx, input);
            JS_FreeValue(ctx, call_object);
            JS_FreeValue(ctx, method);
            settle_binding_call_error(call_id, table,
                                      take_binding_exception(table, "binding call setup failed"));
            continue;
        }
        bool call_object_ok = JS_SetPropertyStr(ctx, call_object, "requestId",
                                                JS_NewBigUint64(ctx, call.request_id)) >= 0 &&
                              JS_SetPropertyStr(ctx, call_object, "deadline",
                                                JS_NewBigUint64(ctx, call.deadline_ns)) >= 0;
        if (!JS_IsUndefined(call.abort_controller)) {
            JSValue signal = binding_abort_signal(table, call.abort_controller);
            if (JS_IsException(signal)) {
                JS_FreeValue(ctx, signal);
                call_object_ok = false;
            } else if (JS_SetPropertyStr(ctx, call_object, "signal", signal) < 0) {
                call_object_ok = false;
            }
        } else {
            call_object_ok =
                JS_SetPropertyStr(ctx, call_object, "signal", JS_UNDEFINED) >= 0 && call_object_ok;
        }
        call_object_ok = call_object_ok && JS_FreezeObject(ctx, call_object) >= 0;
        if (!call_object_ok) {
            JS_FreeValue(ctx, input);
            JS_FreeValue(ctx, call_object);
            JS_FreeValue(ctx, method);
            settle_binding_call_error(
                call_id, table, take_binding_exception(table, "binding call metadata failed"));
            continue;
        }
        JSValue args[2] = {input, call_object};
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        if (call.step_into_binding) {
            call.step_into_binding = false;
            for (size_t ti = 0; ti < inspector_targets_.size(); ++ti) {
                InspectorTarget* btarget = inspector_targets_[ti];
                if (btarget && btarget->kind == workerlet::protocol::kInspectorTargetBinding &&
                    btarget->binding_table_index == call.table_index && btarget->session &&
                    btarget->client_connected && btarget->saw_debugger_enable && !btarget->paused) {
                    (void)QJS_CdpRequestFastPause(btarget->session);
                    break;
                }
            }
        }
#endif
        JSValue result = JS_Call(ctx, method, receiver, 2, args);
        JS_FreeValue(ctx, input);
        JS_FreeValue(ctx, call_object);
        JS_FreeValue(ctx, method);
        if (JS_IsException(result)) {
            const bool interrupted = binding_interrupted_call_id_ == call_id;
            JS_FreeValue(ctx, result);
            settle_binding_call_error(call_id, table,
                                      take_binding_exception(table, "binding call threw"));
            if (interrupted) {
                enter_poison("binding call interrupted");
                break;
            }
            continue;
        }
        // §5.2: Promise.resolve() unifies sync and async returns.
        JSValue resolved = JS_Call(ctx, table.promise_resolve, table.promise_ctor, 1, &result);
        JS_FreeValue(ctx, result);
        if (JS_IsException(resolved)) {
            JS_FreeValue(ctx, resolved);
            settle_binding_call_error(
                call_id, table,
                take_binding_exception(table, "binding result normalization failed"));
            continue;
        }
        JSValue data = workerlet::binding_call_id_to_js(ctx, call_id);
        JSValue on_fulfilled =
            JS_NewCFunctionData2(ctx, binding_fulfilled, "onFulfilled", 1, 0, 1, &data);
        JSValue on_rejected =
            JS_NewCFunctionData2(ctx, binding_rejected, "onRejected", 1, 0, 1, &data);
        JS_FreeValue(ctx, data);
        if (JS_IsException(on_fulfilled) || JS_IsException(on_rejected)) {
            JS_FreeValue(ctx, on_fulfilled);
            JS_FreeValue(ctx, on_rejected);
            JS_FreeValue(ctx, resolved);
            settle_binding_call_error(
                call_id, table, take_binding_exception(table, "binding settlement setup failed"));
            continue;
        }
        JSValue handlers[2] = {on_fulfilled, on_rejected};
        JSValue then_result = JS_Call(ctx, table.promise_then, resolved, 2, handlers);
        JS_FreeValue(ctx, on_fulfilled);
        JS_FreeValue(ctx, on_rejected);
        JS_FreeValue(ctx, resolved);
        if (JS_IsException(then_result)) {
            JS_FreeValue(ctx, then_result);
            settle_binding_call_error(call_id, table,
                                      take_binding_exception(table, "binding settlement failed"));
            continue;
        }
        JS_FreeValue(ctx, then_result);
    }
}

// Resolves/rejects up to `max_results_per_turn` User-side promises from
// settled Binding calls (runs in the User phase; values & structured
// errors cross cleanly without sharing JSValues).
void WorkerRuntime::pump_binding_results() {
    const size_t budget = binding_scheduler_.config().max_results_per_turn;
    for (size_t delivered = 0; delivered < budget; ++delivered) {
        uint64_t call_id = 0;
        if (!binding_scheduler_.pop_next_result(&call_id)) {
            break;
        }
        std::map<uint64_t, PendingBindingCall>::iterator found =
            pending_binding_calls_.find(call_id);
        if (found == pending_binding_calls_.end()) {
            continue;
        }
        PendingBindingCall& call = found->second;
        if (call.state != BindingCallState::kSettled) {
            continue;
        }
        const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
        JSContext* binding_ctx = table.ctx;
        // A native method can finish between timer ticks. Check before
        // transferring any result or exposing a late native error.
        if (call.has_custom_timeout && !inspector_paused_count_ &&
            workerlet::is_binding_call_expired(uv_hrtime(), call.deadline_ns)) {
            if (!call.has_binding_error) {
                dispose_late_binding_result(binding_ctx, call.binding_result);
            }
            expire_single_binding_call(found, false);
            continue;
        }
        JSValue handler = call.has_binding_error ? call.user_reject : call.user_resolve;
        JSValue payload = JS_UNDEFINED;
        if (!call.has_binding_error) {
            // Clone the Binding value (including stream proxies) into User.
            workerlet::NeutralValue neutral;
            std::string clone_error;
            BindingCloneContext cap_ctx;
            cap_ctx.self = this;
            cap_ctx.request_id = call.request_id;
            cap_ctx.owner_generation = call.owner_generation;
            cap_ctx.binding_id = call.binding_id;
            cap_ctx.table_index = call.table_index;
            cap_ctx.side = workerlet::BindingStreamSide::kBinding;
            cap_ctx.reserve_ledger_bytes = true;
            workerlet::BindingCloneHooks cap_hooks;
            cap_hooks.try_capture = try_capture_binding_object;
            cap_hooks.reserve_bytes = reserve_binding_clone_bytes;
            cap_hooks.opaque = &cap_ctx;
            if (!workerlet::neutral_from_js_ex(binding_ctx, call.binding_result, &neutral,
                                               &clone_error, &cap_hooks)) {
                rollback_opened_proxies(cap_ctx);
                payload = JS_NewError(ctx_);
                JS_DefinePropertyValueStr(
                    ctx_, payload, "message",
                    JS_NewString(ctx_, ("binding result is not cloneable: " + clone_error).c_str()),
                    JS_PROP_C_W_E);
                handler = call.user_reject;
            } else {
                std::string commit_err;
                if (!prepare_opened_proxies(cap_ctx, &commit_err)) {
                    rollback_opened_proxies(cap_ctx);
                    payload = JS_NewError(ctx_);
                    JS_DefinePropertyValueStr(
                        ctx_, payload, "message",
                        JS_NewString(ctx_, commit_err.empty()
                                               ? "binding result commit preparation failed"
                                               : commit_err.c_str()),
                        JS_PROP_C_W_E);
                    handler = call.user_reject;
                } else {
                    UserRequestTokenGuard token_guard(this, call.request_id, call.owner_generation);
                    BindingCloneContext mat_ctx;
                    mat_ctx.self = this;
                    mat_ctx.request_id = call.request_id;
                    mat_ctx.owner_generation = call.owner_generation;
                    mat_ctx.binding_id = call.binding_id;
                    mat_ctx.table_index = call.table_index;
                    mat_ctx.side = workerlet::BindingStreamSide::kUser;
                    workerlet::BindingCloneHooks mat_hooks;
                    mat_hooks.materialize = materialize_binding_object;
                    mat_hooks.opaque = &mat_ctx;
                    payload = workerlet::neutral_to_js_ex(ctx_, neutral, &mat_hooks);
                    neutral = workerlet::NeutralValue();
                    if (cap_ctx.reserved_bytes > 0) {
                        binding_ledger_.release_bytes(call.request_id, call.binding_id,
                                                      cap_ctx.reserved_bytes);
                        cap_ctx.reserved_bytes = 0;
                    }
                    if (JS_IsException(payload)) {
                        JSValue exc = JS_GetException(ctx_);
                        JS_FreeValue(ctx_, exc);
                        rollback_opened_proxies(cap_ctx);
                        payload = JS_NewError(ctx_);
                        JS_DefinePropertyValueStr(
                            ctx_, payload, "message",
                            JS_NewString(ctx_, "binding result materialization failed"),
                            JS_PROP_C_W_E);
                        handler = call.user_reject;
                    } else if (!commit_opened_proxies(cap_ctx, &commit_err)) {
                        JS_FreeValue(ctx_, payload);
                        rollback_opened_proxies(cap_ctx);
                        payload = JS_NewError(ctx_);
                        JS_DefinePropertyValueStr(
                            ctx_, payload, "message",
                            JS_NewString(ctx_, commit_err.empty() ? "binding result commit failed"
                                                                  : commit_err.c_str()),
                            JS_PROP_C_W_E);
                        handler = call.user_reject;
                    }
                }
            }
        } else {
            payload = workerlet::materialize_remote_error(ctx_, call.binding_error,
                                                          &user_binding_intrinsics_);
        }
        if (!JS_IsUndefined(handler)) {
            UserRequestTokenGuard settle_guard(this, call.request_id, call.owner_generation);
            JSValue settle = JS_Call(ctx_, handler, JS_UNDEFINED, 1, &payload);
            if (JS_IsException(settle)) {
                JSValue exc = JS_GetException(ctx_);
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, settle);
        }
        JS_FreeValue(ctx_, payload);
        finish_binding_call(found);
    }
}

// Frees every cross-runtime JSValue a pending call owns and detaches any
// User AbortSignal listener so long-lived signals never retain settled calls.
void WorkerRuntime::self_finish_binding_call(PendingBindingCall& call) {
    teardown_unmaterialized_streams_in_value(call.input);
    call.input = workerlet::NeutralValue();
    if (call.input_frame_reserved) {
        binding_ledger_.release_frame(call.request_id, call.binding_id, call.input_accounted_bytes);
        call.input_frame_reserved = false;
        call.input_accounted_bytes = 0;
    }
    if (call.table_index < binding_tables_.size()) {
        JSContext* ctx = binding_tables_[call.table_index].ctx;
        if (ctx != NULL) {
            if (!JS_IsUndefined(call.abort_controller)) {
                JS_FreeValue(ctx, call.abort_controller);
                call.abort_controller = JS_UNDEFINED;
            }
            JS_FreeValue(ctx, call.binding_result);
            call.binding_result = JS_UNDEFINED;
        }
    }
    if (ctx_ != NULL) {
        if (!JS_IsUndefined(call.user_signal) && !JS_IsUndefined(call.user_abort_listener)) {
            workerlet::binding_signal_remove_abort_listener(
                ctx_, call.user_signal, call.user_abort_listener, &user_binding_intrinsics_);
        }
        JS_FreeValue(ctx_, call.user_abort_listener);
        call.user_abort_listener = JS_UNDEFINED;
        JS_FreeValue(ctx_, call.user_signal);
        call.user_signal = JS_UNDEFINED;
        JS_FreeValue(ctx_, call.user_resolve);
        call.user_resolve = JS_UNDEFINED;
        JS_FreeValue(ctx_, call.user_reject);
        call.user_reject = JS_UNDEFINED;
    }
    if (call.call_scope != NULL) {
        if (call.call_scope->has_user_timing && call.table_index < binding_tables_.size()) {
            call.call_scope->has_user_timing = false;
            clear_binding_user_timing_scope(binding_tables_[call.table_index],
                                            call.call_scope->call_id);
        }
        release_binding_call_scope(call.call_scope);
        call.call_scope = NULL;
    }
    if (call.owner_scope != NULL) {
        if (--call.owner_scope->refs == 0) {
            delete call.owner_scope;
        }
        call.owner_scope = NULL;
    }
}

void WorkerRuntime::finish_binding_call(std::map<uint64_t, PendingBindingCall>::iterator found) {
    if (found == pending_binding_calls_.end()) {
        return;
    }
    const uint64_t request_id = found->second.request_id;
    const std::string binding_id = found->second.binding_id;
    self_finish_binding_call(found->second);
    pending_binding_calls_.erase(found);
    binding_ledger_.release_call(request_id, binding_id);
}

// Exact-owner Binding teardown family (module-worker-runtime.md §4.3):
// unconditionally matches (request_id, owner_generation), treating
// owner_generation == 0 as an ordinary exact generation (never a wildcard).
void WorkerRuntime::cancel_binding_calls_for_owner(uint64_t request_id, uint64_t owner_generation) {
    for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end();) {
        PendingBindingCall& call = it->second;
        if (call.request_id != request_id || call.owner_generation != owner_generation) {
            ++it;
            continue;
        }
        if (call.state == BindingCallState::kQueued) {
            binding_scheduler_.cancel_call(call.table_index, it->first);
        }
        if (call.state == BindingCallState::kDispatched ||
            call.state == BindingCallState::kCanceling) {
            abort_binding_controller(call, call.state == BindingCallState::kCanceling);
        }
        if (!JS_IsUndefined(call.user_reject)) {
            UserRequestTokenGuard cancel_guard(this, call.request_id, call.owner_generation);
            JSValue error = JS_NewError(ctx_);
            JS_DefinePropertyValueStr(ctx_, error, "message",
                                      JS_NewString(ctx_, "binding call was canceled"),
                                      JS_PROP_C_W_E);
            JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
            if (JS_IsException(settle)) {
                JSValue exc = JS_GetException(ctx_);
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, settle);
            JS_FreeValue(ctx_, error);
        }
        std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
        finish_binding_call(doomed);
    }
    teardown_binding_streams_for_owner(request_id, owner_generation);
    teardown_binding_handles_for_owner(request_id, owner_generation);
}

// Full-request Binding teardown family: allowed ONLY from enter_poison()
// and begin_graceful_shutdown() (and fallback when token is already NULL).
void WorkerRuntime::cancel_all_binding_calls_for_request(uint64_t request_id) {
    for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end();) {
        PendingBindingCall& call = it->second;
        if (call.request_id != request_id) {
            ++it;
            continue;
        }
        if (call.state == BindingCallState::kQueued) {
            binding_scheduler_.cancel_call(call.table_index, it->first);
        }
        if (call.state == BindingCallState::kDispatched ||
            call.state == BindingCallState::kCanceling) {
            abort_binding_controller(call, call.state == BindingCallState::kCanceling);
        }
        if (!JS_IsUndefined(call.user_reject)) {
            UserRequestTokenGuard cancel_guard(this, call.request_id, call.owner_generation);
            JSValue error = JS_NewError(ctx_);
            JS_DefinePropertyValueStr(ctx_, error, "message",
                                      JS_NewString(ctx_, "binding call was canceled"),
                                      JS_PROP_C_W_E);
            JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
            if (JS_IsException(settle)) {
                JSValue exc = JS_GetException(ctx_);
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, settle);
            JS_FreeValue(ctx_, error);
        }
        std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
        finish_binding_call(doomed);
    }
    teardown_all_binding_streams_for_request(request_id);
    teardown_all_binding_handles_for_request(request_id);
}

} // namespace worker
} // namespace workerlet
