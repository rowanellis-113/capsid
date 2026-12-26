#include "worker/worker_runtime_internal.h"

namespace workerlet {
namespace worker {

bool WorkerRuntime::install_channel_natives(JSContext* ctx, JSValue core, bool binding) {
    return JS_DefinePropertyValueStr(ctx, core, "workerletUserRuntime", JS_NewBool(ctx, !binding),
                                     0) >= 0 &&
           define_native(ctx, core, "workerletInstallMicrotaskReporter",
                         js_install_microtask_reporter, 1) &&
           define_native(ctx, core, "workerletChannelLimits", js_channel_limits, 0) &&
           define_native(ctx, core, "workerletChannelContext",
                         binding ? js_bridge_forbidden : js_channel_context, 0) &&
           define_native(ctx, core, "workerletChannelCheckContext",
                         binding ? js_bridge_forbidden : js_channel_check_context, 1) &&
           define_native(ctx, core, "workerletChannelOpen",
                         binding ? js_bridge_forbidden : js_channel_open, 3) &&
           define_native(ctx, core, "workerletFetchUpgradeOpen",
                         binding ? js_bridge_forbidden : js_fetch_upgrade_open, 4) &&
           define_native(ctx, core, "workerletFetchUpgradeAccept",
                         binding ? js_bridge_forbidden : js_fetch_upgrade_accept, 1) &&
           define_native(ctx, core, "workerletFetchBodyConsume",
                         binding ? js_bridge_forbidden : js_fetch_body_consume, 2) &&
           define_native(ctx, core, "workerletFetchReadPending", js_fetch_read_pending, 1) &&
           define_native(ctx, core, "workerletStreamBufferAlias", js_stream_buffer_alias, 1) &&
           define_native(ctx, core, "workerletStreamObservePromise", js_stream_observe_promise,
                         1) &&
           define_native(ctx, core, "workerletChannelCancelDial",
                         binding ? js_bridge_forbidden : js_channel_cancel_dial, 1) &&
           define_native(ctx, core, "workerletChannelAttach",
                         binding ? js_bridge_forbidden : js_channel_attach, 4) &&
           define_native(ctx, core, "workerletChannelActivate",
                         binding ? js_bridge_forbidden : js_channel_activate, 1) &&
           define_native(ctx, core, "workerletChannelCouple",
                         binding ? js_bridge_forbidden : js_channel_couple, 2) &&
           define_native(ctx, core, "workerletChannelLocalClose",
                         binding ? js_bridge_forbidden : js_channel_local_close, 1) &&
           define_native(ctx, core, "workerletChannelEncodeText", js_channel_encode_text, 1) &&
           define_native(ctx, core, "workerletChannelValueKind", js_channel_value_kind, 1) &&
           define_native(ctx, core, "workerletChannelSend",
                         binding ? js_bridge_forbidden : js_channel_send, 3) &&
           define_native(ctx, core, "workerletChannelClose",
                         binding ? js_bridge_forbidden : js_channel_close, 3) &&
           define_native(ctx, core, "workerletChannelEventStarted",
                         binding ? js_bridge_forbidden : js_channel_event_started, 1) &&
           define_native(ctx, core, "workerletChannelQueueTask",
                         binding ? js_bridge_forbidden : js_channel_queue_task, 1) &&
           define_native(ctx, core, "workerletChannelEventSettled",
                         binding ? js_bridge_forbidden : js_channel_event_settled, 1);
}

JSValue WorkerRuntime::js_install_microtask_reporter(JSContext* ctx, JSValueConst, int argc,
                                                     JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "invalid microtask error reporter");
    if (g_worker->bootstrapping_binding_runtime_)
        return JS_UNDEFINED;
    JS_FreeValue(ctx, g_worker->microtask_error_reporter_);
    g_worker->microtask_error_reporter_ = JS_DupValue(ctx, argv[0]);
    JS_SetMicrotaskExceptionHook(JS_GetRuntime(ctx), scoped_microtask_exception, g_worker);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_context(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    if (!g_worker || !g_worker->current_token_)
        return JS_NewBigUint64(ctx, 0);
    const RequestToken* token = g_worker->current_token_;
    // This numeric identity does not retain the HTTP token.
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    return JS_NewBigUint64(ctx, origin);
}

JSValue WorkerRuntime::throw_channel_origin_error(JSContext* ctx) {
    static const char message[] =
        "Cannot perform I/O on a WebSocket or native stream outside its owning request: "
        "this resource belongs to a different request or an ended request context. "
        "(resource: WebSocket/Native)";
    JSValue error = JS_NewError(ctx);
    if (JS_IsException(error))
        return JS_EXCEPTION;
    JSValue text = JS_NewString(ctx, message);
    if (JS_IsException(text)) {
        JS_FreeValue(ctx, error);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, error, "message", text,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, error);
        return JS_EXCEPTION;
    }
    return JS_Throw(ctx, error);
}

JSValue WorkerRuntime::js_channel_check_context(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    uint64_t origin = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &origin, argv[0]))
        return JS_EXCEPTION;
    const RequestToken* token =
        g_worker->require_active_request(ctx, 0, false, false, "channel context");
    if (!token)
        return JS_EXCEPTION;
    const uint64_t active_origin = (token->connection_id || token->connection_dial_id)
                                       ? token->origin_generation
                                       : token->generation;
    if (origin != active_origin)
        return throw_channel_origin_error(ctx);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_limits(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    if (!g_worker)
        return JS_ThrowInternalError(ctx, "worker unavailable");
    const auto& limits = g_worker->config_.channel_limits;
    JSValue result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "message", JS_NewInt64(ctx, limits.max_message_bytes));
    JS_SetPropertyStr(ctx, result, "queue", JS_NewInt64(ctx, limits.per_channel_queue_bytes));
    JS_SetPropertyStr(ctx, result, "send", JS_NewInt64(ctx, limits.send_budget_bytes));
    return result;
}

JSValue WorkerRuntime::js_channel_attach(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t request_id = 0;
    if (!g_worker || argc < 4 || JS_ToBigUint64(ctx, &request_id, argv[0]) ||
        !JS_IsFunction(ctx, argv[3]))
        return JS_ThrowTypeError(ctx, "invalid WebSocket transfer");
    RequestToken* token =
        g_worker->require_active_request(ctx, request_id, true, false, "channel attach");
    if (!token)
        return JS_EXCEPTION;
    auto response = g_worker->responses_.find(request_id);
    if (!g_worker->channels_ || response == g_worker->responses_.end() ||
        response->second.upgrade_channel_id == 0)
        return JS_ThrowTypeError(ctx, "request is not a negotiated WebSocket upgrade");
    const uint32_t id = response->second.upgrade_channel_id;
    size_t retained_local_scopes = 0;
    for (const auto& item : g_worker->connections_)
        if (item.second.transport_disconnected && item.second.local_outgoing_open)
            ++retained_local_scopes;
    if (retained_local_scopes >= g_worker->config_.channel_limits.max_channels)
        return JS_ThrowRangeError(ctx, "WebSocket owner budget exceeded");
    workerlet::ChannelEntry entry;
    if (!g_worker->channels_->registry().find(id, &entry) || g_worker->connections_.count(id))
        return JS_ThrowTypeError(ctx, "WebSocket already transferred");
    workerlet::protocol::Frame head;
    if (!encode_response_head(ctx, request_id, 101, argv[1], argv[2], false, false, &head))
        return JS_ThrowTypeError(ctx, "invalid WebSocket response headers");
    head.version = workerlet::protocol::kVersion;
    head.flags = workerlet::protocol::kFlagResponseUpgrade;
    workerlet::protocol::UpgradeTail tail;
    tail.channel_id = id;
    tail.max_message_bytes = entry.max_message_bytes;
    workerlet::protocol::encode_upgrade_tail(tail, &head.payload);
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise))
        return promise;
    try {
        auto inserted = g_worker->connections_.emplace(id, ConnectionOwner());
        auto& owner = inserted.first->second;
        owner.request_id = request_id;
        owner.origin_generation = token->generation;
        owner.awaiting_activation = true;
        const uint64_t now = uv_hrtime();
        const uint64_t wait_ns = 10000000000ULL;
        const uint64_t deadline = now > std::numeric_limits<uint64_t>::max() - wait_ns
                                      ? std::numeric_limits<uint64_t>::max()
                                      : now + wait_ns;
        owner.coupling_deadline_ns =
            token->deadline_ns ? std::min(deadline, token->deadline_ns) : deadline;
        g_worker->retain_token(token);
        owner.coupling_token = token;
        token->upgrade_source_channel = id;
        owner.handshake = std::move(head);
        owner.callback = JS_DupValue(ctx, argv[3]);
        owner.resolve = resolving[0];
        owner.reject = resolving[1];
    } catch (const std::bad_alloc&) {
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, promise);
        return JS_ThrowOutOfMemory(ctx);
    }
    // Resolving functions now belong to the connection owner. A pump
    // failure may follow a committed 101; never free the old local
    // handles a second time or pretend the transfer rolled back.
    try {
        g_worker->pump_channels();
    } catch (const std::bad_alloc&) {
        g_worker->enter_poison("native channel pump allocation failed");
    }
    return promise;
}

JSValue WorkerRuntime::js_channel_activate(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    uint32_t id = 0;
    if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
        return JS_EXCEPTION;
    const RequestToken* token =
        g_worker->require_active_request(ctx, 0, false, false, "channel activation");
    if (!token)
        return JS_EXCEPTION;
    auto found = g_worker->connections_.find(id);
    if (found == g_worker->connections_.end() || found->second.dial_id ||
        !found->second.committed || !found->second.awaiting_activation || found->second.abandoned)
        return JS_ThrowTypeError(ctx, "invalid WebSocket coupling");
    auto& owner = found->second;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (owner.origin_generation != origin &&
        (!owner.has_handshake_origin_generation || owner.handshake_origin_generation != origin))
        return JS_ThrowTypeError(
            ctx, "Cannot couple WebSocket outside its owning request: owned by a different "
                 "request");
    // A peer terminal may already be awaiting the JS coupling decision.
    // Activating that owner delivers its terminal, without reviving I/O.
    if (!g_worker->channels_->registry().find(id, nullptr) && !owner.close_event_queued)
        return JS_ThrowTypeError(ctx, "WebSocket closed before coupling");
    owner.awaiting_activation = false;
    owner.connection_promoted = true;
    owner.local_outgoing_open = !owner.resources_closed && !(argc > 1 && JS_ToBool(ctx, argv[1]));
    g_worker->release_coupling(owner);
    try {
        g_worker->pump_channels();
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_NewBigUint64(ctx, owner.origin_generation);
}

JSValue WorkerRuntime::js_channel_local_close(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
    uint32_t id = 0;
    if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
        return JS_EXCEPTION;
    const auto* token =
        g_worker->require_active_request(ctx, 0, false, false, "local outgoing close");
    if (!token)
        return JS_EXCEPTION;
    auto found = g_worker->connections_.find(id);
    if (found == g_worker->connections_.end())
        return JS_UNDEFINED;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (origin != found->second.origin_generation)
        return throw_channel_origin_error(ctx);
    if (found->second.dial_id)
        return JS_ThrowTypeError(ctx, "invalid incoming WebSocket owner");
    // Defer cancellation until the normal pump/checkpoint, so the current
    // synchronous turn and its queued microtasks can finish normally.
    found->second.local_outgoing_open = false;
    return JS_UNDEFINED;
}

bool WorkerRuntime::channel_byte_string(JSContext* ctx, JSValueConst value, std::string* out) {
    size_t size = 0;
    const char* text = JS_ToCStringLen(ctx, &size, value);
    if (!text)
        return false;
    try {
        out->clear();
        out->reserve(size);
        for (size_t index = 0; index < size; ++index) {
            const auto byte = static_cast<unsigned char>(text[index]);
            if (byte < 128)
                out->push_back(static_cast<char>(byte));
            else if ((byte == 0xc2 || byte == 0xc3) && index + 1 < size &&
                     (static_cast<unsigned char>(text[index + 1]) & 0xc0) == 0x80) {
                out->push_back(static_cast<char>(((byte & 3) << 6) |
                                                 (static_cast<unsigned char>(text[++index]) & 63)));
            } else {
                JS_FreeCString(ctx, text);
                JS_ThrowTypeError(ctx, "HTTP header is not a ByteString");
                return false;
            }
        }
    } catch (...) {
        JS_FreeCString(ctx, text);
        throw;
    }
    JS_FreeCString(ctx, text);
    return true;
}

JSValue WorkerRuntime::js_channel_open_impl(JSContext* ctx, int argc, JSValueConst* argv,
                                            bool fetch) {
    namespace p = workerlet::protocol;
    const int callback = fetch ? 3 : 2;
    if (!g_worker || argc <= callback || !JS_IsFunction(ctx, argv[callback]))
        return JS_ThrowTypeError(ctx, "invalid WebSocket dial");
    RequestToken* token = g_worker->require_active_request(ctx, 0, false, false, "WebSocket dial");
    if (!token)
        return JS_EXCEPTION;
    if (!g_worker->channels_ ||
        !(g_worker->channels_->registry().effective_capabilities() & p::kCapChannelConfirm))
        return JS_ThrowTypeError(ctx, "WebSocket channels were not negotiated");
    if (fetch && !(g_worker->channels_->registry().effective_capabilities() & p::kCapFetchUpgrade))
        return JS_ThrowTypeError(ctx, "HTTP Upgrade fetch was not negotiated");
    if (g_worker->pending_connections_.size() >= g_worker->config_.channel_limits.max_channels ||
        !g_worker->next_dial_id_)
        return JS_ThrowRangeError(ctx, "WebSocket pending dial budget exceeded");
    p::ChannelOpenPayload open;
    open.dial_id = g_worker->next_dial_id_;
    if (g_worker->config_.module_worker_present && token->tail_active) {
        open.owner_kind = p::kOwnerTailTask;
        open.owner_request_id = token->request_id;
    } else {
        open.owner_kind = p::kOwnerStandalone;
    }
    open.channel_kind = fetch ? static_cast<uint8_t>(p::kChannelKindFetchUpgrade)
                              : static_cast<uint8_t>(p::kChannelKindWebSocket);
    open.max_message_bytes = g_worker->config_.channel_limits.max_message_bytes;
    size_t size = 0;
    const char* url = JS_ToCStringLen(ctx, &size, argv[0]);
    if (!url)
        return JS_EXCEPTION;
    try {
        open.url.assign(url, size);
    } catch (...) {
        JS_FreeCString(ctx, url);
        return JS_ThrowOutOfMemory(ctx);
    }
    JS_FreeCString(ctx, url);
    JSValue length_value = JS_GetPropertyStr(ctx, argv[1], "length");
    if (JS_IsException(length_value))
        return JS_EXCEPTION;
    uint32_t count = 0;
    const int converted = JS_ToUint32(ctx, &count, length_value);
    JS_FreeValue(ctx, length_value);
    if (converted || count > 128)
        return JS_ThrowTypeError(ctx, "invalid WebSocket protocols");
    try {
        if (fetch) {
            uint32_t redirect = 0;
            if (JS_ToUint32(ctx, &redirect, argv[2]) || redirect > p::kFetchRedirectError)
                return JS_ThrowTypeError(ctx, "invalid fetch redirect mode");
            open.http_request.redirect = static_cast<uint8_t>(redirect);
        }
        for (uint32_t i = 0; i < count; ++i) {
            JSValue value = JS_GetPropertyUint32(ctx, argv[1], i);
            if (fetch) {
                if (JS_IsException(value))
                    return JS_EXCEPTION;
                JSValue name = JS_GetPropertyUint32(ctx, value, 0);
                if (JS_IsException(name)) {
                    JS_FreeValue(ctx, value);
                    return JS_EXCEPTION;
                }
                JSValue content = JS_GetPropertyUint32(ctx, value, 1);
                JS_FreeValue(ctx, value);
                if (JS_IsException(content)) {
                    JS_FreeValue(ctx, name);
                    return JS_EXCEPTION;
                }
                std::string header_name, header_value;
                bool valid;
                try {
                    valid = channel_byte_string(ctx, name, &header_name) &&
                            channel_byte_string(ctx, content, &header_value);
                } catch (...) {
                    JS_FreeValue(ctx, name);
                    JS_FreeValue(ctx, content);
                    throw;
                }
                JS_FreeValue(ctx, name);
                JS_FreeValue(ctx, content);
                if (!valid)
                    return JS_EXCEPTION;
                open.http_request.headers.emplace_back(std::move(header_name),
                                                       std::move(header_value));
                continue;
            }
            const char* protocol = JS_ToCStringLen(ctx, &size, value);
            JS_FreeValue(ctx, value);
            if (!protocol)
                return JS_EXCEPTION;
            try {
                open.protocols.emplace_back(protocol, size);
            } catch (...) {
                JS_FreeCString(ctx, protocol);
                throw;
            }
            JS_FreeCString(ctx, protocol);
        }
        p::Frame frame;
        frame.version = p::kVersion;
        frame.type = p::kChannelOpen;
        if (!p::encode_channel_open(open, &frame.payload,
                                    g_worker->channels_->registry().effective_capabilities()))
            return JS_ThrowRangeError(ctx, "invalid WebSocket dial payload");
        if (frame.payload.size() + p::kHeaderSize > g_worker->config_.max_queued_bytes)
            return JS_ThrowRangeError(ctx, "WebSocket dial exceeds IPC writer budget");
        auto inserted = g_worker->pending_connections_.emplace(open.dial_id, ConnectionOwner());
        auto& owner = inserted.first->second;
        owner.dial_id = open.dial_id;
        owner.request_id = token->request_id;
        owner.fetch_upgrade = fetch;
        owner.http_owned_dial = !token->connection_id && !token->connection_dial_id;
        owner.origin_generation = (token->connection_id || token->connection_dial_id)
                                      ? token->origin_generation
                                      : token->generation;
        owner.callback = JS_DupValue(ctx, argv[callback]);
        owner.handshake = std::move(frame);
        ++g_worker->next_dial_id_;
        g_worker->pump_channels();
        auto pending = g_worker->pending_connections_.find(open.dial_id);
        if (pending != g_worker->pending_connections_.end() &&
            !pending->second.handshake.payload.empty()) {
            // No OPEN was committed, so nothing exists at the peer to
            // cancel. Constructor admission is synchronous and bounded;
            // it cannot leave an unannounced owner after HTTP completion.
            JS_FreeValue(ctx, pending->second.callback);
            g_worker->pending_connections_.erase(pending);
            return JS_ThrowRangeError(ctx, "WebSocket IPC writer budget exceeded");
        }
        return JS_NewBigUint64(ctx, open.dial_id);
    } catch (const std::bad_alloc&) {
        g_worker->enter_poison("native dial allocation failed");
        return JS_ThrowOutOfMemory(ctx);
    }
}

JSValue WorkerRuntime::js_channel_open(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    return js_channel_open_impl(ctx, argc, argv, false);
}

JSValue WorkerRuntime::js_fetch_upgrade_open(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    return js_channel_open_impl(ctx, argc, argv, true);
}

bool WorkerRuntime::return_fetch_credit(uint32_t id, uint64_t bytes) {
    namespace p = workerlet::protocol;
    if (!bytes)
        return true;
    p::ChannelCreditPayload credit;
    credit.channel_id = id;
    credit.credit = bytes;
    p::Frame frame;
    frame.version = p::kVersion;
    frame.type = p::kChannelCredit;
    return p::encode_channel_credit(credit, &frame.payload) &&
           g_worker->enqueue_channel_control(frame);
}

JSValue WorkerRuntime::js_channel_couple(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint32_t incoming = 0, outgoing = 0;
    if (!g_worker || argc < 2 || JS_ToUint32(ctx, &incoming, argv[0]) ||
        JS_ToUint32(ctx, &outgoing, argv[1]))
        return JS_EXCEPTION;
    const auto* token =
        g_worker->require_active_request(ctx, 0, false, false, "native WebSocket coupling");
    if (!token)
        return JS_EXCEPTION;
    auto first = g_worker->connections_.find(incoming),
         second = g_worker->connections_.find(outgoing);
    if (incoming == outgoing || first == g_worker->connections_.end() ||
        second == g_worker->connections_.end())
        return JS_ThrowTypeError(ctx, "invalid fetched WebSocket coupling");
    auto& local = first->second;
    auto& remote = second->second;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (local.origin_generation != origin || remote.origin_generation != origin)
        return throw_channel_origin_error(ctx);
    if (!local.committed || local.dial_id || !local.awaiting_activation || local.abandoned ||
        !local.coupling_token || local.coupling_token->connection_id ||
        local.coupling_token->connection_dial_id || local.coupling_token->generation != origin ||
        !remote.committed || !remote.fetch_upgrade || remote.fetch_body || remote.fetch_accepted ||
        remote.abandoned || local.proxy_peer || remote.proxy_peer)
        return JS_ThrowTypeError(ctx, "invalid fetched WebSocket coupling");
    try {
        // Pre-accept buffering used one bounded receive window. Release it
        // so a message larger than that window can finish assembling.
        workerlet::ChannelEntry entry;
        if (g_worker->channels_->registry().find(outgoing, &entry) &&
            entry.phase == workerlet::ChannelPhase::Open &&
            !return_fetch_credit(outgoing, remote.withheld_credit))
            return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
        remote.withheld_credit = 0;
        local.proxy_peer = outgoing;
        remote.proxy_peer = incoming;
        local.awaiting_activation = false;
        local.connection_promoted = remote.connection_promoted = false;
        local.local_outgoing_open = remote.local_outgoing_open = false;
        local.resources_closed = remote.resources_closed = true;
        remote.fetch_accepted = true;
        remote.http_owned_dial = false;
        local.coupling_token->upgrade_source_channel = incoming;
        // No application callback or JS byte buffer participates in the
        // native pumps after ownership is released to the proxy.
        JS_FreeValue(ctx, local.callback);
        local.callback = JS_UNDEFINED;
        JS_FreeValue(ctx, remote.callback);
        remote.callback = JS_UNDEFINED;
        g_worker->release_coupling(local);
        g_worker->pump_channels();
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        g_worker->enter_poison("native WebSocket coupling allocation failed");
        return JS_ThrowOutOfMemory(ctx);
    }
}

JSValue WorkerRuntime::js_fetch_upgrade_accept(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    uint32_t id = 0;
    if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
        return JS_EXCEPTION;
    const auto* token =
        g_worker->require_active_request(ctx, 0, false, false, "fetch WebSocket accept");
    if (!token)
        return JS_EXCEPTION;
    auto found = g_worker->connections_.find(id);
    if (found == g_worker->connections_.end() || !found->second.fetch_upgrade ||
        found->second.fetch_body || found->second.abandoned)
        return JS_ThrowTypeError(ctx, "invalid fetched WebSocket");
    auto& owner = found->second;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (owner.origin_generation != origin)
        return throw_channel_origin_error(ctx);
    try {
        workerlet::ChannelEntry entry;
        if (g_worker->channels_->registry().find(id, &entry) &&
            entry.phase == workerlet::ChannelPhase::Open &&
            !return_fetch_credit(id, owner.withheld_credit))
            return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
        owner.withheld_credit = 0;
        owner.fetch_accepted = true;
        owner.connection_promoted = true;
        owner.http_owned_dial = false;
        g_worker->pump_channels();
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(ctx);
    }
}

JSValue WorkerRuntime::js_stream_observe_promise(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "invalid stream observation promise");
    if (JS_MarkPromiseReactionsPassive(ctx, argv[0]) < 0)
        return JS_EXCEPTION;
    return JS_DupValue(ctx, argv[0]);
}

JSValue WorkerRuntime::js_stream_buffer_alias(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
    return QJS_NewArrayBufferAlias(ctx, argc ? argv[0] : JS_UNDEFINED);
}

JSValue WorkerRuntime::js_fetch_read_pending(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    // Observe the actual native read promise without running application
    // accessors. Cancellation must not replace an already fulfilled read.
    return JS_NewBool(ctx, argc == 1 && JS_PromiseState(ctx, argv[0]) == JS_PROMISE_PENDING);
}

JSValue WorkerRuntime::js_fetch_body_consume(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    uint32_t id = 0;
    uint64_t bytes = 0;
    if (!g_worker || argc < 2 || JS_ToUint32(ctx, &id, argv[0]) || JS_ToIndex(ctx, &bytes, argv[1]))
        return JS_EXCEPTION;
    const auto* token = g_worker->require_active_request(ctx, 0, false, false, "fetch body read");
    if (!token)
        return JS_EXCEPTION;
    auto found = g_worker->connections_.find(id);
    // A completed EOF may have reclaimed its native owner while the
    // independently owned stream still has a bounded buffered tail.
    if (found == g_worker->connections_.end())
        return JS_UNDEFINED;
    auto& owner = found->second;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (owner.origin_generation != origin)
        return throw_channel_origin_error(ctx);
    if (!owner.fetch_body || bytes > owner.withheld_credit)
        return JS_ThrowRangeError(ctx, "invalid consumed fetch bytes");
    try {
        workerlet::ChannelEntry entry;
        if (g_worker->channels_->registry().find(id, &entry) &&
            entry.phase == workerlet::ChannelPhase::Open && !owner.cancel_requested &&
            !return_fetch_credit(id, bytes))
            return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
        owner.withheld_credit -= bytes;
        g_worker->pump_channels();
        return JS_UNDEFINED;
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(ctx);
    }
}

JSValue WorkerRuntime::js_channel_cancel_dial(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
    uint64_t dial = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &dial, argv[0]) ||
        !g_worker->require_active_request(ctx, 0, false, false, "WebSocket cancel"))
        return JS_EXCEPTION;
    auto found = g_worker->pending_connections_.find(dial);
    auto* token = g_worker->current_token_;
    const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                ? token->origin_generation
                                : token->generation;
    if (found == g_worker->pending_connections_.end()) {
        // ACCEPT may already have been read while its result ACK/open
        // callback is still waiting for writer or job capacity. The JS
        // socket remains CONNECTING; cancel the assigned identity after
        // the queued result ACK, and suppress its pending open event.
        for (auto& item : g_worker->connections_) {
            auto& owner = item.second;
            if (owner.dial_id != dial)
                continue;
            if (owner.origin_generation != origin)
                return JS_ThrowTypeError(
                    ctx, "Cannot cancel WebSocket dial outside its owning request: owned by a "
                         "different request");
            if (owner.fetch_upgrade && owner.close_event_queued)
                return JS_UNDEFINED;
            if (owner.cancel_requested)
                return JS_UNDEFINED;
            try {
                const bool close_queued = owner.close_event_queued;
                owner.close_event_queued = false;
                if (!g_worker->cancel_channel_resource(item.first,
                                                       workerlet::protocol::kCancelLocal)) {
                    owner.close_event_queued = close_queued;
                    return JS_ThrowRangeError(ctx, "channel control budget exceeded");
                }
                owner.cancel_requested = true;
                owner.events.back().type = "failure";
                g_worker->pump_channels();
            } catch (const std::bad_alloc&) {
                g_worker->enter_poison("native dial cancel allocation failed");
                return JS_ThrowOutOfMemory(ctx);
            }
            return JS_UNDEFINED;
        }
        return JS_UNDEFINED;
    }
    if (found->second.origin_generation != origin)
        return JS_ThrowTypeError(
            ctx, "Cannot cancel WebSocket dial outside its owning request: owned by a "
                 "different request");
    if (found->second.cancel_requested)
        return JS_UNDEFINED;
    workerlet::protocol::ChannelCancelPayload cancel;
    cancel.dial_id = dial;
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kChannelCancel;
    workerlet::protocol::encode_channel_cancel(cancel, &frame.payload);
    try {
        if (!g_worker->enqueue_channel_control(frame))
            return JS_ThrowRangeError(ctx, "channel control budget exceeded");
        found->second.cancel_requested = true;
        g_worker->pump_channels();
    } catch (const std::bad_alloc&) {
        g_worker->enter_poison("native dial cancel allocation failed");
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_value_kind(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    // Exception serialization must inspect engine brands without invoking
    // application prototypes, Symbol.hasInstance, or Proxy traps. The
    // private JS consumer uses 1=Error, 2=ordinary object, 3=Array, 4=Proxy.
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_NewInt32(ctx, 0);
    if (JS_IsError(argv[0]))
        return JS_NewInt32(ctx, 1);
    if (JS_IsProxy(argv[0]))
        return JS_NewInt32(ctx, 4);
    if (JS_IsArray(argv[0]))
        return JS_NewInt32(ctx, 3);
    JSValue marker = JS_NewObject(ctx);
    if (JS_IsException(marker))
        return JS_EXCEPTION;
    const bool ordinary = JS_GetClassID(argv[0]) == JS_GetClassID(marker);
    JS_FreeValue(ctx, marker);
    return JS_NewInt32(ctx, ordinary ? 2 : 0);
}

JSValue WorkerRuntime::js_channel_encode_text(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebSocket text argument required");
    // WHATWG WebSocket send() converts text to USVString before UTF-8
    // encoding (RFC 6455 §5.6). QuickJS encodes valid surrogate pairs as
    // 4-byte UTF-8 scalars and lone surrogates as 3-byte CESU-8 sequences
    // (0xED 0xA0..0xBF 0x80..0xBF); replace every lone surrogate in place
    // with U+FFFD (EF BF BD) without changing byte length.
    size_t size = 0;
    const char* text = JS_ToCStringLen(ctx, &size, argv[0]);
    if (!text)
        return JS_EXCEPTION;
    JSValue bytes = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(text), size);
    JS_FreeCString(ctx, text);
    if (JS_IsException(bytes))
        return bytes;
    size_t out_size = 0;
    uint8_t* out = JS_GetUint8Array(ctx, &out_size, bytes);
    if (out) {
        for (size_t i = 0; i + 2 < out_size; ++i) {
            if (out[i] == 0xed && out[i + 1] >= 0xa0 && out[i + 1] <= 0xbf && out[i + 2] >= 0x80 &&
                out[i + 2] <= 0xbf) {
                out[i] = 0xef;
                out[i + 1] = 0xbf;
                out[i + 2] = 0xbd;
                i += 2;
            }
        }
    }
    return bytes;
}

JSValue WorkerRuntime::js_channel_send(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    uint32_t id = 0;
    if (!g_worker || argc < 3 || JS_ToUint32(ctx, &id, argv[0]))
        return JS_EXCEPTION;
    const auto owner = g_worker->connections_.find(id);
    if (owner == g_worker->connections_.end())
        return JS_ThrowTypeError(ctx, "WebSocket closed");
    // Sends arrive either from a handler's synchronous stack (the
    // token scopes the origin check) or from the endpoint's serial
    // commit chain: any current token must still be active and match
    // the connection origin. With no token the channel id scopes the
    // internal commit; a terminal token must not bypass its checks.
    if (g_worker->current_token_ != nullptr) {
        if (!g_worker->require_active_request(ctx, 0, false, false, "channel send"))
            return JS_EXCEPTION;
        const auto active_origin = (g_worker->current_token_->connection_id ||
                                    g_worker->current_token_->connection_dial_id)
                                       ? g_worker->current_token_->origin_generation
                                       : g_worker->current_token_->generation;
        const auto& conn_owner = g_worker->connections_.at(id);
        const bool initial_handshake_flush = argc >= 4 && JS_ToBool(ctx, argv[3]);
        if (conn_owner.origin_generation != active_origin &&
            !(initial_handshake_flush && conn_owner.has_handshake_origin_generation &&
              conn_owner.handshake_origin_generation == active_origin))
            return throw_channel_origin_error(ctx);
    }
    size_t size = 0;
    const uint8_t* bytes = JS_GetUint8Array(ctx, &size, argv[1]);
    if (!bytes)
        return JS_EXCEPTION;
    const int text = JS_ToBool(ctx, argv[2]);
    std::string error;
    try {
        if (!g_worker->channels_->queue_message(id, bytes, size, text != 0, &error))
            return JS_ThrowRangeError(ctx, "%s", error.c_str());
        g_worker->pump_channels();
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_close(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    uint32_t id = 0, code = 0;
    if (!g_worker || argc < 3 || JS_ToUint32(ctx, &id, argv[0]) ||
        JS_ToUint32(ctx, &code, argv[1]) ||
        !g_worker->require_active_request(ctx, 0, false, false, "channel close"))
        return JS_EXCEPTION;
    auto owner = g_worker->connections_.find(id);
    if (owner == g_worker->connections_.end())
        return JS_ThrowTypeError(ctx, "WebSocket closed");
    if (g_worker->current_token_ != nullptr) {
        const auto active_origin = (g_worker->current_token_->connection_id ||
                                    g_worker->current_token_->connection_dial_id)
                                       ? g_worker->current_token_->origin_generation
                                       : g_worker->current_token_->generation;
        const bool initial_handshake_flush = argc >= 5 && JS_ToBool(ctx, argv[4]);
        if (owner->second.origin_generation != active_origin &&
            !(initial_handshake_flush && owner->second.has_handshake_origin_generation &&
              owner->second.handshake_origin_generation == active_origin))
            return throw_channel_origin_error(ctx);
    }
    if (owner->second.transport_disconnected) {
        owner->second.local_outgoing_open = false;
        return JS_UNDEFINED;
    }
    if (code == 1006 && owner->second.awaiting_activation) {
        // A committed header does not mean the application endpoint was
        // coupled. Abort the network owner without dispatching into that
        // invalid/unaccepted endpoint. An already-observed peer terminal
        // must not enqueue another marker against a retired identity.
        owner->second.abandoned = true;
        owner->second.events.clear();
        g_worker->release_coupling(owner->second);
        if (owner->second.close_event_queued ||
            !g_worker->channels_->registry().find(id, nullptr)) {
            g_worker->pump_channels();
            return JS_UNDEFINED;
        }
    }
    // With no synchronous callback on the stack (async abort from a
    // failed handler) the channel id itself is the scope.
    workerlet::protocol::ChannelClosePayload close;
    close.channel_id = id;
    close.code = static_cast<uint16_t>(code);
    close.flags = code ? workerlet::protocol::kCloseFlagCodePresent : 0;
    // 1006 is the synthesized abort observation: never a network
    // close frame — the host aborts the transport instead (C17).
    close.close_kind = static_cast<uint8_t>(code == 1006 ? workerlet::protocol::kCloseTransport
                                                         : workerlet::protocol::kCloseInitiated);
    const int final_close = argc > 3 ? JS_ToBool(ctx, argv[3]) : 0;
    if (final_close < 0)
        return JS_EXCEPTION;
    if (final_close) {
        if (!(g_worker->channels_->registry().effective_capabilities() &
              workerlet::protocol::kCapChannelCloseFinal))
            return JS_ThrowTypeError(ctx, "atomic final Close was not negotiated");
        close.close_kind = workerlet::protocol::kCloseFinal;
    }
    if (code > 65535 || !to_bytes(ctx, argv[2], &close.reason))
        return JS_ThrowTypeError(ctx, "invalid WebSocket close");
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kChannelClose;
    frame.version = workerlet::protocol::kVersion;
    if (!workerlet::protocol::encode_channel_close(close, &frame.payload))
        return JS_ThrowTypeError(ctx, "invalid WebSocket close");
    try {
        if (!g_worker->enqueue_channel_control(frame))
            return JS_ThrowRangeError(ctx, "channel control budget exceeded");
        if (final_close || code == 1006)
            g_worker->close_connection_resources(id, owner->second);
        g_worker->pump_channels();
    } catch (const std::bad_alloc&) {
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_event_started(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    uint64_t generation = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &generation, argv[0]))
        return JS_EXCEPTION;
    auto found = g_worker->token_registry_.find(generation);
    if (found == g_worker->token_registry_.end())
        return JS_FALSE;
    RequestToken* token = found->second;
    ConnectionOwner* owner = nullptr;
    if (token->connection_id) {
        auto connection = g_worker->connections_.find(token->connection_id);
        if (connection != g_worker->connections_.end())
            owner = &connection->second;
    } else if (token->connection_dial_id) {
        auto pending = g_worker->pending_connections_.find(token->connection_dial_id);
        if (pending != g_worker->pending_connections_.end())
            owner = &pending->second;
    }
    if (!owner || owner->abandoned || token->terminal || token->connection_event_settled)
        return JS_FALSE;
    if (g_worker->current_token_ != token)
        return JS_ThrowInternalError(ctx, "invalid connection event context");
    // Promotion happens when JS begins the open job, not merely when an
    // ACCEPT frame arrives or its ACK waits for writer capacity.
    if (token->connection_open_event) {
        if (owner->fetch_upgrade)
            owner->fetch_response_started = true;
        else {
            owner->http_owned_dial = false;
            owner->connection_promoted = true;
        }
    }
    return JS_TRUE;
}

JSValue WorkerRuntime::js_channel_event_settled(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    uint64_t generation = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &generation, argv[0]))
        return JS_EXCEPTION;
    // Concurrent handlers mean settled() may run long after its
    // callback returned; retire by generation, not by the
    // synchronously-current token.
    RequestToken* token = nullptr;
    {
        const auto found = g_worker->token_registry_.find(generation);
        if (found == g_worker->token_registry_.end() || found->second->connection_event_settled)
            return JS_ThrowInternalError(ctx, "invalid connection event owner");
        token = found->second;
    }
    if (!token->connection_id && !token->connection_dial_id)
        return JS_ThrowInternalError(ctx, "invalid connection event owner");
    token->connection_event_settled = true;
    if (g_worker->interrupted_request_id_ == token->request_id)
        g_worker->interrupted_request_id_ = 0;
    // The callback has completed; timers and reactions still belong to
    // the accepted connection until its transport reaches a terminal.
    token->last_reclaim_refs_ = token->refs;
    token->reclaim_grace = true;
    g_worker->request_reclaim(token);
    auto owner = g_worker->connections_.find(token->connection_id);
    if (owner != g_worker->connections_.end() && owner->second.active_event == generation) {
        owner->second.active_event = 0;
        owner->second.active_message.reset();
    }
    if (!token->connection_id && token->connection_dial_id) {
        auto pending = g_worker->pending_connections_.find(token->connection_dial_id);
        if (pending != g_worker->pending_connections_.end() &&
            pending->second.active_event == generation)
            pending->second.active_event = 0;
    }
    g_worker->pump_channels();
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_channel_cleanup_task(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                               int, JSValue* data) {
    uint64_t generation = 0;
    if (!g_worker || JS_ToBigUint64(ctx, &generation, data[1]))
        return JS_EXCEPTION;
    const auto found = g_worker->token_registry_.find(generation);
    if (found == g_worker->token_registry_.end())
        return JS_UNDEFINED;
    RequestToken* token = found->second;
    JSValue result = JS_Call(ctx, data[0], JS_UNDEFINED, 0, nullptr);
    token->connection_event_settled = true;
    g_worker->request_reclaim(token);
    return result;
}

JSValue WorkerRuntime::js_channel_queue_task(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "invalid connection cleanup task");
    RequestToken* parent =
        g_worker->require_active_request(ctx, 0, false, false, "connection cleanup");
    if (!parent)
        return JS_EXCEPTION;
    if (!parent->connection_id && !parent->connection_dial_id)
        return JS_ThrowTypeError(ctx, "connection cleanup requires an event owner");
    std::unique_ptr<RequestToken> allocation(
        new RequestToken(g_worker->next_token_generation_++, parent->request_id,
                         g_worker->connection_execution_deadline()));
    RequestToken* token = allocation.get();
    token->connection_id = parent->connection_id;
    token->connection_dial_id = parent->connection_dial_id;
    token->origin_generation = parent->origin_generation;
    token->connection_cleanup_task = true;
    JSValue data[] = {argv[0], JS_NewBigUint64(ctx, token->generation)};
    JSValue callback = JS_NewCFunctionData(ctx, js_channel_cleanup_task, 0, 0, 2, data);
    JS_FreeValue(ctx, data[1]);
    if (JS_IsException(callback))
        return callback;
    token->registered = true;
    g_worker->token_registry_.emplace(token->generation, token);
    ++g_worker->active_connection_tokens_;
    allocation.release();
    g_worker->retained_refs_ += 1;
    RequestToken* previous = g_worker->current_token_;
    g_worker->current_token_ = token;
    JSValue result = tjs_queue_async_cleanup(ctx, callback);
    g_worker->current_token_ = previous;
    JS_FreeValue(ctx, callback);
    if (JS_IsException(result)) {
        token->connection_event_settled = true;
        g_worker->request_reclaim(token);
    }
    return result;
}

void WorkerRuntime::observe_channel_output(WorkerCoreIo::Event event,
                                           const workerlet::protocol::Frame& frame) {
    if (!io_ || !io_->observe)
        return;
    const uint32_t id =
        frame.payload.size() >= 4 ? workerlet::protocol::load_u32_at(frame.payload.data()) : 0;
    const auto owner = connections_.find(id);
    io_->observe(event, frame, outbound_.logical_size(), config_.max_queued_bytes,
                 owner != connections_.end(),
                 owner != connections_.end() && owner->second.committed, io_->opaque);
}

bool WorkerRuntime::channel_writer(const workerlet::protocol::Frame& frame, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    // Leave a small reserved control window. Pending controls run
    // before both channel DATA and the ordinary HTTP response pump.
    if (frame.type == workerlet::protocol::kChannelData) {
        const size_t reserve = std::min<size_t>(4096, self->config_.max_queued_bytes / 4);
        if (!self->has_output_capacity(frame.payload.size() + workerlet::protocol::kHeaderSize +
                                       reserve))
            return false;
    }
    const bool accepted = self->queue_output(frame);
    self->observe_channel_output(
        accepted ? WorkerCoreIo::Event::kWriteAccepted : WorkerCoreIo::Event::kWriteBlocked, frame);
    return accepted;
}

bool WorkerRuntime::enqueue_channel_control(const workerlet::protocol::Frame& frame) {
    namespace p = workerlet::protocol;
    const uint32_t id = p::load_u32_at(frame.payload.data());
    if (frame.type == p::kChannelCredit) {
        for (auto& queued : channel_controls_) {
            if (p::load_u32_at(queued.payload.data()) != id)
                continue;
            if (queued.type == p::kChannelCancel || queued.type == p::kChannelClose)
                return true;
            if (queued.type == p::kChannelCredit) {
                const uint8_t* cursor = queued.payload.data() + 4;
                uint64_t existing = 0, added = 0;
                p::read_u64(&cursor, queued.payload.data() + queued.payload.size(), &existing);
                cursor = frame.payload.data() + 4;
                p::read_u64(&cursor, frame.payload.data() + frame.payload.size(), &added);
                if (added > std::numeric_limits<uint64_t>::max() - existing)
                    return false;
                p::ChannelCreditPayload credit;
                credit.channel_id = id;
                credit.credit = existing + added;
                std::vector<uint8_t> bytes;
                p::encode_channel_credit(credit, &bytes);
                queued.payload.swap(bytes);
                return true;
            }
        }
    }
    if (frame.type == p::kChannelCancel && id != 0) {
        for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
            if (p::load_u32_at(it->payload.data()) == id && it->type != p::kChannelAck &&
                it->type != p::kConnectionLifetime)
                it = channel_controls_.erase(it);
            else
                ++it;
        }
    }
    if (channel_controls_.size() >= size_t(config_.channel_limits.max_channels) * 4)
        return false;
    channel_controls_.push_back(frame);
    observe_channel_output(WorkerCoreIo::Event::kControlQueued, frame);
    return true;
}

bool WorkerRuntime::queue_connection_lifetime(uint32_t id, bool retained) {
    namespace p = workerlet::protocol;
    p::ConnectionLifetimePayload lifetime;
    lifetime.channel_id = id;
    lifetime.retained = retained ? 1 : 0;
    p::Frame frame;
    frame.version = p::kVersion;
    frame.type = p::kConnectionLifetime;
    return p::encode_connection_lifetime(lifetime, &frame.payload) &&
           enqueue_channel_control(frame);
}

void WorkerRuntime::queue_connection_close(uint32_t id, uint16_t code, const std::string& reason,
                                           bool clean, bool disconnected) {
    auto found = connections_.find(id);
    if (found == connections_.end())
        return;
    if (found->second.fetch_body) {
        if (found->second.close_event_queued)
            return;
        ConnectionEvent event;
        event.type = clean ? "bodyend" : "bodyerror";
        event.clean = clean;
        event.reason = reason;
        // HTTP metadata and already accepted chunks precede either EOF
        // or a body error, even if all frames arrive in one IPC read.
        found->second.events.push_back(std::move(event));
        found->second.close_event_queued = true;
        close_connection_resources(id, found->second);
        return;
    }
    if (disconnected)
        found->second.transport_disconnected = true;
    else if (!clean)
        found->second.local_outgoing_open = false;
    const bool pending_fetch = found->second.fetch_upgrade && !found->second.fetch_response_started;
    workerlet::ChannelEntry entry;
    if (!clean || !channels_->registry().find(id, &entry) ||
        (entry.direction[0].close_sent && entry.direction[1].close_sent))
        close_connection_resources(id, found->second);
    if (found->second.close_event_queued)
        return;
    // A disconnected parent can still have awaiting handlers owned by a
    // promoted sibling from the same I/O origin. Retiring those tokens
    // here would revoke valid continuations and trigger the terminal
    // continuation leak guard while their native fetch remains live.
    if (!clean && !pending_fetch && !connection_http_request_active(found->second) &&
        !origin_has_live_connection(found->second.origin_generation)) {
        for (auto& item : token_registry_) {
            RequestToken* token = item.second;
            if (token->connection_id != id || token->connection_event_settled)
                continue;
            token->terminal = true;
            token->deadline_ns = std::min(token->deadline_ns, uv_hrtime() + kReclaimSettleWindowNs);
            token->last_reclaim_refs_ = token->refs;
            token->reclaim_grace = true;
            request_reclaim(token);
        }
        cancel_binding_calls_for_owner(found->second.request_id, found->second.origin_generation);
    }
    ConnectionEvent event;
    event.type = disconnected ? "disconnect" : nullptr;
    event.code = code;
    event.reason = reason;
    event.clean = clean;
    if (!clean && !pending_fetch)
        found->second.events.clear();
    found->second.events.push_back(std::move(event));
    found->second.close_event_queued = true;
}

bool WorkerRuntime::cancel_channel_resource(uint32_t id, uint32_t reason) {
    workerlet::protocol::ChannelCancelPayload cancel;
    cancel.channel_id = id;
    cancel.terminal_reason = reason;
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kChannelCancel;
    workerlet::protocol::encode_channel_cancel(cancel, &frame.payload);
    if (!enqueue_channel_control(frame))
        return false;
    queue_connection_close(id, 1006, "WebSocket resource limit", false);
    return true;
}

bool WorkerRuntime::abandon_http_dials(uint64_t origin) {
    namespace p = workerlet::protocol;
    bool changed = false;
    for (auto& item : pending_connections_) {
        auto& owner = item.second;
        if (!owner.http_owned_dial || owner.origin_generation != origin || owner.abandoned)
            continue;
        owner.abandoned = true;
        changed = true;
        owner.events.clear();
        if (owner.cancel_requested || owner.close_event_queued)
            continue;
        p::ChannelCancelPayload cancel;
        cancel.dial_id = item.first;
        p::Frame frame;
        frame.version = p::kVersion;
        frame.type = p::kChannelCancel;
        p::encode_channel_cancel(cancel, &frame.payload);
        if (!enqueue_channel_control(frame))
            return false;
        owner.cancel_requested = true;
    }
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (!owner.http_owned_dial || owner.origin_generation != origin || owner.abandoned)
            continue;
        owner.abandoned = true;
        changed = true;
        owner.events.clear();
        if (owner.cancel_requested || owner.close_event_queued ||
            !channels_->registry().find(item.first, nullptr))
            continue;
        if (!cancel_channel_resource(item.first, p::kCancelLocal))
            return false;
        owner.cancel_requested = true;
        owner.events.clear();
    }
    if (changed)
        pump_channels();
    return true;
}

bool WorkerRuntime::handle_channel_frame(const workerlet::protocol::Frame& frame,
                                         const workerlet::ChannelRegistry::ApplyResult& result) {
    namespace p = workerlet::protocol;
    if (frame.type == p::kChannelAccept || frame.type == p::kChannelReject) {
        p::ChannelAcceptPayload accepted;
        p::ChannelRejectPayload rejected;
        std::string error;
        const bool success = frame.type == p::kChannelAccept;
        if (success
                ? !p::decode_channel_accept(frame.payload.data(), frame.payload.size(), &accepted,
                                            &error, channels_->registry().effective_capabilities())
                : !p::decode_channel_reject(frame.payload.data(), frame.payload.size(), &rejected,
                                            &error))
            return false;
        const uint64_t dial = success ? accepted.dial_id : rejected.dial_id;
        auto pending = pending_connections_.find(dial);
        if (pending == pending_connections_.end())
            return false;
        if (result.discard) {
            pump_channels();
            return true;
        }
        p::ChannelAckPayload ack;
        ack.dial_id = dial;
        ack.channel_id = success ? accepted.channel_id : 0;
        p::Frame confirmation;
        confirmation.version = p::kVersion;
        confirmation.type = p::kChannelAck;
        p::encode_channel_ack(ack, &confirmation.payload);
        if (success) {
            auto inserted = connections_.emplace(accepted.channel_id, std::move(pending->second));
            pending_connections_.erase(pending);
            auto& owner = inserted.first->second;
            owner.fetch_body = owner.fetch_upgrade && accepted.http_response.status != 101;
            channels_->register_authority(accepted.channel_id, workerlet::ChannelAuthority());
            if (owner.cancel_requested) {
                // A cancel waiting for writer capacity may cross an
                // observed ACCEPT. Confirm the result, then cancel its
                // assigned identity. Never send the pending form late.
                for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                    p::ChannelCancelPayload cancel;
                    if (it->type == p::kChannelCancel &&
                        p::decode_channel_cancel(it->payload.data(), it->payload.size(), &cancel,
                                                 &error) &&
                        cancel.dial_id == dial)
                        it = channel_controls_.erase(it);
                    else
                        ++it;
                }
                if (!enqueue_channel_control(confirmation))
                    return false;
                if (!cancel_channel_resource(accepted.channel_id, p::kCancelLocal))
                    return false;
                owner.events.back().type = "failure";
            } else {
                ConnectionEvent event;
                event.type = owner.fetch_upgrade ? "fetchresponse" : "open";
                event.reason = accepted.selected_protocol;
                event.has_http_response = accepted.has_http_response;
                event.http_response = std::move(accepted.http_response);
                owner.events.push_back(std::move(event));
                if (!enqueue_channel_control(confirmation))
                    return false;
            }
        } else {
            // The result was observed before a queued pending cancel.
            for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                p::ChannelCancelPayload cancel;
                if (it->type == p::kChannelCancel &&
                    p::decode_channel_cancel(it->payload.data(), it->payload.size(), &cancel,
                                             &error) &&
                    cancel.dial_id == dial)
                    it = channel_controls_.erase(it);
                else
                    ++it;
            }
            ConnectionEvent event;
            event.type = "failure";
            event.code = 1006;
            event.clean = false;
            event.reason = rejected.diagnostic;
            pending->second.events.push_back(std::move(event));
            pending->second.close_event_queued = true;
            if (!enqueue_channel_control(confirmation))
                return false;
        }
        pump_channels();
        return true;
    }
    const uint32_t id = p::load_u32_at(frame.payload.data());
    if (frame.type == p::kChannelCancel) {
        workerlet::ChannelEntry entry;
        if (channels_->registry().find(id, &entry) && entry.owner_kind == p::kOwnerHandshake &&
            responses_.count(entry.owner_request_id) &&
            !cancel_request(entry.owner_request_id, true))
            return false;
    }
    if (result.resource_exhausted && !cancel_channel_resource(id, p::kCancelResourceLimits))
        return false;
    if (frame.type == p::kChannelData && !result.discard) {
        // Return byte credit per copied fragment, otherwise a message
        // larger than the 64 KiB initial window would deadlock.
        const uint64_t bytes = frame.payload.size() - 4;
        workerlet::ChannelEntry entry;
        const bool credit_open =
            channels_->registry().find(id, &entry) && !entry.direction[1].close_sent;
        auto source = connections_.find(id);
        const bool withhold = source != connections_.end() &&
                              ((source->second.fetch_upgrade &&
                                (source->second.fetch_body || !source->second.fetch_accepted)) ||
                               (source->second.proxy_peer &&
                                ((frame.flags & p::kFlagEnd) ||
                                 channels_->has_pending_send(source->second.proxy_peer) ||
                                 !source->second.events.empty())));
        if (withhold) {
            if (bytes > std::numeric_limits<uint64_t>::max() - source->second.withheld_credit)
                return false;
            source->second.withheld_credit += bytes;
        } else if (bytes && credit_open) {
            p::ChannelCreditPayload credit;
            credit.channel_id = id;
            credit.credit = bytes;
            p::Frame update;
            update.version = p::kVersion;
            update.type = p::kChannelCredit;
            p::encode_channel_credit(credit, &update.payload);
            if (!enqueue_channel_control(update))
                return false;
        }
        while (auto message = channels_->take_message()) {
            auto owner = connections_.find(message->channel_id());
            if (owner == connections_.end() || owner->second.close_event_queued)
                continue;
            ConnectionEvent event;
            event.message = std::move(message);
            owner->second.events.push_back(std::move(event));
        }
    } else if (frame.type == p::kChannelClose || frame.type == p::kChannelCancel) {
        bool terminal = frame.type == p::kChannelCancel;
        if (frame.type == p::kChannelClose) {
            p::ChannelClosePayload close;
            std::string error;
            if (!p::decode_channel_close(frame.payload.data(), frame.payload.size(), &close,
                                         &error))
                return false;
            terminal = close.close_kind == p::kCloseTransport || close.close_kind == p::kCloseFinal;
            const bool failed = close.close_kind == p::kCloseTransport;
            queue_connection_close(id,
                                   failed        ? 1006
                                   : close.flags ? close.code
                                                 : 1005,
                                   close.reason, !failed);
        } else {
            p::ChannelCancelPayload cancel;
            std::string error;
            if (!p::decode_channel_cancel(frame.payload.data(), frame.payload.size(), &cancel,
                                          &error))
                return false;
            const bool disconnected = cancel.terminal_reason == p::kCancelDisconnect;
            queue_connection_close(id, 1006,
                                   disconnected
                                       ? "WebSocket disconnected without sending Close frame."
                                       : "WebSocket disconnected",
                                   false, disconnected);
        }
        if (terminal) {
            p::ChannelAckPayload ack;
            ack.channel_id = id;
            ack.kind = frame.type == p::kChannelCancel ? p::kAckCancel : p::kAckTransportClose;
            p::Frame response;
            response.version = p::kVersion;
            response.type = p::kChannelAck;
            p::encode_channel_ack(ack, &response.payload);
            // Stop the producer before acknowledging the peer marker.
            for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                if (p::load_u32_at(it->payload.data()) == id && it->type != p::kChannelAck &&
                    it->type != p::kChannelCancel && it->type != p::kConnectionLifetime)
                    it = channel_controls_.erase(it);
                else
                    ++it;
            }
            auto owner = connections_.find(id);
            if (owner != connections_.end() && !owner->second.dial_id &&
                owner->second.transport_disconnected && owner->second.local_outgoing_open &&
                owner->second.connection_promoted && !owner->second.abandoned &&
                !owner->second.lifetime_pinned &&
                (channels_->registry().effective_capabilities() & p::kCapConnectionLifetime)) {
                // Publish the generation pin before ACK can free the last
                // transport reservation in the opposite IPC direction.
                if (!queue_connection_lifetime(id, true))
                    return false;
                owner->second.lifetime_pinned = true;
            }
            if (!enqueue_channel_control(response))
                return false;
        }
    } else if (frame.type != p::kChannelData && frame.type != p::kChannelCredit &&
               frame.type != p::kChannelAck && frame.type != p::kChannelHalfClose)
        return false;
    // The registry validates and drains DATA already in flight when a
    // local cancel or receive quarantine stops delivery. Discarded DATA
    // must still reach the pump so the terminal ACK can retire the owner.
    pump_channels();
    return true;
}

void* WorkerRuntime::free_channel_js_bytes(JSRuntime* runtime, void*, void* pointer,
                                           size_t new_size) {
    if (new_size == 0) {
        js_free_rt(runtime, pointer);
        return NULL;
    }
    return NULL;
}

JSValue WorkerRuntime::channel_byte_string_value(JSContext* ctx, const std::string& bytes) {
    std::string utf8;
    utf8.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        if (byte < 128)
            utf8.push_back(static_cast<char>(byte));
        else {
            utf8.push_back(static_cast<char>(0xc0 | (byte >> 6)));
            utf8.push_back(static_cast<char>(0x80 | (byte & 63)));
        }
    }
    return JS_NewStringLen(ctx, utf8.data(), utf8.size());
}

JSValue
WorkerRuntime::channel_http_metadata(JSContext* ctx,
                                     const workerlet::protocol::FetchUpgradeResponse& response) {
    JSValue result = JS_NewObject(ctx);
    if (JS_IsException(result))
        return result;
    if (JS_SetPropertyStr(ctx, result, "status", JS_NewUint32(ctx, response.status)) < 0 ||
        JS_SetPropertyStr(ctx, result, "statusText",
                          channel_byte_string_value(ctx, response.status_text)) < 0 ||
        JS_SetPropertyStr(ctx, result, "url",
                          JS_NewStringLen(ctx, response.url.data(), response.url.size())) < 0 ||
        JS_SetPropertyStr(ctx, result, "redirected", JS_NewBool(ctx, response.redirected)) < 0) {
        JS_FreeValue(ctx, result);
        return JS_EXCEPTION;
    }
    JSValue headers = JS_NewArray(ctx);
    if (JS_IsException(headers)) {
        JS_FreeValue(ctx, result);
        return headers;
    }
    for (size_t index = 0; index < response.headers.size(); ++index) {
        JSValue pair = JS_NewArray(ctx);
        if (JS_IsException(pair) ||
            JS_SetPropertyUint32(
                ctx, pair, 0, channel_byte_string_value(ctx, response.headers[index].first)) < 0 ||
            JS_SetPropertyUint32(
                ctx, pair, 1, channel_byte_string_value(ctx, response.headers[index].second)) < 0) {
            JS_FreeValue(ctx, pair);
            JS_FreeValue(ctx, headers);
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
        if (JS_SetPropertyUint32(ctx, headers, static_cast<uint32_t>(index), pair) < 0) {
            JS_FreeValue(ctx, headers);
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
    }
    if (JS_SetPropertyStr(ctx, result, "headers", headers) < 0) {
        JS_FreeValue(ctx, result);
        return JS_EXCEPTION;
    }
    return result;
}

bool WorkerRuntime::dispatch_connection_event(uint32_t id, ConnectionOwner& owner) {
    // C15 (reference): handlers run CONCURRENTLY — a previous
    // handler's pending promise does not gate the next event. Each
    // dispatch mints its own token (budget per event) and settled()
    // retires by registry lookup; the JS side preserves per-message
    // send order through the dispatch-sequence commit flush.
    if (owner.abandoned) {
        owner.events.clear();
        return true;
    }
    if (owner.proxy_peer)
        return true;
    if (!owner.committed || owner.events.empty())
        return true;
    if (id && owner.fetch_upgrade && !owner.fetch_body && !owner.fetch_accepted &&
        !owner.cancel_requested && !owner.events.front().has_http_response)
        return true;
    if (owner.awaiting_activation) {
        const auto terminal = std::find_if(
            owner.events.begin(), owner.events.end(), [](const ConnectionEvent& event) {
                return (!event.message && !event.clean) ||
                       (event.type && (std::strcmp(event.type, "disconnect") == 0 ||
                                       std::strcmp(event.type, "failure") == 0));
            });
        if (terminal == owner.events.end())
            return true;
        // Bound messages in their existing native reservations until peer
        // acceptance. A terminal cancels that wait and drops prior data.
        owner.events.erase(owner.events.begin(), terminal);
    }
    ConnectionEvent& event = owner.events.front();
    const uint64_t now = uv_hrtime();
    const uint64_t duration = config_.timeout_ms > std::numeric_limits<uint64_t>::max() / 1000000u
                                  ? std::numeric_limits<uint64_t>::max()
                                  : config_.timeout_ms * 1000000u;
    const uint64_t deadline = duration > std::numeric_limits<uint64_t>::max() - now
                                  ? std::numeric_limits<uint64_t>::max()
                                  : now + duration;
    std::unique_ptr<RequestToken> allocation(
        new RequestToken(next_token_generation_++, owner.request_id, deadline));
    RequestToken* token = allocation.get();
    token->connection_id = id;
    token->connection_dial_id = id ? 0 : owner.dial_id;
    token->connection_open_event = event.type && (std::strcmp(event.type, "open") == 0 ||
                                                  std::strcmp(event.type, "fetchresponse") == 0);
    token->origin_generation = owner.origin_generation;
    token->registered = true;
    token_registry_.emplace(token->generation, token);
    if (token->connection_id != 0 || token->connection_dial_id != 0) {
        ++active_connection_tokens_;
    }
    allocation.release();
    retained_refs_ += 1;
    owner.active_event = token->generation;
    owner.active_message = event.message;
    JSValue bytes = JS_UNDEFINED;
    if (event.message) {
        const size_t size = static_cast<size_t>(event.message->size());
        uint8_t* buffer = static_cast<uint8_t*>(js_malloc(ctx_, size ? size : 1));
        if (!buffer) {
            JS_ThrowOutOfMemory(ctx_);
            return false;
        }
        size_t offset = 0;
        for (const auto& chunk : event.message->chunks()) {
            if (chunk.size())
                std::memcpy(buffer + offset, chunk.data(), chunk.size());
            offset += chunk.size();
        }
        // ArrayBuffer creation has not taken ownership on failure in
        // this pinned QuickJS. Free the JS-accounted native buffer on
        // that path; once created the ArrayBuffer owns it, including
        // typed-array constructor failure.
        JSValue backing =
            JS_NewArrayBuffer(ctx_, buffer, size, 0, free_channel_js_bytes, NULL, false);
        if (JS_IsException(backing)) {
            js_free(ctx_, buffer);
            return false;
        }
        // This C API calls the pinned constructor directly; unlike a
        // JS call it does not pad optional arguments with undefined.
        JSValue view_arguments[] = {backing, JS_NewInt32(ctx_, 0), JS_UNDEFINED};
        bytes = JS_NewTypedArray(ctx_, 3, view_arguments, JS_TYPED_ARRAY_UINT8);
        JS_FreeValue(ctx_, backing);
        if (JS_IsException(bytes))
            return false;
    }
    JSValue metadata =
        event.has_http_response ? channel_http_metadata(ctx_, event.http_response) : JS_UNDEFINED;
    if (JS_IsException(metadata)) {
        JS_FreeValue(ctx_, bytes);
        return false;
    }
    JSValue arguments[] = {JS_NewBigUint64(ctx_, token->generation),
                           JS_NewString(ctx_, event.type      ? event.type
                                              : event.message ? "message"
                                                              : "close"),
                           bytes,
                           JS_NewBool(ctx_, event.message && event.message->text()),
                           JS_NewUint32(ctx_, event.code),
                           JS_NewStringLen(ctx_, event.reason.data(), event.reason.size()),
                           JS_NewBool(ctx_, event.clean),
                           JS_NewUint32(ctx_, id),
                           metadata};
    RequestToken* previous = current_token_;
    current_token_ = token;
    const bool called = call_bridge(owner.callback, 9, arguments);
    current_token_ = previous;
    for (auto argument : arguments)
        JS_FreeValue(ctx_, argument);
    owner.events.pop_front();
    return called;
}

bool WorkerRuntime::stop_native_proxy(uint32_t id) {
    namespace p = workerlet::protocol;
    auto found = connections_.find(id);
    if (found == connections_.end())
        return true;
    const uint32_t ids[] = {id, found->second.proxy_peer};
    for (uint32_t current : ids) {
        auto item = connections_.find(current);
        if (item == connections_.end() || item->second.proxy_stopped)
            continue;
        auto& owner = item->second;
        owner.proxy_stopped = true;
        owner.abandoned = true;
        owner.local_outgoing_open = false;
        owner.events.clear();
        owner.withheld_credit = 0;
        workerlet::ChannelEntry entry;
        if (!owner.cancel_requested && channels_->registry().find(current, &entry) &&
            (entry.phase == workerlet::ChannelPhase::Open ||
             entry.phase == workerlet::ChannelPhase::Closing)) {
            if (!cancel_channel_resource(current, p::kCancelLocal))
                return false;
            owner.cancel_requested = true;
        }
        close_connection_resources(current, owner);
    }
    return true;
}

bool WorkerRuntime::pump_native_proxies() {
    namespace p = workerlet::protocol;
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (!owner.proxy_peer || owner.proxy_stopped || owner.active_event)
            continue;
        auto peer = connections_.find(owner.proxy_peer);
        if (peer == connections_.end()) {
            if (!stop_native_proxy(item.first))
                return false;
            continue;
        }
        while (!owner.events.empty()) {
            auto& event = owner.events.front();
            if (event.message) {
                std::string error;
                if (!channels_->forward_message(owner.proxy_peer, event.message, &error)) {
                    if (error == "channel send budget exceeded")
                        break;
                    if (!stop_native_proxy(item.first))
                        return false;
                    break;
                }
            } else if (!event.clean) {
                if (!stop_native_proxy(item.first))
                    return false;
                break;
            } else {
                workerlet::ChannelEntry entry;
                if (!peer->second.proxy_send_closed &&
                    channels_->registry().find(owner.proxy_peer, &entry) &&
                    (entry.phase == workerlet::ChannelPhase::Open ||
                     entry.phase == workerlet::ChannelPhase::Closing) &&
                    !entry.direction[1].close_sent) {
                    p::ChannelClosePayload close;
                    close.channel_id = owner.proxy_peer;
                    close.close_kind = p::kCloseInitiated;
                    close.code = event.code == 1005 ? 0 : event.code;
                    close.flags = close.code ? p::kCloseFlagCodePresent : 0;
                    close.reason = event.reason;
                    p::Frame frame;
                    frame.version = p::kVersion;
                    frame.type = p::kChannelClose;
                    if (!p::encode_channel_close(close, &frame.payload) ||
                        !enqueue_channel_control(frame))
                        return false;
                    peer->second.proxy_send_closed = true;
                    peer->second.local_outgoing_open = false;
                }
            }
            owner.events.pop_front();
        }
    }
    return true;
}

bool WorkerRuntime::native_proxy_peer_live(const ConnectionOwner& owner) const {
    if (!owner.proxy_peer || owner.proxy_stopped)
        return false;
    const auto peer = connections_.find(owner.proxy_peer);
    return peer != connections_.end() &&
           (!peer->second.events.empty() || channels_->has_pending_send(owner.proxy_peer) ||
            channels_->registry().find(owner.proxy_peer, nullptr));
}

void WorkerRuntime::pump_channels() {
    if (!channels_ || channel_pump_active_ || shutting_down_)
        return;
    channel_pump_active_ = true;
    struct Reset {
        bool& value;
        ~Reset() { value = false; }
    } reset{channel_pump_active_};
    std::string error;
    for (auto& item : pending_connections_) {
        auto& owner = item.second;
        if (owner.handshake.payload.empty())
            continue;
        if (!channels_->transmit(owner.handshake, channel_writer, this, &error)) {
            if (!error.empty()) {
                enter_poison("channel OPEN sequence");
                return;
            }
            break;
        }
        std::vector<uint8_t>().swap(owner.handshake.payload);
    }
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (owner.committed || owner.dial_id)
            continue;
        auto response = responses_.find(owner.request_id);
        if (response == responses_.end() || response->second.phase != ResponsePhase::kOpen)
            continue;
        RequestToken* http_token = response->second.token;
        const bool had_root_wait_until =
            config_.module_worker_present && (candidate_tail_groups_.contains(owner.request_id) ||
                                              published_tail_groups_.contains(owner.request_id));
        const size_t handshake_wire_size =
            workerlet::protocol::kHeaderSize + owner.handshake.payload.size();
        const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
            owner.request_id, response->second, handshake_wire_size, true, true);
        if (tail_res == TailAdmissionResult::kDeferBackpressure ||
            tail_res == TailAdmissionResult::kStep1PublishedOnly) {
            continue;
        }
        if (!channels_->transmit(owner.handshake, channel_writer, this, &error)) {
            if (!error.empty()) {
                enter_poison("channel upgrade sequence");
                return;
            }
            continue;
        }
        workerlet::ChannelAuthority authority; // immutable User origin
        channels_->register_authority(item.first, authority);
        owner.committed = true;
        if (had_root_wait_until && http_token != NULL) {
            // Branch B dual ownership split (module-worker-runtime.md §4.3):
            // allocate an independent conn_origin_token (generation_C != generation_T)
            // so connection events/resources never collide with the root tail token.
            RequestToken* conn_origin =
                acquire_token(next_token_generation_++, owner.request_id, 0);
            conn_origin->registered = true;
            token_registry_[conn_origin->generation] = conn_origin;
            retained_refs_ += 1;
            conn_origin->connection_id = item.first;
            ++active_connection_tokens_;
            conn_origin->origin_generation = conn_origin->generation;
            conn_origin->connection_event_settled = false;
            conn_origin->deadline_ns = 0;

            http_token->upgrade_source_channel = 0;
            owner.handshake_origin_generation = http_token->generation;
            owner.has_handshake_origin_generation = true;
            owner.origin_generation = conn_origin->generation;
            retain_token(conn_origin);
            owner.origin_token = conn_origin;
            RequestToken* old_coupling = owner.coupling_token;
            retain_token(conn_origin);
            owner.coupling_token = conn_origin;
            if (old_coupling != NULL) {
                release_token(old_coupling);
            }
        }
        if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
            on_tail_http_terminal_committed(owner.request_id, http_token);
        }
        RequestToken* previous = current_token_;
        current_token_ = response->second.token;
        JSValue value = JS_NewUint32(ctx_, item.first);
        JSValue result = JS_Call(ctx_, owner.resolve, JS_UNDEFINED, 1, &value);
        JS_FreeValue(ctx_, value);
        JS_FreeValue(ctx_, result);
        current_token_ = previous;
        JS_FreeValue(ctx_, owner.resolve);
        owner.resolve = JS_UNDEFINED;
        JS_FreeValue(ctx_, owner.reject);
        owner.reject = JS_UNDEFINED;
        std::vector<uint8_t>().swap(owner.handshake.payload);
        erase_response(response);
        remember_terminal(owner.request_id);
    }
    if (!pump_native_proxies()) {
        enter_poison("native proxy control budget exceeded");
        return;
    }
    for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
        const uint32_t id = workerlet::protocol::load_u32_at(it->payload.data());
        if (it->type == workerlet::protocol::kChannelClose && channels_->has_pending_send(id)) {
            ++it;
            continue;
        }
        if (it->type == workerlet::protocol::kChannelCancel && !id) {
            workerlet::protocol::ChannelCancelPayload cancel;
            workerlet::protocol::decode_channel_cancel(it->payload.data(), it->payload.size(),
                                                       &cancel, &error);
            auto pending = pending_connections_.find(cancel.dial_id);
            if (pending != pending_connections_.end() && !pending->second.handshake.payload.empty())
                break;
        }
        error.clear();
        if (!channels_->transmit(*it, channel_writer, this, &error)) {
            if (!error.empty()) {
                enter_poison("channel control sequence");
                return;
            }
            break;
        }
        if (it->type == workerlet::protocol::kChannelAck) {
            workerlet::protocol::ChannelAckPayload ack;
            workerlet::protocol::decode_channel_ack(it->payload.data(), it->payload.size(), &ack,
                                                    &error);
            if (ack.kind == workerlet::protocol::kAckDialResult) {
                if (ack.channel_id)
                    connections_.at(ack.channel_id).committed = true;
                else if (pending_connections_.count(ack.dial_id))
                    pending_connections_.at(ack.dial_id).committed = true;
            }
        } else if (it->type == workerlet::protocol::kChannelCancel && !id) {
            workerlet::protocol::ChannelCancelPayload cancel;
            workerlet::protocol::decode_channel_cancel(it->payload.data(), it->payload.size(),
                                                       &cancel, &error);
            auto pending = pending_connections_.find(cancel.dial_id);
            if (pending != pending_connections_.end() && !pending->second.close_event_queued) {
                ConnectionEvent event;
                event.type = "failure";
                event.code = 1006;
                event.clean = false;
                event.reason = "WebSocket connection cancelled";
                pending->second.events.push_back(std::move(event));
                pending->second.committed = true;
                pending->second.close_event_queued = true;
            }
        }
        it = channel_controls_.erase(it);
    }
    for (size_t quantum = 0; quantum < 32; ++quantum) {
        error.clear();
        const size_t reserve = std::min<size_t>(4096, config_.max_queued_bytes / 4);
        const size_t capacity = wire_payload_capacity();
        if (capacity < reserve + 4)
            break;
        if (!channels_->transmit_fragment(channel_writer, this, &error, capacity - reserve - 4)) {
            if (!error.empty())
                enter_poison("channel DATA sequence");
            break;
        }
    }
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (!owner.proxy_peer || owner.proxy_stopped || !owner.withheld_credit ||
            !owner.events.empty() || channels_->has_pending_send(owner.proxy_peer))
            continue;
        workerlet::ChannelEntry entry;
        if (channels_->registry().find(item.first, &entry) && !entry.direction[1].close_sent &&
            !return_fetch_credit(item.first, owner.withheld_credit)) {
            enter_poison("native proxy credit control budget exceeded");
            return;
        }
        owner.withheld_credit = 0;
    }
    for (auto it = connections_.begin(); it != connections_.end();) {
        auto& owner = it->second;
        workerlet::ChannelEntry entry;
        if (!channels_->registry().find(it->first, &entry) ||
            (entry.direction[0].close_sent && entry.direction[1].close_sent))
            close_connection_resources(it->first, owner);
        if (!dispatch_connection_event(it->first, owner)) {
            enter_poison("connection event allocation failed");
            return;
        }
        if (owner.committed && !owner.active_event && owner.events.empty() &&
            !(owner.transport_disconnected && owner.local_outgoing_open) &&
            !owner.lifetime_pinned && !native_proxy_peer_live(owner) &&
            !connection_http_request_active(owner) &&
            !channels_->registry().find(it->first, NULL)) {
            JS_FreeValue(ctx_, owner.callback);
            cancel_binding_calls_for_owner(owner.request_id, owner.origin_generation);
            release_coupling(owner);
            release_origin_token(owner);
            it = connections_.erase(it);
        } else
            ++it;
    }
    for (auto it = pending_connections_.begin(); it != pending_connections_.end();) {
        auto& owner = it->second;
        if (!channels_->registry().pending_dial(it->first))
            close_connection_resources(0, owner);
        if (!dispatch_connection_event(0, owner)) {
            enter_poison("dial event allocation failed");
            return;
        }
        if (owner.committed && !owner.active_event && owner.events.empty() &&
            !connection_http_request_active(owner) &&
            !channels_->registry().pending_dial(it->first)) {
            JS_FreeValue(ctx_, owner.callback);
            it = pending_connections_.erase(it);
        } else
            ++it;
    }
}

void WorkerRuntime::expire_connection_events() {
    if (connections_.empty() && active_connection_tokens_ == 0)
        return;
    const uint64_t now = uv_hrtime();
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (!owner.committed || !owner.awaiting_activation || owner.abandoned ||
            !owner.coupling_token || !owner.coupling_deadline_ns ||
            now < owner.coupling_deadline_ns)
            continue;
        owner.coupling_deadline_ns = 0;
        // Allow the pending JS cleanup jobs to run after the deadline.
        // The transport is cancelled below; its capabilities are not
        // promoted into an accepted application connection.
        owner.coupling_token->deadline_ns = 0;
        if (interrupted_request_id_ == owner.request_id)
            interrupted_request_id_ = 0;
        if (channels_->registry().find(item.first, nullptr) && !owner.cancel_requested) {
            if (!cancel_channel_resource(item.first, workerlet::protocol::kCancelTimeout)) {
                enter_poison("coupling timeout control budget exceeded");
                return;
            }
            owner.cancel_requested = true;
        }
        // A buffered clean Close must not hide expiry. Replace it with
        // an internal failure that wakes the coupling wait; application
        // callbacks remain suppressed until a successful activation.
        owner.events.clear();
        ConnectionEvent event;
        event.type = "failure";
        event.code = 1006;
        event.clean = false;
        event.reason = "WebSocket peer acceptance deadline exceeded";
        owner.events.push_back(std::move(event));
        owner.close_event_queued = true;
    }
    if (active_connection_tokens_ == 0)
        return;
    for (auto& item : token_registry_) {
        RequestToken* token = item.second;
        if ((!token->connection_id && !token->connection_dial_id) || token->terminal ||
            !token->deadline_ns || now < token->deadline_ns)
            continue;
        token->terminal = true;
        token->deadline_ns = 0;
        token->last_reclaim_refs_ = token->refs;
        token->reclaim_grace = true;
        request_reclaim(token);
        cancel_binding_calls_for_owner(token->request_id, io_context_identity(token));
        if (token->connection_id &&
            !cancel_channel_resource(token->connection_id, workerlet::protocol::kCancelTimeout))
            enter_poison("channel event timeout");
        if (interrupted_request_id_ == token->request_id)
            interrupted_request_id_ = 0;
    }
}

void WorkerRuntime::clear_connections() {
    channel_controls_.clear();
    for (auto& item : connections_) {
        close_connection_resources(item.first, item.second);
        JS_FreeValue(ctx_, item.second.callback);
        JS_FreeValue(ctx_, item.second.resolve);
        JS_FreeValue(ctx_, item.second.reject);
        release_coupling(item.second);
        release_origin_token(item.second);
    }
    connections_.clear();
    for (auto& item : pending_connections_) {
        close_connection_resources(0, item.second);
        JS_FreeValue(ctx_, item.second.callback);
    }
    pending_connections_.clear();
    if (active_connection_tokens_ == 0)
        return;
    std::vector<uint64_t> candidates;
    candidates.reserve(active_connection_tokens_);
    for (const auto& item : token_registry_) {
        const RequestToken* token = item.second;
        if (token->connection_id || token->connection_dial_id)
            candidates.push_back(item.first);
    }
    for (uint64_t generation : candidates) {
        auto found = token_registry_.find(generation);
        if (found != token_registry_.end())
            retire_connection_token(found->second);
    }
}

} // namespace worker
} // namespace workerlet
