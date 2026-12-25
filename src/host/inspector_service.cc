#include "host/inspector_service.h"

#include "host/safe_fd_read.h"
#include "common/json_escape.h"
#include "host/net_target.h"
#include "common/win32_compat.h"

#include <jansson.h>

#ifdef WORKERLET_HOST_NETWORKING
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#endif

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace workerlet::host {

namespace {

unsigned char ascii_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(static_cast<unsigned char>(a[i])) !=
            ascii_lower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool ascii_istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && ascii_iequals(s.substr(0, prefix.size()), prefix);
}

std::string json_id_key(json_t* id_val) {
    if (!id_val) {
        return "";
    }
    if (json_is_integer(id_val)) {
        return "i:" + std::to_string(json_integer_value(id_val));
    }
    if (json_is_string(id_val)) {
        return std::string("s:") + json_string_value(id_val);
    }
    if (json_is_real(id_val)) {
        return "r:" + std::to_string(json_real_value(id_val));
    }
    return "";
}

bool is_valid_host_port(std::string_view port) {
    if (port.empty() || port.size() > 5) {
        return false;
    }
    std::uint32_t value = 0;
    for (char c : port) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
    }
    return value >= 1u && value <= 65535u;
}

} // namespace

bool is_valid_inspector_host_header(std::string_view host_header) {
    if (host_header.empty()) {
        return false;
    }
    std::string_view host = host_header;
    if (host.front() == '[') {
        const std::size_t close_bracket = host.find(']');
        if (close_bracket == std::string_view::npos) {
            return false;
        }
        const std::string_view tail = host.substr(close_bracket + 1);
        if (!tail.empty()) {
            if (tail.front() != ':' || !is_valid_host_port(tail.substr(1))) {
                return false;
            }
        }
        host = host.substr(0, close_bracket + 1);
        return host == "[::1]";
    }
    const std::size_t colon = host.find(':');
    if (colon != std::string_view::npos) {
        if (!is_valid_host_port(host.substr(colon + 1))) {
            return false;
        }
        host = host.substr(0, colon);
    }
    return host == "127.0.0.1" || ascii_iequals(host, "localhost");
}

bool is_valid_inspector_ws_origin(std::optional<std::string_view> origin_header) {
    if (!origin_header.has_value()) {
        return true;
    }
    const std::string_view origin = *origin_header;
    if (origin.empty()) {
        return false;
    }
    if (ascii_istarts_with(origin, "devtools://")) {
        return origin.size() > std::string_view("devtools://").size();
    }
    if (ascii_istarts_with(origin, "chrome-devtools://")) {
        return origin.size() > std::string_view("chrome-devtools://").size();
    }
    return false;
}

bool parse_inspector_loopback_endpoint(std::string_view spec, std::string* out_host,
                                       std::uint16_t* out_port, std::string* error) {
    if (spec.empty()) {
        if (error) {
            *error = "inspector endpoint must not be empty";
        }
        return false;
    }
    if (spec == "on") {
        if (out_host) {
            *out_host = "127.0.0.1";
        }
        if (out_port) {
            *out_port = 9229;
        }
        return true;
    }
    std::string host;
    std::uint16_t port = 0;
    if (!workerlet::parse_tcp_endpoint(std::string(spec), &host, &port, /*allow_zero_port=*/true)) {
        if (error) {
            *error =
                "invalid inspector endpoint (expected on or loopback:port): " + std::string(spec);
        }
        return false;
    }
    if (host != "127.0.0.1" && host != "::1" && !ascii_iequals(host, "localhost")) {
        if (error) {
            *error =
                "inspector endpoint must bind loopback only (127.0.0.1, [::1], or localhost): " +
                std::string(spec);
        }
        return false;
    }
    if (out_host) {
        *out_host =
            (host == "::1") ? "::1" : (ascii_iequals(host, "localhost") ? "127.0.0.1" : host);
    }
    if (out_port) {
        *out_port = port;
    }
    return true;
}

bool is_inspector_unblock_method(std::string_view method) {
    return method == "Runtime.terminateExecution" || method == "Debugger.pause" ||
           method == "Debugger.resume" || method == "Debugger.disable" ||
           method == "Debugger.stepOver" || method == "Debugger.stepInto" ||
           method == "Debugger.stepOut";
}

InboundCommandInspection PauseGateTracker::on_inbound_command(std::string_view utf8_json) {
    InboundCommandInspection res;
    json_error_t jerr = {};
    json_t* root = json_loadb(utf8_json.data(), utf8_json.size(), 0, &jerr);
    if (!root || !json_is_object(root)) {
        if (root) {
            json_decref(root);
        }
        return res;
    }
    res.valid_json = true;
    json_t* id_val = json_object_get(root, "id");
    if (id_val) {
        res.id_key = json_id_key(id_val);
        res.has_id = !res.id_key.empty();
    }
    json_t* method_val = json_object_get(root, "method");
    if (json_is_string(method_val)) {
        res.method = json_string_value(method_val);
        res.is_unblock = is_inspector_unblock_method(res.method);
    }
    // Commands without a valid scalar JSON-RPC "id" are rejected locally by
    // InspectorService and never forwarded to the Worker; do not mutate gate
    // state or emit fast control interrupts for them.
    if (!res.has_id) {
        json_decref(root);
        return res;
    }
    if (res.method == "Debugger.enable") {
        debugger_enabled_ = true;
        pending_gate_cmd_ids_.insert(res.id_key);
    } else if (res.method == "Debugger.disable") {
        debugger_enabled_ = false;
        pending_gate_cmd_ids_.insert(res.id_key);
    } else if (res.method == "Debugger.setSkipAllPauses") {
        json_t* params = json_object_get(root, "params");
        json_t* skip_val = json_is_object(params) ? json_object_get(params, "skip") : nullptr;
        if (json_is_boolean(skip_val)) {
            user_skip_all_pauses_ = json_is_true(skip_val);
        }
        pending_gate_cmd_ids_.insert(res.id_key);
    } else if (res.method == "Debugger.pause") {
        // Emit fast op = 3 ONLY immediately on arrival when eligible and no gate mutation is
        // in flight. Never emit belatedly on reply (§7.2.3).
        if (debugger_enabled_ && !user_skip_all_pauses_ && pending_gate_cmd_ids_.empty()) {
            res.emit_fast_pause = true;
        }
    } else if (res.method == "Runtime.terminateExecution") {
        res.emit_terminate = true;
    }
    json_decref(root);
    return res;
}

bool PauseGateTracker::on_outbound_message(std::string_view utf8_json,
                                           std::string* out_reply_id_key) {
    json_error_t jerr = {};
    json_t* root = json_loadb(utf8_json.data(), utf8_json.size(), 0, &jerr);
    if (!root || !json_is_object(root)) {
        if (root) {
            json_decref(root);
        }
        return false;
    }
    json_t* id_val = json_object_get(root, "id");
    bool is_reply = false;
    if (id_val) {
        const std::string key = json_id_key(id_val);
        if (!key.empty()) {
            is_reply = true;
            pending_gate_cmd_ids_.erase(key);
            if (out_reply_id_key) {
                *out_reply_id_key = key;
            }
        }
    }
    json_decref(root);
    return is_reply;
}

bool InboundQuotaTracker::try_admit(bool is_unblock, std::size_t bytes, const std::string& id_key) {
    if (id_key.empty()) {
        return false;
    }
    if (is_unblock) {
        if (unblock_count_ >= kInspectorUnblockCmdCapCount ||
            bytes > kInspectorUnblockCmdCapBytes ||
            unblock_bytes_ > kInspectorUnblockCmdCapBytes - bytes) {
            return false;
        }
        unblock_count_++;
        unblock_bytes_ += bytes;
    } else {
        if (regular_count_ >= kInspectorRegularCmdCapCount ||
            bytes > kInspectorRegularCmdCapBytes ||
            regular_bytes_ > kInspectorRegularCmdCapBytes - bytes) {
            return false;
        }
        regular_count_++;
        regular_bytes_ += bytes;
    }
    inflight_.push_back(TrackedCmd{id_key, is_unblock, bytes});
    return true;
}

void InboundQuotaTracker::on_reply(const std::string& id_key) {
    if (id_key.empty()) {
        return;
    }
    for (auto it = inflight_.begin(); it != inflight_.end(); ++it) {
        if (it->id_key == id_key) {
            if (it->is_unblock) {
                if (unblock_count_ > 0) {
                    unblock_count_--;
                }
                unblock_bytes_ = unblock_bytes_ >= it->bytes ? unblock_bytes_ - it->bytes : 0;
            } else {
                if (regular_count_ > 0) {
                    regular_count_--;
                }
                regular_bytes_ = regular_bytes_ >= it->bytes ? regular_bytes_ - it->bytes : 0;
            }
            inflight_.erase(it);
            return;
        }
    }
}

WsOutboundWriteQueue::EnqueueStatus
WsOutboundWriteQueue::enqueue(std::string msg, std::shared_ptr<std::string>* start_write_out) {
    if (start_write_out) {
        start_write_out->reset();
    }
    if (closing_) {
        return EnqueueStatus::kClosingIgnored;
    }
    const std::size_t total_msgs = pending_outbox_.size() + (in_flight_payload_ ? 1u : 0u);
    const std::size_t total = pending_bytes_ + in_flight_bytes_;
    if (total_msgs >= kInspectorWsOutboundCapMsgs || msg.size() > kInspectorWsOutboundCapBytes ||
        total > kInspectorWsOutboundCapBytes - msg.size()) {
        return EnqueueStatus::kOverflow;
    }
    if (!in_flight_payload_) {
        in_flight_bytes_ = msg.size();
        in_flight_payload_ = std::make_shared<std::string>(std::move(msg));
        if (start_write_out) {
            *start_write_out = in_flight_payload_;
        }
        return EnqueueStatus::kAccepted;
    }
    pending_bytes_ += msg.size();
    pending_outbox_.push_back(std::move(msg));
    return EnqueueStatus::kAccepted;
}

std::optional<WsOutboundWriteQueue::PendingClose>
WsOutboundWriteQueue::request_close(std::uint16_t code, std::string reason, bool for_shutdown) {
    if (for_shutdown) {
        shutting_down_ = true;
    }
    if (closing_) {
        return std::nullopt;
    }
    closing_ = true;
    // Discard ONLY unsent messages still waiting in pending_outbox_; never destroy
    // in_flight_payload_, which must stay valid until async_write completes.
    pending_outbox_.clear();
    pending_bytes_ = 0;
    if (reason.size() > 123u) {
        reason.resize(123u);
    }
    if (for_shutdown) {
        close_dispatched_ = true;
        pending_close_.reset();
        return std::nullopt;
    }
    PendingClose pc{code, std::move(reason)};
    if (!in_flight_payload_) {
        close_dispatched_ = true;
        return pc;
    }
    pending_close_ = std::move(pc);
    return std::nullopt;
}

WsOutboundWriteQueue::CompletionAction WsOutboundWriteQueue::on_write_complete(bool succeeded) {
    CompletionAction act;
    if (in_flight_payload_) {
        in_flight_bytes_ = 0;
        in_flight_payload_.reset();
    }
    if (!succeeded) {
        pending_outbox_.clear();
        pending_bytes_ = 0;
        pending_close_.reset();
        closing_ = true;
        act.notify_closed = true;
        return act;
    }
    if (closing_) {
        if (!shutting_down_ && !close_dispatched_ && pending_close_.has_value()) {
            close_dispatched_ = true;
            act.deferred_close = std::move(pending_close_);
            pending_close_.reset();
        }
        return act;
    }
    if (!pending_outbox_.empty()) {
        std::string next = std::move(pending_outbox_.front());
        pending_outbox_.pop_front();
        const std::size_t sz = next.size();
        pending_bytes_ = pending_bytes_ >= sz ? pending_bytes_ - sz : 0;
        in_flight_bytes_ = sz;
        in_flight_payload_ = std::make_shared<std::string>(std::move(next));
        act.next_write = in_flight_payload_;
    }
    return act;
}

#ifdef WORKERLET_HOST_NETWORKING

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

class InspectorServiceImpl : public std::enable_shared_from_this<InspectorServiceImpl> {
  public:
    InspectorServiceImpl(InspectorServiceOptions options, InspectorTransportSink sink)
        : options_(std::move(options)), sink_(std::move(sink)), acceptor_(ioc_),
          accept_retry_timer_(ioc_) {}

    ~InspectorServiceImpl() { stop(); }

    bool start(std::string* error) {
        std::string host;
        std::uint16_t port = 0;
        if (!parse_inspector_loopback_endpoint(options_.listen_spec, &host, &port, error)) {
            return false;
        }
        boost::system::error_code ec;
        const auto addr = net::ip::make_address(host, ec);
        if (ec || !addr.is_loopback()) {
            if (error) {
                *error = "inspector endpoint is not a valid loopback address: " + host;
            }
            return false;
        }
        tcp::endpoint ep(addr, port);
        acceptor_.open(ep.protocol(), ec);
        if (ec) {
            if (error) {
                *error = "inspector acceptor open failed: " + ec.message();
            }
            return false;
        }
        acceptor_.set_option(net::socket_base::reuse_address(true), ec);
        acceptor_.bind(ep, ec);
        if (ec) {
            if (error) {
                *error = "inspector bind failed on " + options_.listen_spec + ": " + ec.message();
            }
            return false;
        }
        acceptor_.listen(net::socket_base::max_listen_connections, ec);
        if (ec) {
            if (error) {
                *error = "inspector listen failed: " + ec.message();
            }
            return false;
        }
        const tcp::endpoint bound = acceptor_.local_endpoint(ec);
        if (ec) {
            if (error) {
                *error = "inspector local_endpoint failed: " + ec.message();
            }
            return false;
        }
        bound_port_.store(bound.port(), std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            const std::string addr_str = bound.address().to_string();
            if (bound.address().is_v6()) {
                bound_authority_ = "[" + addr_str + "]:" + std::to_string(bound.port());
            } else {
                bound_authority_ = addr_str + ":" + std::to_string(bound.port());
            }
        }
        do_accept();
        io_thread_ = std::thread([this]() { ioc_.run(); });
        return true;
    }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        net::post(ioc_, [this]() {
            boost::system::error_code ec;
            accept_retry_timer_.cancel();
            acceptor_.close(ec);
            auto http_conns = std::move(active_http_conns_);
            active_http_conns_.clear();
            for (const auto& conn : http_conns) {
                if (conn) {
                    conn->close_from_service();
                }
            }
            for (auto& kv : targets_) {
                if (kv.second.ws_session) {
                    kv.second.ws_session->close_for_shutdown();
                    kv.second.ws_session.reset();
                }
            }
            auto closing_ws = std::move(closing_ws_sessions_);
            closing_ws_sessions_.clear();
            publish_diagnostics_on_io();
            for (const auto& ws : closing_ws) {
                if (ws) {
                    ws->close_for_shutdown();
                }
            }
        });
        if (io_thread_.joinable()) {
            io_thread_.join();
        }
    }

    void on_worker_event(const workerlet::inspector::Event& event) {
        if (stopped_.load(std::memory_order_acquire)) {
            return;
        }
        auto self = shared_from_this();
        net::post(ioc_, [self, event]() { self->handle_worker_event_on_io(event); });
    }

    std::uint16_t bound_port() const { return bound_port_.load(std::memory_order_acquire); }

    std::string bound_authority() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return bound_authority_;
    }

    std::string http_base_url() const { return "http://" + bound_authority(); }

    std::vector<InspectorTargetInfo> targets_snapshot() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return public_targets_;
    }

    InspectorServiceDiagnostics diagnostics_snapshot() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return diagnostics_;
    }

  private:
    void publish_diagnostics_on_io() {
        InspectorServiceDiagnostics diag;
        diag.active_http_conns = active_http_conns_.size();
        diag.closing_ws_sessions = closing_ws_sessions_.size();
        diag.transient_accept_errors = transient_accept_errors_;
        for (const auto& s : closing_ws_sessions_) {
            if (s) {
                diag.closing_ws_retained_bytes += s->outbound_total_bytes();
            }
        }
        std::lock_guard<std::mutex> lock(state_mutex_);
        diagnostics_ = diag;
    }
    class WsSession;

    struct TargetSlot {
        InspectorTargetInfo info;
        std::uint32_t active_conn_seq = 0;
        std::shared_ptr<WsSession> ws_session;
        PauseGateTracker pause_gate;
        InboundQuotaTracker inbound_quota;
        bool reassembling = false;
        std::uint32_t reassembly_conn_seq = 0;
        std::string reassembly_buf;
    };

    class WsSession : public std::enable_shared_from_this<WsSession> {
      public:
        WsSession(std::weak_ptr<InspectorServiceImpl> service, tcp::socket socket,
                  std::uint64_t target_id, std::uint32_t conn_seq)
            : service_(std::move(service)), ws_(std::move(socket)), target_id_(target_id),
              conn_seq_(conn_seq) {
            ws_.text(true);
            // Chromium's chrome://inspect TCP WebSocket bridge stalls on fragmented
            // (FIN=0) RFC 6455 continuation frames; emit each CDP message as a single
            // unfragmented text frame like V8/Node.js Inspector.
            ws_.auto_fragment(false);
            ws_.read_message_max(kInspectorMaxMessageBytes);
        }

        void accept_and_run(http::request<http::string_body> req) {
            auto self = shared_from_this();
            accept_active_ = true;
            auto on_accept = [self](beast::error_code ec) {
                self->accept_active_ = false;
                if (ec || self->outbound_.shutting_down()) {
                    if (self->deferred_write_until_accept_) {
                        self->deferred_write_until_accept_.reset();
                        (void)self->outbound_.on_write_complete(/*succeeded=*/false);
                        if (auto svc = self->service_.lock()) {
                            svc->publish_diagnostics_on_io();
                        }
                    }
                    self->deferred_close_until_accept_.reset();
                    self->detach_from_target();
                    self->maybe_retire_closing_session();
                    return;
                }
                if (self->deferred_write_until_accept_) {
                    auto payload = std::move(self->deferred_write_until_accept_);
                    self->start_async_write(std::move(payload));
                    if (!self->outbound_.closing()) {
                        self->do_read();
                    }
                    return;
                }
                if (self->deferred_close_until_accept_.has_value()) {
                    auto pc = std::move(*self->deferred_close_until_accept_);
                    self->deferred_close_until_accept_.reset();
                    self->dispatch_ws_close(pc);
                    return;
                }
                if (self->outbound_.closing()) {
                    self->maybe_retire_closing_session();
                    return;
                }
                self->do_read();
            };
            if (auto svc = service_.lock(); svc && svc->options_.accept_hook_for_test) {
                auto hook = svc->options_.accept_hook_for_test;
                auto shared_cb =
                    std::make_shared<std::function<void(beast::error_code)>>(std::move(on_accept));
                const bool intercepted = hook([ioc = &svc->ioc_, shared_cb](bool fail_accept) {
                    net::post(*ioc, [shared_cb, fail_accept]() {
                        (*shared_cb)(fail_accept ? beast::error_code(net::error::connection_reset)
                                                 : beast::error_code{});
                    });
                });
                if (intercepted) {
                    return;
                }
                ws_.async_accept(req, [shared_cb](beast::error_code ec) { (*shared_cb)(ec); });
                return;
            }
            ws_.async_accept(req, std::move(on_accept));
        }

        void enqueue_text(std::string msg) {
            std::shared_ptr<std::string> payload;
            const auto status = outbound_.enqueue(std::move(msg), &payload);
            if (status == WsOutboundWriteQueue::EnqueueStatus::kClosingIgnored) {
                return;
            }
            if (status == WsOutboundWriteQueue::EnqueueStatus::kOverflow) {
                // Separate logical target detach from completed transport teardown:
                // keep the session in closing_ws_sessions_ and preserve outbound_
                // close state (do not set shutting_down_) so a responsive client
                // still receives its 1013 close frame once the active write
                // completes, while service stop() can still cancel the socket if
                // I/O remains pending.
                close_from_service(websocket::close_code::try_again_later, "slow client");
                detach_from_target();
                return;
            }
            if (payload) {
                if (accept_active_) {
                    deferred_write_until_accept_ = std::move(payload);
                } else {
                    start_async_write(std::move(payload));
                }
            }
        }

        void close_from_service(std::uint16_t code, std::string reason) {
            const auto immediate_close =
                outbound_.request_close(code, std::move(reason), /*for_shutdown=*/false);
            if (auto svc = service_.lock()) {
                if (svc->stopped_.load(std::memory_order_acquire)) {
                    close_for_shutdown();
                    return;
                }
                svc->closing_ws_sessions_.insert(shared_from_this());
                svc->publish_diagnostics_on_io();
            }
            if (immediate_close.has_value()) {
                if (accept_active_) {
                    deferred_close_until_accept_ = *immediate_close;
                } else {
                    dispatch_ws_close(*immediate_close);
                }
            }
        }

        void close_for_shutdown() {
            (void)outbound_.request_close(websocket::close_code::going_away, "inspector shutdown",
                                          /*for_shutdown=*/true);
            beast::error_code ec;
            beast::get_lowest_layer(ws_).socket().shutdown(tcp::socket::shutdown_both, ec);
            beast::get_lowest_layer(ws_).socket().close(ec);
            maybe_retire_closing_session();
        }

        void detach_from_target() {
            if (detached_from_target_) {
                return;
            }
            detached_from_target_ = true;
            if (auto svc = service_.lock()) {
                svc->handle_ws_closed_on_io(target_id_, conn_seq_);
            }
        }

        std::uint32_t conn_seq() const noexcept { return conn_seq_; }
        std::size_t outbound_total_bytes() const noexcept { return outbound_.total_bytes(); }

      private:
        void maybe_retire_closing_session() {
            if (accept_active_ || read_active_ || outbound_.writing() || close_in_flight_) {
                return;
            }
            if (auto svc = service_.lock()) {
                svc->closing_ws_sessions_.erase(shared_from_this());
                svc->publish_diagnostics_on_io();
            }
        }

        void do_read() {
            auto self = shared_from_this();
            read_active_ = true;
            read_buf_.clear();
            ws_.async_read(read_buf_, [self](beast::error_code ec, std::size_t) {
                self->read_active_ = false;
                if (ec) {
                    self->detach_from_target();
                    self->maybe_retire_closing_session();
                    return;
                }
                if (self->outbound_.closing()) {
                    self->maybe_retire_closing_session();
                    return;
                }
                const std::string text = beast::buffers_to_string(self->read_buf_.data());
                if (auto svc = self->service_.lock()) {
                    if (!svc->handle_ws_inbound_on_io(self->target_id_, self->conn_seq_, text)) {
                        self->maybe_retire_closing_session();
                        return;
                    }
                }
                self->do_read();
            });
        }

        void start_async_write(std::shared_ptr<std::string> payload) {
            auto self = shared_from_this();
            const net::const_buffer buf = net::buffer(*payload);
            ws_.async_write(
                buf, [self, payload = std::move(payload)](beast::error_code ec, std::size_t) {
                    const auto action = self->outbound_.on_write_complete(!ec);
                    if (self->outbound_.closing()) {
                        if (auto svc = self->service_.lock()) {
                            svc->publish_diagnostics_on_io();
                        }
                    }
                    if (action.notify_closed) {
                        self->detach_from_target();
                        self->maybe_retire_closing_session();
                        return;
                    }
                    if (action.deferred_close.has_value()) {
                        self->dispatch_ws_close(*action.deferred_close);
                        return;
                    }
                    if (self->outbound_.closing()) {
                        self->maybe_retire_closing_session();
                        return;
                    }
                    if (action.next_write) {
                        self->start_async_write(action.next_write);
                    }
                });
        }

        void dispatch_ws_close(const WsOutboundWriteQueue::PendingClose& pc) {
            auto self = shared_from_this();
            if (auto svc = service_.lock()) {
                if (svc->stopped_.load(std::memory_order_acquire)) {
                    close_for_shutdown();
                    return;
                }
                svc->closing_ws_sessions_.insert(self);
                svc->publish_diagnostics_on_io();
            }
            close_in_flight_ = true;
            websocket::close_reason cr;
            cr.code = pc.code;
            cr.reason = pc.reason;
            ws_.async_close(cr, [self](beast::error_code) {
                self->close_in_flight_ = false;
                if (self->read_active_) {
                    beast::error_code ec;
                    beast::get_lowest_layer(self->ws_).socket().shutdown(tcp::socket::shutdown_both,
                                                                         ec);
                    beast::get_lowest_layer(self->ws_).socket().close(ec);
                }
                self->maybe_retire_closing_session();
            });
        }

        std::weak_ptr<InspectorServiceImpl> service_;
        websocket::stream<beast::tcp_stream> ws_;
        beast::flat_buffer read_buf_;
        WsOutboundWriteQueue outbound_;
        std::shared_ptr<std::string> deferred_write_until_accept_;
        std::optional<WsOutboundWriteQueue::PendingClose> deferred_close_until_accept_;
        bool accept_active_ = false;
        bool read_active_ = false;
        bool close_in_flight_ = false;
        bool detached_from_target_ = false;
        std::uint64_t target_id_ = 0;
        std::uint32_t conn_seq_ = 0;
    };

    class HttpConnection : public std::enable_shared_from_this<HttpConnection> {
      public:
        HttpConnection(std::weak_ptr<InspectorServiceImpl> service, tcp::socket socket,
                       std::chrono::milliseconds timeout)
            : service_(std::move(service)), stream_(std::move(socket)), timeout_(timeout) {}

        void run() {
            auto self = shared_from_this();
            if (timeout_.count() > 0) {
                stream_.expires_after(timeout_);
            }
            http::async_read(stream_, buffer_, req_, [self](beast::error_code ec, std::size_t) {
                if (ec || self->closed_) {
                    if (auto svc = self->service_.lock()) {
                        svc->retire_http_conn_on_io(self);
                    }
                    return;
                }
                if (auto svc = self->service_.lock()) {
                    svc->handle_http_request_on_io(self, std::move(self->req_));
                }
            });
        }

        void send_response(http::status status, std::string_view content_type, std::string body) {
            if (closed_) {
                if (auto svc = service_.lock()) {
                    svc->retire_http_conn_on_io(shared_from_this());
                }
                return;
            }
            auto resp = std::make_shared<http::response<http::string_body>>(status, 11);
            resp->set(http::field::content_type, content_type);
            resp->set(http::field::cache_control, "no-store");
            resp->keep_alive(false);
            resp->body() = std::move(body);
            resp->prepare_payload();
            auto self = shared_from_this();
            if (timeout_.count() > 0) {
                stream_.expires_after(timeout_);
            }
            http::async_write(stream_, *resp, [self, resp](beast::error_code, std::size_t) {
                beast::error_code ec;
                self->stream_.socket().shutdown(tcp::socket::shutdown_send, ec);
                if (auto svc = self->service_.lock()) {
                    svc->retire_http_conn_on_io(self);
                }
            });
        }

        void close_from_service() {
            if (closed_) {
                return;
            }
            closed_ = true;
            stream_.expires_never();
            beast::error_code ec;
            stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
            stream_.socket().close(ec);
        }

        tcp::socket release_socket() {
            closed_ = true;
            stream_.expires_never();
            return stream_.release_socket();
        }

      private:
        std::weak_ptr<InspectorServiceImpl> service_;
        beast::tcp_stream stream_;
        beast::flat_buffer buffer_;
        http::request<http::string_body> req_;
        std::chrono::milliseconds timeout_{kInspectorDefaultHttpTimeoutMs};
        bool closed_ = false;
    };

    void retire_http_conn_on_io(const std::shared_ptr<HttpConnection>& conn) {
        active_http_conns_.erase(conn);
        publish_diagnostics_on_io();
    }

    static bool is_terminal_accept_error(const beast::error_code& ec) noexcept {
        return ec == net::error::operation_aborted || ec == net::error::bad_descriptor ||
               ec == boost::system::errc::operation_canceled ||
               ec == boost::system::errc::bad_file_descriptor ||
               ec == boost::system::errc::invalid_argument;
    }

    static bool is_resource_exhausted_accept_error(const beast::error_code& ec) noexcept {
        return ec == net::error::no_descriptors || ec == net::error::no_buffer_space ||
               ec == net::error::no_memory || ec == boost::system::errc::too_many_files_open ||
               ec == boost::system::errc::too_many_files_open_in_system ||
               ec == boost::system::errc::no_buffer_space ||
               ec == boost::system::errc::not_enough_memory;
    }

    void handle_tcp_accept_on_io(beast::error_code ec, tcp::socket socket) {
        if (stopped_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
            beast::error_code ignored;
            socket.close(ignored);
            return;
        }
        if (ec) {
            if (is_terminal_accept_error(ec)) {
                return;
            }
            transient_accept_errors_++;
            publish_diagnostics_on_io();
            if (is_resource_exhausted_accept_error(ec)) {
                auto self = shared_from_this();
                accept_retry_timer_.expires_after(
                    std::chrono::milliseconds(kInspectorAcceptRetryBackoffMs));
                accept_retry_timer_.async_wait([self](beast::error_code timer_ec) {
                    if (!timer_ec && !self->stopped_.load(std::memory_order_acquire) &&
                        self->acceptor_.is_open()) {
                        self->do_accept();
                    }
                });
                return;
            }
            do_accept();
            return;
        }
        if (active_http_conns_.size() >= options_.max_active_http_conns) {
            beast::error_code ignored;
            socket.shutdown(tcp::socket::shutdown_both, ignored);
            socket.close(ignored);
            if (!stopped_.load(std::memory_order_acquire)) {
                do_accept();
            }
            return;
        }
        auto conn =
            std::make_shared<HttpConnection>(shared_from_this(), std::move(socket),
                                             std::chrono::milliseconds(options_.http_timeout_ms));
        active_http_conns_.insert(conn);
        publish_diagnostics_on_io();
        conn->run();
        if (!stopped_.load(std::memory_order_acquire)) {
            do_accept();
        }
    }

    void do_accept() {
        if (stopped_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
            return;
        }
        auto self = shared_from_this();
        if (options_.tcp_accept_error_hook_for_test) {
            const int injected_errno = options_.tcp_accept_error_hook_for_test();
            if (injected_errno != 0) {
                net::post(ioc_, [self, injected_errno]() {
                    self->handle_tcp_accept_on_io(
                        beast::error_code(injected_errno, boost::system::generic_category()),
                        tcp::socket(self->ioc_));
                });
                return;
            }
        }
        acceptor_.async_accept([self](beast::error_code ec, tcp::socket socket) {
            self->handle_tcp_accept_on_io(ec, std::move(socket));
        });
    }

    void refresh_public_targets_locked() {
        public_targets_.clear();
        public_targets_.reserve(targets_.size());
        for (const auto& kv : targets_) {
            public_targets_.push_back(kv.second.info);
        }
    }

    std::string build_json_list_body() const {
        const std::string authority = bound_authority();
        std::string out = "[";
        bool first = true;
        for (const auto& kv : targets_) {
            const InspectorTargetInfo& info = kv.second.info;
            if (!first) {
                out.push_back(',');
            }
            first = false;
            const std::string ws_url = "ws://" + authority + "/" + info.uuid;
            const std::string frontend_url =
                "devtools://devtools/bundled/js_app.html?experiments=true&v8only=true&ws=" +
                authority + "/" + info.uuid;
            const std::string compat_frontend_url =
                "devtools://devtools/bundled/inspector.html?experiments=true&v8only=true&ws=" +
                authority + "/" + info.uuid;
            const char* description = (info.kind == workerlet::protocol::kInspectorTargetApp)
                                          ? "workerlet App"
                                          : "workerlet Binding";
            out += "{\"description\":\"";
            out += description;
            out += "\",\"devtoolsFrontendUrl\":\"";
            out += workerlet::json_escape(frontend_url);
            out += "\",\"devtoolsFrontendUrlCompat\":\"";
            out += workerlet::json_escape(compat_frontend_url);
            out += "\",\"id\":\"";
            out += workerlet::json_escape(info.uuid);
            out += "\",\"title\":\"";
            out += workerlet::json_escape(info.name);
            out += "\",\"type\":\"node\",\"url\":\"";
            out += workerlet::json_escape(info.name);
            out += "\",\"webSocketDebuggerUrl\":\"";
            out += workerlet::json_escape(ws_url);
            out += "\"}";
        }
        out.push_back(']');
        return out;
    }

    void handle_http_request_on_io(const std::shared_ptr<HttpConnection>& conn,
                                   http::request<http::string_body> req) {
        // Anti-DNS-rebinding Host gate (§7.2.1).
        const auto host_it = req.find(http::field::host);
        if (host_it == req.end() || !is_valid_inspector_host_header(std::string_view(
                                        host_it->value().data(), host_it->value().size()))) {
            conn->send_response(http::status::forbidden, "text/plain", "Forbidden Host");
            return;
        }
        const std::string_view target_path(req.target().data(), req.target().size());

        if (websocket::is_upgrade(req)) {
            // Anti-CSWSH Origin gate (§7.2.1): must execute before kClientConnected.
            std::optional<std::string_view> origin_opt;
            const auto origin_it = req.find(http::field::origin);
            if (origin_it != req.end()) {
                origin_opt = std::string_view(origin_it->value().data(), origin_it->value().size());
            }
            if (!is_valid_inspector_ws_origin(origin_opt)) {
                conn->send_response(http::status::forbidden, "text/plain", "Forbidden Origin");
                return;
            }
            if (target_path.size() != 1 + workerlet::protocol::kInspectorUuidLen ||
                target_path.front() != '/') {
                conn->send_response(http::status::not_found, "text/plain", "Unknown Target");
                return;
            }
            const std::string uuid(target_path.substr(1));
            if (!workerlet::protocol::is_valid_uuid_v4(uuid)) {
                conn->send_response(http::status::not_found, "text/plain", "Invalid Target");
                return;
            }
            TargetSlot* slot = nullptr;
            for (auto& kv : targets_) {
                if (kv.second.info.uuid == uuid) {
                    slot = &kv.second;
                    break;
                }
            }
            if (!slot) {
                conn->send_response(http::status::not_found, "text/plain", "Target Not Found");
                return;
            }
            if (slot->ws_session) {
                conn->send_response(http::status::conflict, "text/plain",
                                    "Target Already Attached");
                return;
            }
            const std::uint32_t conn_seq = next_conn_seq_++;
            reset_slot_session(*slot, true);
            slot->active_conn_seq = conn_seq;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                refresh_public_targets_locked();
            }
            retire_http_conn_on_io(conn);
            auto ws = std::make_shared<WsSession>(shared_from_this(), conn->release_socket(),
                                                  slot->info.target_id, conn_seq);
            slot->ws_session = ws;
            if (sink_.send_control) {
                workerlet::protocol::InspectorControlPayload ctrl;
                ctrl.op = workerlet::protocol::kInspectorOpClientConnected;
                ctrl.conn_seq = conn_seq;
                (void)sink_.send_control(slot->info.target_id, ctrl);
            }
            ws->accept_and_run(std::move(req));
            return;
        }

        if (req.method() != http::verb::get) {
            conn->send_response(http::status::method_not_allowed, "text/plain",
                                "Method Not Allowed");
            return;
        }
        if (target_path == "/json" || target_path == "/json/list") {
            conn->send_response(http::status::ok, "application/json; charset=UTF-8",
                                build_json_list_body());
            return;
        }
        if (target_path == "/json/version") {
            const std::string body = "{\"Browser\":\"" +
                                     workerlet::json_escape(options_.browser_version) +
                                     "\",\"Protocol-Version\":\"1.3\"}";
            conn->send_response(http::status::ok, "application/json; charset=UTF-8", body);
            return;
        }
        if (target_path == "/json/protocol") {
            conn->send_response(http::status::ok, "application/json; charset=UTF-8",
                                "{\"version\":{\"major\":\"1\",\"minor\":\"3\"},\"domains\":[]}");
            return;
        }
        conn->send_response(http::status::not_found, "text/plain", "Not Found");
    }

    bool handle_ws_inbound_on_io(std::uint64_t target_id, std::uint32_t conn_seq,
                                 const std::string& utf8_json) {
        auto it = targets_.find(target_id);
        if (it == targets_.end() || it->second.active_conn_seq != conn_seq ||
            !it->second.ws_session) {
            return false;
        }
        TargetSlot& slot = it->second;
        const InboundCommandInspection insp = slot.pause_gate.on_inbound_command(utf8_json);
        if (!insp.valid_json) {
            auto ws = slot.ws_session;
            ws->enqueue_text(
                "{\"id\":null,\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}");
            return slot.ws_session != nullptr;
        }
        if (!insp.has_id) {
            auto ws = slot.ws_session;
            ws->enqueue_text("{\"id\":null,\"error\":{\"code\":-32600,\"message\":\"Invalid "
                             "Request: missing or invalid id\"}}");
            return slot.ws_session != nullptr;
        }
        if (!slot.inbound_quota.try_admit(insp.is_unblock, utf8_json.size(), insp.id_key)) {
            auto ws = slot.ws_session;
            ws->close_from_service(websocket::close_code::try_again_later, "inbox full");
            ws->detach_from_target();
            return false;
        }
        if (sink_.send_message && !utf8_json.empty()) {
            std::vector<std::uint8_t> bytes(utf8_json.begin(), utf8_json.end());
            (void)sink_.send_message(target_id, conn_seq, std::move(bytes));
        }
        if (insp.emit_fast_pause && sink_.send_control) {
            workerlet::protocol::InspectorControlPayload ctrl;
            ctrl.op = workerlet::protocol::kInspectorOpPauseInterrupt;
            ctrl.conn_seq = conn_seq;
            (void)sink_.send_control(target_id, ctrl);
        }
        if (insp.emit_terminate && sink_.send_control) {
            workerlet::protocol::InspectorControlPayload ctrl;
            ctrl.op = workerlet::protocol::kInspectorOpTerminateInterrupt;
            ctrl.conn_seq = conn_seq;
            (void)sink_.send_control(target_id, ctrl);
        }
        return true;
    }

    static void reset_slot_session(TargetSlot& slot, bool attached) {
        slot.ws_session.reset();
        slot.info.client_attached = attached;
        slot.pause_gate = PauseGateTracker{};
        slot.inbound_quota = InboundQuotaTracker{};
        slot.reassembling = false;
        slot.reassembly_conn_seq = 0;
        std::string{}.swap(slot.reassembly_buf);
    }

    void handle_ws_closed_on_io(std::uint64_t target_id, std::uint32_t conn_seq) {
        auto it = targets_.find(target_id);
        if (it == targets_.end() || it->second.active_conn_seq != conn_seq) {
            return;
        }
        TargetSlot& slot = it->second;
        reset_slot_session(slot, false);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            refresh_public_targets_locked();
        }
        if (sink_.send_control) {
            workerlet::protocol::InspectorControlPayload ctrl;
            ctrl.op = workerlet::protocol::kInspectorOpClientDisconnected;
            ctrl.conn_seq = conn_seq;
            (void)sink_.send_control(target_id, ctrl);
        }
    }

    void handle_worker_event_on_io(const workerlet::inspector::Event& ev) {
        switch (ev.kind) {
        case workerlet::inspector::EventKind::kTargetRegistered: {
            TargetSlot& slot = targets_[ev.target_id];
            slot.info.target_id = ev.target_id;
            slot.info.kind = ev.target_kind;
            slot.info.name = ev.target_name;
            slot.info.uuid = ev.target_uuid;
            slot.info.pause_state = workerlet::protocol::kInspectorStateRunning;
            slot.info.client_attached = false;
            std::lock_guard<std::mutex> lock(state_mutex_);
            refresh_public_targets_locked();
            break;
        }
        case workerlet::inspector::EventKind::kInspectorReady: {
            const std::string authority = bound_authority();
            std::string app_uuid;
            auto app_it = targets_.find(0);
            if (app_it != targets_.end()) {
                app_uuid = app_it->second.info.uuid;
            }
            if (options_.print_banner && !app_uuid.empty()) {
                std::fprintf(stderr, "Debugger listening on ws://%s/%s\n", authority.c_str(),
                             app_uuid.c_str());
                std::fprintf(stderr, "Inspector targets: http://%s/json/list\n", authority.c_str());
                std::fflush(stderr);
            }
            if (options_.ready_fd >= 0 && !ready_fd_written_) {
                ready_fd_written_ = true;
                std::string record = "{\"event\":\"inspector_ready\",\"url\":\"http://" +
                                     workerlet::json_escape(authority) + "/json/list\"";
                if (!app_uuid.empty()) {
                    record += ",\"webSocketDebuggerUrl\":\"ws://" +
                              workerlet::json_escape(authority) + "/" +
                              workerlet::json_escape(app_uuid) + "\"";
                }
                record += ",\"targets\":" + build_json_list_body() + "}\n";
                (void)write_all_fd(options_.ready_fd, record);
            }
            break;
        }
        case workerlet::inspector::EventKind::kPauseStateChanged: {
            auto it = targets_.find(ev.target_id);
            if (it != targets_.end()) {
                it->second.info.pause_state = ev.pause_state;
                std::lock_guard<std::mutex> lock(state_mutex_);
                refresh_public_targets_locked();
            }
            break;
        }
        case workerlet::inspector::EventKind::kRequestTargetDisconnect: {
            auto it = targets_.find(ev.target_id);
            if (it != targets_.end() && it->second.active_conn_seq == ev.conn_seq &&
                it->second.ws_session) {
                it->second.ws_session->close_from_service(ev.ws_close_code, ev.reason);
                reset_slot_session(it->second, false);
                std::lock_guard<std::mutex> lock(state_mutex_);
                refresh_public_targets_locked();
            }
            break;
        }
        case workerlet::inspector::EventKind::kMessage: {
            auto it = targets_.find(ev.target_id);
            if (it == targets_.end() || it->second.active_conn_seq != ev.conn_seq ||
                !it->second.ws_session) {
                break;
            }
            TargetSlot& slot = it->second;
            const bool is_start = (ev.message_flags & workerlet::protocol::kFlagStart) != 0;
            const bool is_end = (ev.message_flags & workerlet::protocol::kFlagEnd) != 0;
            if (is_start) {
                slot.reassembling = true;
                slot.reassembly_conn_seq = ev.conn_seq;
                slot.reassembly_buf.clear();
            } else if (!slot.reassembling || slot.reassembly_conn_seq != ev.conn_seq) {
                break;
            }
            const std::size_t cap = options_.max_reassembly_bytes;
            if (ev.message_slice.size() > cap ||
                slot.reassembly_buf.size() > cap - ev.message_slice.size()) {
                auto ws = slot.ws_session;
                std::string{}.swap(slot.reassembly_buf);
                slot.reassembling = false;
                slot.reassembly_conn_seq = 0;
                ws->close_from_service(websocket::close_code::too_big, "message too big");
                ws->detach_from_target();
                break;
            }
            slot.reassembly_buf.append(reinterpret_cast<const char*>(ev.message_slice.data()),
                                       ev.message_slice.size());
            if (!is_end) {
                break;
            }
            std::string complete;
            complete.swap(slot.reassembly_buf);
            std::string{}.swap(slot.reassembly_buf);
            slot.reassembling = false;
            slot.reassembly_conn_seq = 0;
            if (!workerlet::protocol::is_valid_utf8(
                    reinterpret_cast<const std::uint8_t*>(complete.data()), complete.size())) {
                break;
            }
            std::string reply_id;
            if (slot.pause_gate.on_outbound_message(complete, &reply_id)) {
                slot.inbound_quota.on_reply(reply_id);
            }
            slot.ws_session->enqueue_text(std::move(complete));
            break;
        }
        case workerlet::inspector::EventKind::kRequestTerminated:
        case workerlet::inspector::EventKind::kNone:
            break;
        }
    }

    InspectorServiceOptions options_;
    InspectorTransportSink sink_;
    net::io_context ioc_;
    tcp::acceptor acceptor_;
    net::steady_timer accept_retry_timer_;
    std::thread io_thread_;
    std::atomic<bool> stopped_{false};
    std::atomic<std::uint16_t> bound_port_{0};
    bool ready_fd_written_ = false;
    std::uint32_t next_conn_seq_ = 1;
    std::size_t transient_accept_errors_ = 0;
    std::map<std::uint64_t, TargetSlot> targets_;
    std::unordered_set<std::shared_ptr<HttpConnection>> active_http_conns_;
    std::unordered_set<std::shared_ptr<WsSession>> closing_ws_sessions_;

    mutable std::mutex state_mutex_;
    std::string bound_authority_;
    std::vector<InspectorTargetInfo> public_targets_;
    InspectorServiceDiagnostics diagnostics_;
};

InspectorService::InspectorService(InspectorServiceOptions options, InspectorTransportSink sink)
    : impl_(std::make_shared<InspectorServiceImpl>(std::move(options), std::move(sink))) {}

InspectorService::~InspectorService() { stop(); }

bool InspectorService::start(std::string* error) { return impl_->start(error); }
void InspectorService::stop() {
    if (impl_) {
        impl_->stop();
    }
}
void InspectorService::on_worker_event(const workerlet::inspector::Event& event) {
    if (impl_) {
        impl_->on_worker_event(event);
    }
}
std::uint16_t InspectorService::bound_port() const { return impl_ ? impl_->bound_port() : 0; }
std::string InspectorService::bound_authority() const {
    return impl_ ? impl_->bound_authority() : std::string();
}
std::string InspectorService::http_base_url() const {
    return impl_ ? impl_->http_base_url() : std::string();
}
std::vector<InspectorTargetInfo> InspectorService::targets_snapshot() const {
    return impl_ ? impl_->targets_snapshot() : std::vector<InspectorTargetInfo>{};
}
InspectorServiceDiagnostics InspectorService::diagnostics_snapshot() const {
    return impl_ ? impl_->diagnostics_snapshot() : InspectorServiceDiagnostics{};
}

#else

class InspectorServiceImpl {};

InspectorService::InspectorService(InspectorServiceOptions, InspectorTransportSink) {}
InspectorService::~InspectorService() = default;
bool InspectorService::start(std::string* error) {
    if (error) {
        *error = "inspector service requires Boost networking support";
    }
    return false;
}
void InspectorService::stop() {}
void InspectorService::on_worker_event(const workerlet::inspector::Event&) {}
std::uint16_t InspectorService::bound_port() const { return 0; }
std::string InspectorService::bound_authority() const { return {}; }
std::string InspectorService::http_base_url() const { return {}; }
std::vector<InspectorTargetInfo> InspectorService::targets_snapshot() const { return {}; }
InspectorServiceDiagnostics InspectorService::diagnostics_snapshot() const { return {}; }

#endif // WORKERLET_HOST_NETWORKING

} // namespace workerlet::host
