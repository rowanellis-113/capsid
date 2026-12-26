// ManagedListener implementation — see managed_listener.h. One io thread
// runs a Boost.Beast acceptor and every client session; worker responses
// arrive through the §9.2 event sink (pool pump thread → WorkerEventMailbox
// → io thread). The request/response state machine is keyed per
// (executor, request_id) because different executors have independent
// request-id spaces.

#include "host/managed_listener.h"
#include "host/channel_ledger.h"
#include "host/client_disconnect.h"
#include "host/credit_limits.h"
#include "host/metrics.h"
#include "host/net_target.h"

#include "host/listener_cors.h"
#include "host/request_normalization.h"
#include "host/response_body_batch.h"
#include "host/structured_log.h"
#include "host/worker_executor.h"
#include "host/websocket_session.h"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace workerlet::host {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;
using IoExecutor = asio::io_context::executor_type;
using ConcreteTcpSocket = asio::basic_stream_socket<tcp, IoExecutor>;
using ConcreteTcpAcceptor = asio::basic_socket_acceptor<tcp, IoExecutor>;
using ConcreteTcpStream = beast::basic_stream<tcp, IoExecutor, beast::unlimited_rate_policy>;
using ConcreteSteadyTimer =
    asio::basic_waitable_timer<std::chrono::steady_clock,
                               asio::wait_traits<std::chrono::steady_clock>, IoExecutor>;

// Defined at workerlet::host scope after the anonymous namespace (the M1A
// server pattern); the event-bridge types below only hold the pointer.
class ListenerSession;

namespace {

struct PairU64Hash {
    std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& key) const noexcept {
        std::size_t h1 = std::hash<std::uint64_t>{}(key.first);
        std::size_t h2 = std::hash<std::uint64_t>{}(key.second);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

void write_stderr(std::string_view message) {
    std::fwrite(message.data(), 1, message.size(), stderr);
    std::fputc('\n', stderr);
}

// RFC 7230 tchar: the only legal header-name characters.
bool is_token_char(unsigned char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

// RFC 7230 field-value byte: HTAB / SP / VCHAR / obs-text.
bool valid_field_value_byte(unsigned char c) {
    return c == '\t' || (c >= 0x20 && c <= 0x7e) || c >= 0x80;
}

std::string ascii_lower(std::string_view text) {
    std::string lower(text);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return lower;
}

bool ascii_iequals(std::string_view a, std::string_view lower_b) {
    if (a.size() != lower_b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char c = a[i];
        const char lc = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lc != lower_b[i]) {
            return false;
        }
    }
    return true;
}

bool ascii_iequals_anycase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = a[i];
        const char cb = b[i];
        const char lca = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca - 'A' + 'a') : ca;
        const char lcb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb - 'A' + 'a') : cb;
        if (lca != lcb) {
            return false;
        }
    }
    return true;
}

bool is_hop_by_hop_response_header(std::string_view name) {
    return ascii_iequals(name, "connection") || ascii_iequals(name, "keep-alive") ||
           ascii_iequals(name, "proxy-connection") || ascii_iequals(name, "transfer-encoding") ||
           ascii_iequals(name, "te") || ascii_iequals(name, "trailer") ||
           ascii_iequals(name, "upgrade") || ascii_iequals(name, "proxy-authenticate") ||
           ascii_iequals(name, "proxy-authorization");
}

bool is_event_stream_content_type(std::string_view value) {
    std::size_t begin = 0;
    while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) {
        ++begin;
    }
    static constexpr std::string_view kEventStream = "text/event-stream";
    if (value.size() - begin < kEventStream.size() ||
        !std::equal(
            kEventStream.begin(), kEventStream.end(),
            value.begin() + static_cast<std::ptrdiff_t>(begin),
            [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); })) {
        return false;
    }
    std::size_t end = begin + kEventStream.size();
    while (end < value.size() && (value[end] == ' ' || value[end] == '\t')) {
        ++end;
    }
    return end == value.size() || value[end] == ';';
}

std::size_t estimate_request_bytes(const http::request<http::string_body>& request) {
    std::size_t bytes =
        request.method_string().size() + request.target().size() + request.body().size() + 8;
    for (const auto& field : request.base()) {
        bytes += field.name_string().size() + field.value().size() + 4;
    }
    return bytes;
}

// Parses the comma-separated token list of a Connection header and collects
// zero-copy views into `value`. Returns false on an empty or non-token
// nomination, which fails the response closed (RFC 7230 §6.1).
bool collect_connection_nominations(std::string_view value,
                                    std::vector<std::string_view>* nominated) {
    std::size_t begin = 0;
    while (begin <= value.size()) {
        while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) {
            ++begin;
        }
        const std::size_t end = value.find(',', begin);
        const std::size_t token_end = end == std::string_view::npos ? value.size() : end;
        std::size_t trimmed = token_end;
        while (trimmed > begin && (value[trimmed - 1] == ' ' || value[trimmed - 1] == '\t')) {
            --trimmed;
        }
        if (trimmed == begin) {
            return false;
        }
        for (std::size_t index = begin; index < trimmed; ++index) {
            if (!is_token_char(static_cast<unsigned char>(value[index]))) {
                return false;
            }
        }
        nominated->push_back(value.substr(begin, trimmed - begin));
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return true;
}

// The cross-thread bridge for worker events (§9.2). The pool's pump thread
// (the sole drainer of every executor's event queue) posts events here; the
// listener io thread drains them and dispatches into the session layer.
//
// The mailbox OWNS the io_context and lives as long as BOTH the listener
// (its ManagedListenerImpl holds a shared_ptr) and the pool (the event sink and the
// client-bytes loader hold shared_ptrs). The io_context is therefore
// destroyed only when the pump thread is joined and the io thread is
// joined — a post can never race its destruction.
//
// Lock-order rule: post() takes mutex_ and posts onto the io_context while
// still holding it. The pool invokes the sink under the pool mutex, so the
// io thread must NEVER take a lock the pool can hold while holding mutex_
// (it drains with a swap under mutex_ and dispatches AFTER releasing, so
// pick_worker/submit inside a dispatch never nest with mutex_).
class WorkerEventMailbox : public std::enable_shared_from_this<WorkerEventMailbox> {
  public:
    asio::io_context ioc{1};
    // One-time wiring: the io-side batch dispatch target. Must be called before
    // the io thread starts — the drain reads it without the mutex, and
    // post() reads it under the mutex, so it never changes afterwards.
    void set_dispatcher(
        std::function<void(const std::shared_ptr<WorkerExecutor>&, std::vector<WorkerEvent>&)>
            batch_dispatcher,
        std::function<void()> on_batch_drained = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        batch_dispatcher_ = std::move(batch_dispatcher);
        on_batch_drained_ = std::move(on_batch_drained);
    }

    void post(std::shared_ptr<WorkerExecutor> executor, WorkerEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || !batch_dispatcher_) {
            return; // fail closed: no listener side to serve the event
        }
        if (!batches_.empty() && batches_.back().executor == executor) {
            batches_.back().events.push_back(std::move(event));
        } else {
            EventBatch batch;
            batch.executor = std::move(executor);
            batch.events.push_back(std::move(event));
            batches_.push_back(std::move(batch));
        }
        if (!drain_scheduled_) {
            drain_scheduled_ = true;
            // Post under mutex_: serialized against close()/destruction, so a
            // post can never race the io_context.
            asio::post(ioc, [weak = weak_from_this()] {
                if (std::shared_ptr<WorkerEventMailbox> mailbox = weak.lock()) {
                    mailbox->drain();
                }
            });
        }
    }

    void post_batch(const std::shared_ptr<WorkerExecutor>& executor,
                    std::vector<WorkerEvent>& events) {
        if (events.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || !batch_dispatcher_) {
            return;
        }
        if (!batches_.empty() && batches_.back().executor == executor) {
            auto& dst = batches_.back().events;
            dst.insert(dst.end(), std::make_move_iterator(events.begin()),
                       std::make_move_iterator(events.end()));
        } else {
            EventBatch batch;
            batch.executor = executor;
            batch.events.swap(events);
            batches_.push_back(std::move(batch));
        }
        if (!drain_scheduled_) {
            drain_scheduled_ = true;
            asio::post(ioc, [weak = weak_from_this()] {
                if (std::shared_ptr<WorkerEventMailbox> mailbox = weak.lock()) {
                    mailbox->drain();
                }
            });
        }
    }

    void post_task(std::function<void()> task) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || !batch_dispatcher_ || !task) {
            return;
        }
        asio::post(ioc, [weak = weak_from_this(), task = std::move(task)]() mutable {
            if (std::shared_ptr<WorkerEventMailbox> mailbox = weak.lock()) {
                bool closed = false;
                {
                    std::lock_guard<std::mutex> guard(mailbox->mutex_);
                    closed = mailbox->closed_;
                }
                if (!closed) {
                    task();
                }
            }
        });
    }

    // Drops future posts (the listener is stopping). Existing queued events
    // are drained by the io thread and dispatched to an expiring listener —
    // their sessions are being closed anyway.
    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }

  private:
    // Set once via set_dispatcher() before the io thread starts; read by
    // the drain and by post() (under mutex_).
    std::function<void(const std::shared_ptr<WorkerExecutor>&, std::vector<WorkerEvent>&)>
        batch_dispatcher_;
    std::function<void()> on_batch_drained_;

    struct EventBatch {
        std::shared_ptr<WorkerExecutor> executor;
        std::vector<WorkerEvent> events;
    };

    void drain() {
        for (;;) {
            {
                // Swap + dispatch AFTER release (lock-order rule in the class
                // comment): the dispatcher can route through acquire_worker/pick_worker,
                // which takes the pool mutex.
                std::lock_guard<std::mutex> lock(mutex_);
                if (batches_.empty()) {
                    drain_scheduled_ = false;
                    return;
                }
                drain_scratch_.swap(batches_);
            }
            for (auto& batch : drain_scratch_) {
                if (batch_dispatcher_) {
                    batch_dispatcher_(batch.executor, batch.events);
                } else if (batch.executor && !batch.events.empty()) {
                    batch.executor->recycle_events(batch.events);
                }
            }
            drain_scratch_.clear();
            if (on_batch_drained_) {
                on_batch_drained_();
            }
        }
    }

    mutable std::mutex mutex_;
    bool closed_ = false;
    bool drain_scheduled_ = false;
    std::vector<EventBatch> batches_;
    std::vector<EventBatch> drain_scratch_;
};

// Early-credit window (host, spec §8.1): response credit is returned at
// receive time while the per-request HTTP write queue is below this;
// beyond it, credit falls back to write-completion, so a slow client
// cannot make the host buffer unboundedly.
static constexpr std::size_t kEarlyCreditWindow = 64u * 1024u;
// Minimum response-credit batch before sending a kGrantResponseCredit command
// mid-stream; smaller tails flush immediately at write completion or end.
static constexpr std::uint32_t kCreditFlushThreshold = 16u * 1024u;

static constexpr std::size_t kMaxCachedFixedWireCapacity = 16384u;

struct FixedResponseState {
    std::vector<std::uint8_t> wire;
    std::vector<std::uint8_t> body;
};

void append_wire_bytes(std::vector<std::uint8_t>& out, std::string_view text) {
    if (!text.empty()) {
        const auto* begin = reinterpret_cast<const std::uint8_t*>(text.data());
        out.insert(out.end(), begin, begin + text.size());
    }
}

void append_wire_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    char buf[24];
    char* p = buf + sizeof(buf);
    do {
        *--p = static_cast<char>('0' + (value % 10));
        value /= 10;
    } while (value != 0);
    append_wire_bytes(out, std::string_view(p, static_cast<std::size_t>((buf + sizeof(buf)) - p)));
}

bool is_bodyless_status(std::uint16_t status) noexcept { return status == 204 || status == 304; }

bool build_fixed_response_head(unsigned version, std::uint16_t status, bool keep_alive,
                               std::uint64_t fixed_body_size, const FlatHeaderList& headers,
                               FixedResponseState* out) {
    std::size_t headers_bytes = 0;
    bool has_content_length = false;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const std::string_view name = headers.name_at(i);
        const std::string_view value = headers.value_at(i);
        if (ascii_iequals(name, "content-length")) {
            std::uint64_t parsed = 0;
            bool valid = !value.empty();
            for (const char c : value) {
                if (c < '0' || c > '9') {
                    valid = false;
                    break;
                }
                const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
                if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
                    valid = false;
                    break;
                }
                parsed = parsed * 10 + digit;
            }
            if (!valid || parsed != fixed_body_size) {
                return false;
            }
            has_content_length = true;
            if (status != 204) {
                headers_bytes += 40;
            }
        } else {
            headers_bytes += name.size() + value.size() + 4;
        }
    }
    const beast::string_view reason_bv = http::obsolete_reason(static_cast<http::status>(status));
    const std::string_view reason(reason_bv.data(), reason_bv.size());
    out->wire.clear();
    out->body.clear();
    if (out->body.capacity() > kMaxCachedFixedWireCapacity) {
        std::vector<std::uint8_t>().swap(out->body);
    }
    out->wire.reserve(32 + reason.size() + headers_bytes +
                      (!has_content_length && status != 204 ? 40 : 0));

    char status_line[16];
    status_line[0] = 'H';
    status_line[1] = 'T';
    status_line[2] = 'T';
    status_line[3] = 'P';
    status_line[4] = '/';
    status_line[5] = static_cast<char>('0' + ((version / 10) % 10));
    status_line[6] = '.';
    status_line[7] = static_cast<char>('0' + (version % 10));
    status_line[8] = ' ';
    status_line[9] = static_cast<char>('0' + (status / 100));
    status_line[10] = static_cast<char>('0' + ((status / 10) % 10));
    status_line[11] = static_cast<char>('0' + (status % 10));
    status_line[12] = ' ';
    append_wire_bytes(out->wire, std::string_view(status_line, 13));
    append_wire_bytes(out->wire, reason);
    append_wire_bytes(out->wire, "\r\n");

    if (version >= 11 && !keep_alive) {
        append_wire_bytes(out->wire, "Connection: close\r\n");
    } else if (version < 11 && keep_alive) {
        append_wire_bytes(out->wire, "Connection: keep-alive\r\n");
    }

    for (std::size_t i = 0; i < headers.size(); ++i) {
        const std::string_view name = headers.name_at(i);
        const std::string_view value = headers.value_at(i);
        if (ascii_iequals(name, "content-length")) {
            if (status != 204) {
                append_wire_bytes(out->wire, "Content-Length: ");
                append_wire_u64(out->wire, fixed_body_size);
                append_wire_bytes(out->wire, "\r\n");
            }
        } else {
            append_wire_bytes(out->wire, name);
            append_wire_bytes(out->wire, ": ");
            append_wire_bytes(out->wire, value);
            append_wire_bytes(out->wire, "\r\n");
        }
    }
    if (!has_content_length && status != 204) {
        append_wire_bytes(out->wire, "Content-Length: ");
        append_wire_u64(out->wire, fixed_body_size);
        append_wire_bytes(out->wire, "\r\n");
    }
    append_wire_bytes(out->wire, "\r\n");
    return true;
}

struct InlineHttpLease {
    ChannelLedger* ledger = nullptr;
    InlineHttpLease() = default;
    explicit InlineHttpLease(ChannelLedger* l) : ledger(l) {}
    ~InlineHttpLease() {
        if (ledger != nullptr) {
            ledger->release_http();
        }
    }
    InlineHttpLease(InlineHttpLease&& other) noexcept : ledger(other.ledger) {
        other.ledger = nullptr;
    }
    InlineHttpLease& operator=(InlineHttpLease&& other) noexcept {
        if (this != &other) {
            if (ledger != nullptr) {
                ledger->release_http();
            }
            ledger = other.ledger;
            other.ledger = nullptr;
        }
        return *this;
    }
    InlineHttpLease(const InlineHttpLease&) = delete;
    InlineHttpLease& operator=(const InlineHttpLease&) = delete;
};

struct SmallConstBuffers {
    std::array<asio::const_buffer, 4> bufs{};
    std::size_t count = 0;

    using value_type = asio::const_buffer;
    using const_iterator = const asio::const_buffer*;

    void push(asio::const_buffer buf) noexcept {
        if (buf.size() != 0) {
            bufs[count++] = buf;
        }
    }
    const_iterator begin() const noexcept { return bufs.data(); }
    const_iterator end() const noexcept { return bufs.data() + count; }
};

std::size_t format_chunk_header(std::size_t size, char out[24]) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    char tmp[20];
    std::size_t len = 0;
    do {
        tmp[len++] = kHex[size & 0xfu];
        size >>= 4;
    } while (size != 0);
    for (std::size_t i = 0; i < len; ++i) {
        out[i] = tmp[len - 1 - i];
    }
    out[len++] = '\r';
    out[len++] = '\n';
    return len;
}

struct StreamResponseState {
    std::vector<std::uint8_t> head_wire;
    std::vector<std::uint8_t> outgoing;
    char chunk_hdr[24]{};
    std::size_t chunk_hdr_len = 0;
    bool chunked = false;
    bool head_written = false;
    bool end_written = false;
};

void release_stream_outgoing(StreamResponseState* stream) noexcept {
    if (stream != nullptr) {
        std::vector<std::uint8_t>().swap(stream->outgoing);
    }
}

bool build_stream_response_head(unsigned version, std::uint16_t status, bool head_only,
                                bool* keep_alive_inout, const FlatHeaderList& headers,
                                StreamResponseState* out, bool* cl_known_out,
                                std::size_t* cl_remaining_out) {
    std::size_t headers_bytes = 0;
    bool cl_known = false;
    std::size_t cl_remaining = 0;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const std::string_view name = headers.name_at(i);
        const std::string_view value = headers.value_at(i);
        if (ascii_iequals(name, "content-length")) {
            std::uint64_t parsed = 0;
            bool valid = !value.empty();
            for (const char c : value) {
                if (c < '0' || c > '9') {
                    valid = false;
                    break;
                }
                const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
                if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
                    valid = false;
                    break;
                }
                parsed = parsed * 10 + digit;
            }
            if (!valid ||
                parsed > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
                return false;
            }
            if (status != 204) {
                cl_known = true;
                cl_remaining = static_cast<std::size_t>(parsed);
                headers_bytes += name.size() + value.size() + 4;
            }
        } else {
            headers_bytes += name.size() + value.size() + 4;
        }
    }

    // RFC 9112 §6.1 / §6.3: 204 and 304 responses terminate at the empty line
    // after the header block (never emit a 0\r\n\r\n terminator or 204 TE),
    // and HTTP/1.0 unknown-length responses are close-delimited rather than
    // chunked.
    const bool no_body_status = is_bodyless_status(status);
    const bool chunked = !no_body_status && !cl_known && version >= 11;
    if (!no_body_status && !cl_known && version < 11 && !head_only) {
        *keep_alive_inout = false;
    }
    const bool keep_alive = *keep_alive_inout;

    const beast::string_view reason_bv = http::obsolete_reason(static_cast<http::status>(status));
    const std::string_view reason(reason_bv.data(), reason_bv.size());
    out->head_wire.clear();
    release_stream_outgoing(out);
    out->head_wire.reserve(32 + reason.size() + headers_bytes + (chunked ? 32 : 0));

    char status_line[16];
    status_line[0] = 'H';
    status_line[1] = 'T';
    status_line[2] = 'T';
    status_line[3] = 'P';
    status_line[4] = '/';
    status_line[5] = static_cast<char>('0' + ((version / 10) % 10));
    status_line[6] = '.';
    status_line[7] = static_cast<char>('0' + (version % 10));
    status_line[8] = ' ';
    status_line[9] = static_cast<char>('0' + (status / 100));
    status_line[10] = static_cast<char>('0' + ((status / 10) % 10));
    status_line[11] = static_cast<char>('0' + (status % 10));
    status_line[12] = ' ';
    append_wire_bytes(out->head_wire, std::string_view(status_line, 13));
    append_wire_bytes(out->head_wire, reason);
    append_wire_bytes(out->head_wire, "\r\n");

    if (version >= 11 && !keep_alive) {
        append_wire_bytes(out->head_wire, "Connection: close\r\n");
    } else if (version < 11 && keep_alive) {
        append_wire_bytes(out->head_wire, "Connection: keep-alive\r\n");
    }

    for (std::size_t i = 0; i < headers.size(); ++i) {
        const std::string_view name = headers.name_at(i);
        const std::string_view value = headers.value_at(i);
        if (status == 204 && ascii_iequals(name, "content-length")) {
            continue;
        }
        append_wire_bytes(out->head_wire, name);
        append_wire_bytes(out->head_wire, ": ");
        append_wire_bytes(out->head_wire, value);
        append_wire_bytes(out->head_wire, "\r\n");
    }
    if (chunked) {
        append_wire_bytes(out->head_wire, "Transfer-Encoding: chunked\r\n");
    }
    append_wire_bytes(out->head_wire, "\r\n");

    out->chunk_hdr_len = 0;
    out->chunked = chunked;
    out->head_written = false;
    out->end_written = false;
    *cl_known_out = cl_known;
    *cl_remaining_out = cl_remaining;
    return true;
}

// Request state owned by the io thread only.
struct PendingRequest {
    std::shared_ptr<GenerationPool> pool;
    InlineHttpLease http_lease;
    std::shared_ptr<ChannelLease> lease;
    std::string upgrade_key, upgrade_protocols;
    std::shared_ptr<WorkerExecutor> executor;
    std::shared_ptr<ListenerSession> session;
    bool keep_alive = false;
    unsigned version = 11;

    // Request direction.
    std::string request_body;
    std::size_t request_body_offset = 0;
    std::uint64_t request_credit = 0;
    bool request_ended = false;

    // Response direction. Shared ownership keeps the serializer alive
    // through in-flight async writes after the request is erased.
    std::shared_ptr<StreamResponseState> stream;
    // Complete responses advertised by the bounded fixed-body protocol are
    // accumulated to their exact <=4 KiB size and emitted in one HTTP write.
    std::shared_ptr<FixedResponseState> fixed;
    std::size_t fixed_body_expected = 0;
    std::size_t fixed_body_received = 0;
    bool fixed_write_started = false;
    // Response-credit protocol: each queued block remembers whether its
    // credit was returned at receive time (early window) or must be
    // returned on the write completion.
    struct QueuedBody {
        std::vector<std::uint8_t> bytes;
        bool credit_returned_early = false;
    };
    std::vector<QueuedBody> body_queue;
    std::size_t body_queue_bytes = 0; // client-bytes accounting
    std::uint32_t pending_response_credit = 0;
    bool outgoing_credit_returned_early = false;
    bool credit_flush_deferred = false;
    bool head_deferred = false;
    bool head_sent = false;
    bool head_only = false;
    bool writing = false;
    bool end_seen = false;
    bool cl_known = false;
    std::size_t cl_remaining = 0;
    bool holds_streaming_permit = false;
    std::optional<ConcreteSteadyTimer> idle_timer;
};

} // namespace

// One client connection. Owns the socket, the parser and the read
// deadline; the request state lives in ManagedListenerImpl::requests_.
class ListenerSession : public std::enable_shared_from_this<ListenerSession> {
    friend class ManagedListenerImpl;

  public:
    ListenerSession(std::shared_ptr<ManagedListenerImpl> impl, ConcreteTcpSocket socket);

    void start();
    void close();
    bool closed() const { return closed_; }

    ConcreteTcpStream& stream() { return stream_; }

    // Sends a small synchronous response and returns to reading (or closes
    // when keep_alive is false).
    void send_simple(http::status status, std::string_view body, bool keep_alive, unsigned version);

  private:
    struct PreparedRequest {
        bool ok = false;
        std::string application;
        Command begin_command;
        RequestNormalizationError error;
    };

    void read_head();
    void read_body();
    void handle_request(http::request<http::string_body> request,
                        std::optional<PreparedRequest> cached_prepared = std::nullopt);
    // Listener-level CORS: answers a browser preflight (returns false) or
    // records the matched origin for response stamping (returns true).
    bool prepare_cors(const http::request<http::string_body>& request);
    void send_cors_preflight(const http::request<http::string_body>& request);
    void arm_read_timer(bool head_phase);
    void disarm_read_timer();
    void schedule_read_timer(std::chrono::steady_clock::time_point target);
    void on_read_timeout();
    void arm_write_deadline(std::uint64_t ms);
    void disarm_write_deadline();
    void schedule_write_timer(std::chrono::steady_clock::time_point target);
    void start_disconnect_probe();

    std::shared_ptr<ManagedListenerImpl> impl_;
    ConcreteTcpStream stream_;
    beast::flat_buffer buffer_;
    std::optional<http::request_parser<http::string_body>> parser_;
    std::vector<PublicRequestHeaderView> header_views_;
    std::string scratch_app_;
    // The current in-flight request (for the disconnect probe and close).
    std::shared_ptr<WorkerExecutor> current_executor_;
    std::optional<std::uint64_t> current_request_id_;
    ConcreteSteadyTimer read_timer_;
    std::chrono::steady_clock::time_point read_deadline_ =
        std::chrono::steady_clock::time_point::max();
    std::chrono::steady_clock::time_point read_timer_expiry_ =
        std::chrono::steady_clock::time_point::max();
    bool read_timer_armed_ = false;
    // E-3 §9.2 write deadline around one socket write (one request at a time per session).
    ConcreteSteadyTimer write_timer_;
    std::chrono::steady_clock::time_point write_deadline_ =
        std::chrono::steady_clock::time_point::max();
    std::chrono::steady_clock::time_point write_timer_expiry_ =
        std::chrono::steady_clock::time_point::max();
    bool write_timer_armed_ = false;
    // The shared listener-CORS decision engine, engaged only while the
    // listener owns CORS (config.configured). One request is in flight per
    // session at a time, so a single per-session instance is exact.
    std::optional<ListenerCors> cors_;
    bool closed_ = false;
    bool probe_active_ = false;
    bool last_request_head_ = false;
    std::weak_ptr<WebSocketSession> websocket_;
    std::shared_ptr<GenerationPool> current_pool_;
    std::shared_ptr<FixedResponseState> fixed_response_scratch_;
    std::shared_ptr<StreamResponseState> stream_response_scratch_;
};

// The request/response state machine and the io thread.
class ManagedListenerImpl : public std::enable_shared_from_this<ManagedListenerImpl> {
    friend class ListenerSession;
    // The facade needs mailbox_ (wire_pool) and stop_requested_ (running).
    friend class ManagedListener;

  public:
    explicit ManagedListenerImpl(ManagedListenerOptions options)
        : options_(std::move(options)), mailbox_(std::make_shared<WorkerEventMailbox>()),
          max_request_body_bytes_(options_.max_request_body_bytes),
          credit_grant_threshold_(
              clamp_credit_grant_threshold(kCreditFlushThreshold, options_.initial_stream_window)) {
        requests_.reserve(128);
        next_request_id_.reserve(16);
        sessions_.reserve(128);
        streaming_inflight_.reserve(16);
        deferred_heads_.reserve(16);
        deferred_credits_.reserve(16);
        command_pool_.reserve(64);
        const char* bodyless_env = std::getenv("WORKERLET_BODYLESS");
        if (bodyless_env != nullptr && std::strcmp(bodyless_env, "0") == 0) {
            bodyless_enabled_ = false;
            if (options_.log != nullptr) {
                options_.log->log(LogLane::kControl,
                                  {.level = "warn",
                                   .event = log_events::kStartup,
                                   .message = "bodyless request fusion disabled"});
            } else {
                write_stderr("workerlet: bodyless request fusion disabled");
            }
        }
        if (options_.metrics) {
            options_.metrics->observe_channel_budget(service_channel_budget_);
            options_.metrics->observe_channel_budget(
                channel_budget_, options_.config.name.empty() ? "local" : options_.config.name);
        }
    }

    ~ManagedListenerImpl() {
        request_stop();
        if (io_thread_.joinable()) {
            io_thread_.join();
        }
    }

    bool start(std::string* error);
    void stop_accepting();
    void request_stop();
    void request_stop(std::function<void()> on_io_stopped);
    bool wait(std::string* error);
    std::uint16_t bound_port() const { return bound_port_; }
    std::size_t max_session_fixed_wire_capacity_for_test() const {
        if (!io_running_.load(std::memory_order_acquire)) {
            return 0;
        }
        auto done = std::make_shared<std::promise<std::size_t>>();
        std::future<std::size_t> fut = done->get_future();
        asio::post(mailbox_->ioc, [self = shared_from_this(), done] {
            std::size_t max_cap = 0;
            for (const auto& [id, session] : self->sessions_) {
                (void)id;
                if (session && session->fixed_response_scratch_) {
                    max_cap = std::max(max_cap, session->fixed_response_scratch_->wire.capacity());
                    max_cap = std::max(max_cap, session->fixed_response_scratch_->body.capacity());
                }
                if (session && session->stream_response_scratch_) {
                    max_cap =
                        std::max(max_cap, session->stream_response_scratch_->head_wire.capacity());
                    max_cap =
                        std::max(max_cap, session->stream_response_scratch_->outgoing.capacity());
                }
            }
            done->set_value(max_cap);
        });
        return fut.get();
    }
    std::size_t max_session_fixed_body_capacity_for_test() const {
        if (!io_running_.load(std::memory_order_acquire)) {
            return 0;
        }
        auto done = std::make_shared<std::promise<std::size_t>>();
        std::future<std::size_t> fut = done->get_future();
        asio::post(mailbox_->ioc, [self = shared_from_this(), done] {
            std::size_t max_cap = 0;
            for (const auto& [id, session] : self->sessions_) {
                (void)id;
                if (session && session->fixed_response_scratch_) {
                    max_cap = std::max(max_cap, session->fixed_response_scratch_->body.capacity());
                }
            }
            done->set_value(max_cap);
        });
        return fut.get();
    }
    std::size_t max_session_stream_outgoing_capacity_for_test() const {
        if (!io_running_.load(std::memory_order_acquire)) {
            return 0;
        }
        auto done = std::make_shared<std::promise<std::size_t>>();
        std::future<std::size_t> fut = done->get_future();
        asio::post(mailbox_->ioc, [self = shared_from_this(), done] {
            std::size_t max_cap = 0;
            for (const auto& [id, session] : self->sessions_) {
                (void)id;
                if (session && session->stream_response_scratch_) {
                    max_cap =
                        std::max(max_cap, session->stream_response_scratch_->outgoing.capacity());
                }
            }
            done->set_value(max_cap);
        });
        return fut.get();
    }

  private:
    // ---- io-thread helpers ----------------------------------------------

    void io_loop();
    void do_accept();
    void stop_from_io();
    void drop_session(const std::shared_ptr<ListenerSession>& session);
    Command acquire_command() {
        if (!command_pool_.empty()) {
            Command cmd = std::move(command_pool_.back());
            command_pool_.pop_back();
            return cmd;
        }
        return Command{};
    }
    void release_command(Command&& cmd) {
        if (command_pool_.size() < 64u) {
            cmd.reset_for_reuse();
            command_pool_.push_back(std::move(cmd));
        }
    }
    void dispatch_request(const std::shared_ptr<GenerationPool>& pool,
                          GenerationPool::DispatchLease lease,
                          const std::shared_ptr<ListenerSession>& session,
                          http::request<http::string_body> request, Command begin_command,
                          bool upgrade);
    void wire_pool(const std::shared_ptr<GenerationPool>& pool);
    void enqueue_or_reject(const std::shared_ptr<GenerationPool>& pool,
                           const std::shared_ptr<ListenerSession>& session,
                           http::request<http::string_body> request, Command begin_command,
                           bool upgrade);
    void pump_pool_queue(const GenerationPool* pool_key);
    void fail_pool_queue_unavailable(const GenerationPool* pool_key);
    struct PoolQueue;
    void expire_front_queued(PoolQueue& pq);
    void arm_queue_timer(const GenerationPool* pool_key);
    void on_queue_timer(const GenerationPool* pool_key, const beast::error_code ec);
    void cancel_queued_for_session(const GenerationPool* pool_key,
                                   const std::shared_ptr<ListenerSession>& session);
    void begin_request(const std::shared_ptr<GenerationPool>& pool,
                       GenerationPool::DispatchLease lease, std::uint64_t request_id,
                       const std::shared_ptr<ListenerSession>& session,
                       http::request<http::string_body> request, Command begin_command,
                       bool upgrade);
    void handle_worker_event(const std::shared_ptr<WorkerExecutor>& executor, WorkerEvent& event);
    void flush_pending_retires(const std::shared_ptr<WorkerExecutor>& executor) {
        if (!pending_retire_ids_.empty()) {
            if (executor) {
                executor->retire_terminal_requests(pending_retire_ids_);
            }
            pending_retire_ids_.clear();
        }
    }
    void flush_deferred_response_heads();
    void flush_deferred_response_credits();
    void start_streaming_head_write(const std::shared_ptr<WorkerExecutor>& executor,
                                    std::uint64_t request_id, PendingRequest& pending);
    void advance_request_body(const std::shared_ptr<WorkerExecutor>& executor,
                              std::uint64_t request_id);
    void write_body_block(const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id,
                          std::vector<std::uint8_t> bytes, bool credit_returned_early);
    void flush_pending_credit(const std::shared_ptr<WorkerExecutor>& executor,
                              std::uint64_t request_id, PendingRequest& pending, bool force);
    void write_fixed_response(const std::shared_ptr<WorkerExecutor>& executor,
                              std::uint64_t request_id);
    void write_end_block(const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id);
    void finalize_request(const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id,
                          std::shared_ptr<ListenerSession> session);
    void write_channel_metrics_line();
    bool response_may_complete_early(std::uint64_t executor_id, std::uint64_t request_id) const;
    void cancel_request(const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id);
    void retire_worker_terminated_request(const std::shared_ptr<WorkerExecutor>& executor,
                                          std::uint64_t request_id);
    void fail_request(const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id,
                      std::shared_ptr<ListenerSession> session);
    void reject_response_head(const std::shared_ptr<WorkerExecutor>& executor,
                              std::uint64_t request_id, const std::string& reason);
    bool sanitize_response_headers(FlatHeaderList* headers);
    bool acquire_streaming_permit(std::uint64_t executor_id, PendingRequest& pending);
    void release_streaming_permit(PendingRequest& pending);
    std::uint64_t resolve_stream_idle_timeout_ms(const PendingRequest& pending) const;
    std::uint64_t resolve_write_timeout_ms(const PendingRequest& pending) const;
    void arm_stream_idle_timer(const std::shared_ptr<WorkerExecutor>& executor,
                               std::uint64_t request_id, PendingRequest& pending);
    void on_stream_idle_timer(const std::shared_ptr<WorkerExecutor>& executor,
                              std::uint64_t request_id, const beast::error_code ec);
    void arm_write_timer(std::uint64_t request_id, PendingRequest& pending);
    void disarm_write_timer(PendingRequest& pending);

    struct QueuedRequest {
        std::shared_ptr<ListenerSession> session;
        std::shared_ptr<GenerationPool> pool;
        http::request<http::string_body> request;
        Command begin_command;
        bool upgrade = false;
        std::size_t bytes = 0;
        std::optional<std::chrono::steady_clock::time_point> deadline;
    };

    struct PoolQueue {
        std::deque<QueuedRequest> entries;
        std::size_t queued_bytes = 0;
        std::uint64_t queue_timeout_ms = 0;
        std::optional<ConcreteSteadyTimer> timer;
    };

    ManagedListenerOptions options_;
    std::string routing_header_storage_ = "workerlet-app";
    std::string resolved_public_authority_ = options_.config.public_authority;
    RequestRoutingPolicy policy_;
    std::shared_ptr<WorkerEventMailbox> mailbox_;
    const std::uint64_t max_request_body_bytes_;
    const std::uint32_t credit_grant_threshold_;
    std::optional<ConcreteTcpAcceptor> acceptor_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ListenerSession>> sessions_;
    std::uint64_t next_session_id_ = 1;
    std::shared_ptr<ServiceChannelBudget> service_channel_budget_ =
        options_.channel_service_budget ? options_.channel_service_budget
                                        : default_channel_budget();
    std::shared_ptr<ServiceChannelBudget> channel_budget_ = std::make_shared<ServiceChannelBudget>(
        ChannelBudgetLimits{options_.config.limits.channels, 0,
                            options_.config.limits.channel_queue_bytes},
        service_channel_budget_);
    ChannelLedger channel_ledger_{ChannelLedger::Limits{}, channel_budget_.get()};
    std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, PendingRequest, PairU64Hash>
        requests_;
    std::unordered_map<std::uint64_t, std::uint64_t> next_request_id_;
    std::unordered_map<std::uint64_t, std::uint64_t> streaming_inflight_;
    std::vector<std::pair<std::shared_ptr<WorkerExecutor>, std::uint64_t>> deferred_heads_;
    std::vector<std::pair<std::shared_ptr<WorkerExecutor>, std::uint64_t>> deferred_credits_;
    std::vector<std::uint64_t> pending_retire_ids_;
    std::vector<Command> command_pool_;
    std::map<const GenerationPool*, PoolQueue> pool_queues_;
    std::map<std::pair<std::uint64_t, std::uint32_t>, std::shared_ptr<WebSocketSession>>
        websockets_;
    std::uint64_t connections_ = 0;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> stop_requested_ = false;
    std::atomic<bool> started_ = false;
    std::atomic<bool> io_running_ = false;
    bool bodyless_enabled_ = true;
    std::mutex stop_callback_mutex_;
    bool stop_posted_ = false;
    bool io_stopped_ = false;
    std::vector<std::function<void()>> stop_callbacks_;
    std::thread io_thread_;
    std::once_flag wait_once_;
};

ListenerSession::ListenerSession(std::shared_ptr<ManagedListenerImpl> impl,
                                 ConcreteTcpSocket socket)
    : impl_(std::move(impl)), stream_(std::move(socket)), read_timer_(impl_->mailbox_->ioc),
      write_timer_(impl_->mailbox_->ioc) {
    header_views_.reserve(16);
    // TCP_NODELAY on by default (single-connection latency; benchmark
    // parity with the M1A server).
    const char* nodelay = std::getenv("WORKERLET_TCP_NODELAY");
    if (nodelay != nullptr && std::strcmp(nodelay, "0") == 0) {
        write_stderr("workerlet: TCP_NODELAY disabled");
    } else {
        beast::error_code ec;
        stream_.socket().set_option(asio::ip::tcp::no_delay(true), ec);
    }
}

void ListenerSession::start() { read_head(); }

void ListenerSession::read_head() {
    last_request_head_ = false;
    cors_.reset();
    current_pool_.reset();
    current_executor_.reset();
    current_request_id_.reset();
    parser_.emplace();
    parser_->body_limit(boost::none);
    const std::uint64_t header_bytes = impl_->options_.config.limits.header_bytes;
    if (header_bytes != 0) {
        parser_->header_limit(static_cast<std::uint32_t>(
            std::min<std::uint64_t>(header_bytes, std::numeric_limits<std::uint32_t>::max())));
    }
    arm_read_timer(true);
    http::async_read_header(
        stream_, buffer_, *parser_, [self = shared_from_this()](beast::error_code ec, std::size_t) {
            self->disarm_read_timer();
            if (ec) {
                if (ec == http::error::header_limit) {
                    self->send_simple(http::status::request_header_fields_too_large,
                                      "request header limit exceeded", false, 11);
                } else if (ec != asio::error::operation_aborted) {
                    self->close();
                }
                return;
            }
            if (self->parser_->is_done() && (!self->parser_->content_length().has_value() ||
                                             *self->parser_->content_length() == 0)) {
                self->handle_request(self->parser_->release());
                return;
            }
            std::uint64_t limit = self->impl_->max_request_body_bytes_;
            std::optional<PreparedRequest> cached_prepared;
            if (self->impl_->options_.routing && self->parser_) {
                const auto& req = self->parser_->get();
                self->header_views_.clear();
                for (const auto& field : req.base()) {
                    self->header_views_.push_back({field.name_string(), field.value()});
                }
                PreparedRequest prepared;
                prepared.begin_command = self->impl_->acquire_command();
                prepared.ok = normalize_validated_public_request_into(
                    self->impl_->policy_, req.target(), self->header_views_, &prepared.application,
                    &prepared.begin_command.url, &prepared.begin_command.headers, &prepared.error);
                if (prepared.ok) {
                    const std::shared_ptr<const RoutingSnapshot> snapshot =
                        self->impl_->options_.routing->load();
                    if (snapshot != nullptr) {
                        if (const std::shared_ptr<GenerationPool> pool =
                                snapshot->find(prepared.application)) {
                            limit = pool->max_request_body_bytes();
                        }
                    }
                }
                cached_prepared.emplace(std::move(prepared));
            }
            if (self->parser_->content_length().has_value() &&
                *self->parser_->content_length() > limit) {
                if (cached_prepared) {
                    self->impl_->release_command(std::move(cached_prepared->begin_command));
                }
                self->send_simple(http::status::payload_too_large, "request body limit exceeded",
                                  false, self->parser_->get().version());
                return;
            }
            self->parser_->body_limit(limit);
            if (self->parser_->is_done()) {
                self->handle_request(self->parser_->release(), std::move(cached_prepared));
                return;
            }
            if (cached_prepared) {
                self->impl_->release_command(std::move(cached_prepared->begin_command));
            }
            self->read_body();
        });
}

void ListenerSession::read_body() {
    arm_read_timer(false);
    http::async_read(stream_, buffer_, *parser_,
                     [self = shared_from_this()](beast::error_code ec, std::size_t) {
                         self->disarm_read_timer();
                         if (ec) {
                             if (ec == http::error::body_limit) {
                                 self->send_simple(http::status::payload_too_large,
                                                   "request body limit exceeded", false, 11);
                             } else if (ec != asio::error::operation_aborted) {
                                 self->close();
                             }
                             return;
                         }
                         self->handle_request(self->parser_->release());
                     });
}

void ListenerSession::handle_request(http::request<http::string_body> request,
                                     std::optional<PreparedRequest> cached_prepared) {
    last_request_head_ = request.method() == http::verb::head;
    auto release_cached = [&] {
        if (cached_prepared) {
            impl_->release_command(std::move(cached_prepared->begin_command));
        }
    };
    // Listener-level CORS runs before routing: a browser preflight can
    // never carry header-routing's control header (the custom header is
    // exactly what the preflight asks about), so the listener answers it
    // itself; every other request records whether its Origin is allowed
    // so both response paths stamp the matching ACAO.
    if (impl_->options_.config.cors.configured && !prepare_cors(request)) {
        release_cached();
        return; // preflight answered (allowed or rejected)
    }
    header_views_.clear();
    for (const auto& field : request.base()) {
        header_views_.push_back({field.name_string(), field.value()});
    }
    const WebSocketUpgradeCheck ws_check =
        check_websocket_upgrade(header_views_, request.method_string(), request.version());
    const bool upgrade_valid = (ws_check == WebSocketUpgradeCheck::kValid);
    const auto rejection = websocket_upgrade_rejection(ws_check);
    if (rejection.status != 0) {
        release_cached();
        send_simple(static_cast<http::status>(rejection.status), rejection.body, false,
                    request.version());
        return;
    }
    if (upgrade_valid && !request.body().empty()) {
        release_cached();
        send_simple(http::status::bad_request, "WebSocket upgrade must be bodyless", false,
                    request.version());
        return;
    }
    bool norm_ok = false;
    Command begin_command;
    RequestNormalizationError norm_error;
    std::string* app_ptr = &scratch_app_;
    if (cached_prepared) {
        norm_ok = cached_prepared->ok;
        begin_command = std::move(cached_prepared->begin_command);
        norm_error = std::move(cached_prepared->error);
        app_ptr = &cached_prepared->application;
    } else {
        begin_command = impl_->acquire_command();
        norm_ok = normalize_validated_public_request_into(
            impl_->policy_, request.target(), header_views_, &scratch_app_, &begin_command.url,
            &begin_command.headers, &norm_error);
    }
    if (!norm_ok) {
        impl_->release_command(std::move(begin_command));
        const http::status status = norm_error.code == RequestNormalizationErrorCode::kRouteNotFound
                                        ? http::status::not_found
                                        : http::status::bad_request;
        send_simple(status, norm_error.message, request.keep_alive(), request.version());
        return;
    }
    const std::string& application = *app_ptr;
    // One atomic snapshot load; the pool found in it is pinned for the
    // whole request (§9.2). A retired App keeps its route as a tombstone
    // (routed name, no pool): it is permanently gone, so the router
    // answers 404 (§9.6-6), distinct from the 503 reserved for Apps that
    // were never routed.
    const std::shared_ptr<const RoutingSnapshot> snapshot = impl_->options_.routing->load();
    const bool retired = snapshot != nullptr && snapshot->retired(application);
    std::shared_ptr<GenerationPool> pool = snapshot ? snapshot->find(application) : nullptr;
    if (retired) {
        impl_->release_command(std::move(begin_command));
        send_simple(http::status::not_found, "app retired", request.keep_alive(),
                    request.version());
        return;
    }
    if (!impl_->options_.expected_application.empty() &&
        application != impl_->options_.expected_application) {
        impl_->release_command(std::move(begin_command));
        send_simple(http::status::not_found, "app not found", request.keep_alive(),
                    request.version());
        return;
    }
    if (!pool) {
        impl_->release_command(std::move(begin_command));
        send_simple(http::status::service_unavailable, "app not found", request.keep_alive(),
                    request.version());
        return;
    }
    bool at_max_inflight = false;
    GenerationPool::DispatchLease lease = pool->acquire_worker(&at_max_inflight);
    if (!lease && !at_max_inflight) {
        if (pool->state() == GenerationPool::State::kActive && pool->is_elastic()) {
            const auto scale_result = pool->request_scale_out();
            lease = pool->acquire_worker(&at_max_inflight);
            if (!lease && !at_max_inflight &&
                (scale_result == GenerationPool::ScaleOutResult::kSpawnInFlight ||
                 pool->scale_out_in_flight())) {
                current_pool_ = pool;
                impl_->enqueue_or_reject(pool, shared_from_this(), std::move(request),
                                         std::move(begin_command), upgrade_valid);
                impl_->pump_pool_queue(pool.get());
                return;
            }
        }
        if (!lease && !at_max_inflight) {
            impl_->release_command(std::move(begin_command));
            send_simple(http::status::service_unavailable, "worker unavailable", false,
                        request.version());
            return;
        }
    }
    const auto q_it = impl_->pool_queues_.find(pool.get());
    const bool queue_empty = q_it == impl_->pool_queues_.end() || q_it->second.entries.empty();
    // The generation's per-worker inflight ceiling (0 = no cap): acquire_worker
    // reports at_max_inflight consistently against inflight() + pending_dispatches().
    if (!queue_empty || at_max_inflight) {
        lease.release();
        if (at_max_inflight && pool->is_elastic()) {
            (void)pool->request_scale_out();
        }
        current_pool_ = pool;
        impl_->enqueue_or_reject(pool, shared_from_this(), std::move(request),
                                 std::move(begin_command), upgrade_valid);
        return;
    }
    impl_->dispatch_request(pool, std::move(lease), shared_from_this(), std::move(request),
                            std::move(begin_command), upgrade_valid);
}

bool ListenerSession::prepare_cors(const http::request<http::string_body>& request) {
    cors_.emplace(impl_->options_.config.cors);
    const CorsDecision decision = cors_->prepare(request);
    if (decision == CorsDecision::kBadRequest) {
        send_simple(http::status::bad_request, "duplicate Origin header", request.keep_alive(),
                    request.version());
        return false;
    }
    if (decision == CorsDecision::kPreflightAllowed ||
        decision == CorsDecision::kPreflightRejected) {
        send_cors_preflight(request);
        return false;
    }
    return true;
}

void ListenerSession::send_cors_preflight(const http::request<http::string_body>& request) {
    auto response = std::make_shared<http::response<http::string_body>>();
    response->version(request.version());
    response->keep_alive(request.keep_alive());
    cors_->build_preflight(*response);
    response->prepare_payload();
    http::async_write(
        stream_, *response,
        [self = shared_from_this(), response, request](beast::error_code ec, std::size_t) {
            (void)response;
            (void)request;
            if (!ec && request.keep_alive() && !self->closed_) {
                self->read_head();
            } else {
                self->close();
            }
        });
}

void ListenerSession::arm_read_timer(bool head_phase) {
    const std::uint64_t ms = head_phase ? impl_->options_.config.limits.header_timeout_ms
                                        : impl_->options_.config.limits.body_idle_timeout_ms;
    if (ms == 0) {
        read_deadline_ = std::chrono::steady_clock::time_point::max();
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    read_deadline_ = deadline;
    if (!read_timer_armed_ || deadline < read_timer_expiry_) {
        schedule_read_timer(deadline);
    }
}

void ListenerSession::disarm_read_timer() {
    read_deadline_ = std::chrono::steady_clock::time_point::max();
}

void ListenerSession::schedule_read_timer(std::chrono::steady_clock::time_point target) {
    read_timer_armed_ = true;
    read_timer_expiry_ = target;
    read_timer_.expires_at(target);
    read_timer_.async_wait([self = shared_from_this(), target](const beast::error_code ec) {
        if (ec || self->closed_) {
            return;
        }
        if (self->read_timer_expiry_ != target) {
            return;
        }
        self->read_timer_armed_ = false;
        self->read_timer_expiry_ = std::chrono::steady_clock::time_point::max();
        if (self->read_deadline_ == std::chrono::steady_clock::time_point::max()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= self->read_deadline_) {
            self->on_read_timeout();
            return;
        }
        self->schedule_read_timer(self->read_deadline_);
    });
}

// v1 read deadline: close the connection (408 synthesis is deferred to the
// follow-up listener PR). close() cancels the pending read; its completion
// handler sees operation_aborted and returns.
void ListenerSession::on_read_timeout() { close(); }

void ListenerSession::arm_write_deadline(std::uint64_t ms) {
    if (ms == 0) {
        write_deadline_ = std::chrono::steady_clock::time_point::max();
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    write_deadline_ = deadline;
    if (!write_timer_armed_ || deadline < write_timer_expiry_) {
        schedule_write_timer(deadline);
    }
}

void ListenerSession::disarm_write_deadline() {
    write_deadline_ = std::chrono::steady_clock::time_point::max();
}

void ListenerSession::schedule_write_timer(std::chrono::steady_clock::time_point target) {
    write_timer_armed_ = true;
    write_timer_expiry_ = target;
    write_timer_.expires_at(target);
    write_timer_.async_wait([self = shared_from_this(), target](const beast::error_code ec) {
        if (ec || self->closed_) {
            return;
        }
        if (self->write_timer_expiry_ != target) {
            return;
        }
        self->write_timer_armed_ = false;
        self->write_timer_expiry_ = std::chrono::steady_clock::time_point::max();
        if (self->write_deadline_ == std::chrono::steady_clock::time_point::max()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= self->write_deadline_) {
            if (self->current_executor_ && self->current_request_id_) {
                const auto executor = self->current_executor_;
                const std::uint64_t req_id = *self->current_request_id_;
                // The head reached the wire before this timer was armed, so
                // after the cancel only a connection close is legal.
                self->impl_->cancel_request(executor, req_id);
            }
            if (!self->closed_) {
                self->close();
            }
            return;
        }
        self->schedule_write_timer(self->write_deadline_);
    });
}

// While a request is in flight the Host keeps an async_wait on the socket
// so an abortive peer disconnect (RST) cancels the worker request
// immediately (§9.3) instead of waiting for the worker deadline. Mirrors
// the M1A probe.
void ListenerSession::start_disconnect_probe() {
    if (current_executor_ && current_request_id_) {
        const auto found = impl_->requests_.find({current_executor_->id(), *current_request_id_});
        if (found != impl_->requests_.end() && !found->second.upgrade_key.empty())
            return;
    }
    if (probe_active_ || closed_) {
        return;
    }
    probe_active_ = true;
    const auto request_id = current_request_id_;
    const auto executor = current_executor_;
    stream_.socket().async_wait(
        ConcreteTcpSocket::wait_read,
        [self = shared_from_this(), request_id, executor](beast::error_code ec) {
            self->probe_active_ = false;
            if (self->closed_) {
                return;
            }
            // The socket fired while no request was in flight (the previous
            // request finished and its bytes belong to the next parse):
            // leave the data in place and re-arm from the next
            // handle_request.
            if (self->current_request_id_ != request_id || self->current_executor_ != executor ||
                !self->current_request_id_) {
                self->start_disconnect_probe();
                return;
            }
            if (ec) {
                self->close();
                return;
            }
            const auto probe = probe_client_read(self->stream_.socket());
            if (probe == ClientReadProbe::kRetry) {
                self->start_disconnect_probe();
            } else if (probe == ClientReadProbe::kError) {
                self->close();
            } else if (probe == ClientReadProbe::kData &&
                       !self->impl_->response_may_complete_early(executor->id(), *request_id)) {
                // Once the last response block is submitted a keep-alive
                // client may send its next request before our write callback.
                // Earlier pipelined input remains forbidden.
                self->close();
            }
        });
}

void ListenerSession::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (auto websocket = websocket_.lock())
        websocket->abort();
    read_deadline_ = std::chrono::steady_clock::time_point::max();
    read_timer_expiry_ = std::chrono::steady_clock::time_point::max();
    read_timer_armed_ = false;
    read_timer_.cancel();
    write_deadline_ = std::chrono::steady_clock::time_point::max();
    write_timer_expiry_ = std::chrono::steady_clock::time_point::max();
    write_timer_armed_ = false;
    write_timer_.cancel();
    if (current_request_id_ && current_executor_) {
        const auto executor = std::move(current_executor_);
        const std::uint64_t req_id = *current_request_id_;
        current_executor_.reset();
        current_request_id_.reset();
        impl_->cancel_request(executor, req_id);
    } else {
        current_executor_.reset();
        current_request_id_.reset();
        if (current_pool_) {
            impl_->cancel_queued_for_session(current_pool_.get(), shared_from_this());
        }
    }
    current_pool_.reset();
    beast::error_code ec;
    stream_.socket().shutdown(ConcreteTcpSocket::shutdown_both, ec);
    stream_.close();
    impl_->drop_session(shared_from_this());
}

void ListenerSession::send_simple(http::status status, std::string_view body, bool keep_alive,
                                  unsigned version) {
    auto response = std::make_shared<http::response<http::string_body>>();
    response->result(status);
    response->version(version);
    response->keep_alive(keep_alive);
    if (status == http::status::upgrade_required) {
        response->set(http::field::sec_websocket_version, "13");
    }
    response->set(http::field::content_type, "text/plain");
    if (cors_) {
        cors_->stamp(*response);
    }
    if (last_request_head_) {
        response->content_length(body.size());
    } else {
        response->body() = std::string(body);
        response->prepare_payload();
    }
    http::async_write(
        stream_, *response,
        [self = shared_from_this(), response, keep_alive](beast::error_code ec, std::size_t) {
            (void)response;
            if (!ec && keep_alive && !self->closed_) {
                self->read_head();
            } else {
                self->close();
            }
        });
}

// --------------------------------------------------------------------------
// ManagedListenerImpl
// --------------------------------------------------------------------------

bool ManagedListenerImpl::start(std::string* error) {
    if (started_.exchange(true)) {
        if (error != nullptr) {
            *error = "listener already started";
        }
        return false;
    }
    if (stop_requested_.load(std::memory_order_acquire)) {
        if (error != nullptr) {
            *error = "listener stop was requested before start";
        }
        return false;
    }
    if (!options_.routing) {
        if (error != nullptr) {
            *error = "listener requires a routing table";
        }
        return false;
    }

    // Compile + validate the routing policy BEFORE binding: a header-mode
    // listener that is not trusted fails closed at startup (§3.7/§8.1), and
    // a malformed authority never serves a single request.
    const std::string& mode = options_.config.routing.mode;
    if (mode == "path") {
        policy_.mode = RequestRoutingMode::kPath;
    } else if (mode == "subdomain") {
        policy_.mode = RequestRoutingMode::kSubdomain;
    } else if (mode == "header") {
        policy_.mode = RequestRoutingMode::kHeader;
        if (!options_.config.routing.header.empty()) {
            routing_header_storage_ = ascii_lower(options_.config.routing.header);
        } else if (!options_.config.routing.suffix.empty()) {
            routing_header_storage_ = ascii_lower(options_.config.routing.suffix);
        } else {
            routing_header_storage_ = "workerlet-app";
        }
        policy_.routing_header = routing_header_storage_;
    } else if (mode == "single") {
        policy_.mode = RequestRoutingMode::kSingle;
        policy_.single_application = options_.config.routing.single_app;
    } else {
        if (error != nullptr) {
            *error = "listener routing mode must be path, subdomain, header or single";
        }
        return false;
    }
    policy_.public_scheme = (mode == "single" && options_.config.public_scheme.empty())
                                ? std::string_view("http")
                                : std::string_view(options_.config.public_scheme);
    policy_.subdomain_suffix = options_.config.routing.suffix;
    resolved_public_authority_ = options_.config.public_authority;
    const bool deferred_zero_port =
        options_.config.public_origin_auto && resolved_public_authority_.size() >= 2 &&
        resolved_public_authority_.compare(resolved_public_authority_.size() - 2, 2, ":0") == 0;
    std::string prebind_authority_storage;
    if (deferred_zero_port) {
        prebind_authority_storage =
            resolved_public_authority_.substr(0, resolved_public_authority_.size() - 1) + "1";
        policy_.public_authority = prebind_authority_storage;
    } else {
        policy_.public_authority = resolved_public_authority_;
    }
    policy_.trusted_header_routing = options_.config.trusted;
    RequestNormalizationError policy_error;
    if (!is_valid_routing_policy(policy_, &policy_error)) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name +
                     ": invalid routing policy: " + policy_error.message;
        }
        return false;
    }

    // config.tcp accepts "host", "host:port", "[ipv6]", or "[ipv6]:port".
    const std::string& tcp_text = options_.config.tcp;
    std::string host;
    std::uint16_t port = 80;
    if (!tcp_text.empty() && tcp_text.front() == '[' && tcp_text.back() == ']') {
        host = tcp_text.substr(1, tcp_text.size() - 2);
    } else if (tcp_text.find(':') == std::string::npos) {
        host = tcp_text;
    } else if (!workerlet::parse_tcp_endpoint(tcp_text, &host, &port, /*allow_zero_port=*/true)) {
        if (error != nullptr) {
            *error =
                "listener " + options_.config.name + ": invalid tcp endpoint '" + tcp_text + "'";
        }
        return false;
    }
    if (host.empty()) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": empty tcp host";
        }
        return false;
    }

    beast::error_code ec;
    const tcp::endpoint endpoint(asio::ip::make_address(host, ec), port);
    if (ec) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": invalid tcp address '" + host + "'";
        }
        return false;
    }
    acceptor_.emplace(mailbox_->ioc);
    acceptor_->open(endpoint.protocol(), ec);
    if (ec) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": open failed: " + ec.message();
        }
        return false;
    }
    acceptor_->set_option(asio::socket_base::reuse_address(true), ec);
    if (ec) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": option failed: " + ec.message();
        }
        return false;
    }
    acceptor_->bind(endpoint, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": bind failed: " + ec.message();
        }
        return false;
    }
    acceptor_->listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "listener " + options_.config.name + ": listen failed: " + ec.message();
        }
        return false;
    }
    bound_port_ = acceptor_->local_endpoint(ec).port();
    if (ec) {
        if (error != nullptr) {
            *error =
                "listener " + options_.config.name + ": local endpoint failed: " + ec.message();
        }
        return false;
    }
    if (deferred_zero_port && bound_port_ > 0) {
        resolved_public_authority_ =
            resolved_public_authority_.substr(0, resolved_public_authority_.size() - 1) +
            std::to_string(bound_port_);
        policy_.public_authority = resolved_public_authority_;
        RequestNormalizationError bound_policy_error;
        if (!is_valid_routing_policy(policy_, &bound_policy_error)) {
            beast::error_code close_ec;
            acceptor_->close(close_ec);
            acceptor_.reset();
            if (error != nullptr) {
                *error = "listener " + options_.config.name +
                         ": invalid routing policy: " + bound_policy_error.message;
            }
            return false;
        }
    }

    // Wire the event bridge (§9.2): every pool in the current snapshot
    // forwards its events into our mailbox, whose dispatcher routes them
    // into this io thread. Both wirings precede the io thread (and thus
    // the first accept), so a request can never pin a worker before its
    // response path exists. The sink swap is pool-mutex-guarded and the
    // dispatcher is set under the mailbox mutex, so neither wiring can be
    // observed half-made.
    if (const std::shared_ptr<const RoutingSnapshot> snapshot = options_.routing->load()) {
        for (const auto& [application, pool] : snapshot->routes()) {
            (void)application;
            wire_pool(pool);
        }
    }
    mailbox_->set_dispatcher(
        [weak = weak_from_this()](const std::shared_ptr<WorkerExecutor>& executor,
                                  std::vector<WorkerEvent>& events) {
            if (std::shared_ptr<ManagedListenerImpl> self = weak.lock()) {
                for (WorkerEvent& event : events) {
                    self->handle_worker_event(executor, event);
                }
                self->flush_pending_retires(executor);
                if (executor && !events.empty()) {
                    executor->recycle_events(events, &self->command_pool_, 64u);
                }
            } else if (executor && !events.empty()) {
                executor->recycle_events(events);
            }
        },
        [weak = weak_from_this()] {
            if (std::shared_ptr<ManagedListenerImpl> self = weak.lock()) {
                self->flush_deferred_response_heads();
                self->flush_deferred_response_credits();
            }
        });

    io_running_.store(true, std::memory_order_release);
    io_thread_ = std::thread([self = shared_from_this()] { self->io_loop(); });
    return true;
}

void ManagedListenerImpl::io_loop() {
    do_accept();
    mailbox_->ioc.run();
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(stop_callback_mutex_);
        io_stopped_ = true;
        io_running_.store(false, std::memory_order_release);
        callbacks.swap(stop_callbacks_);
    }
    for (auto& cb : callbacks) {
        if (cb) {
            cb();
        }
    }
}

void ManagedListenerImpl::do_accept() {
    if (!acceptor_) {
        return;
    }
    acceptor_->async_accept(
        [self = shared_from_this()](beast::error_code ec, ConcreteTcpSocket socket) {
            if (ec) {
                if (ec != asio::error::operation_aborted) {
                    self->do_accept();
                }
                return;
            }
            // §9.2 connection ceiling: an excess connection is closed
            // without service.
            const std::uint64_t ceiling = self->options_.config.limits.connections;
            if (ceiling != 0 && self->connections_ >= ceiling) {
                beast::error_code ignored;
                socket.close(ignored);
                self->do_accept();
                return;
            }
            // Erasing a non-tail session leaves holes: size()+1 can
            // overwrite a live connection and lose its shutdown owner.
            if (self->next_session_id_ == 0) {
                beast::error_code ignored;
                socket.close(ignored);
                self->do_accept();
                return;
            }
            const std::uint64_t session_id = self->next_session_id_++;
            ++self->connections_;
            std::shared_ptr<ListenerSession> session =
                std::make_shared<ListenerSession>(self, std::move(socket));
            self->sessions_.emplace(session_id, session);
            session->start();
            self->do_accept();
        });
}

void ManagedListenerImpl::stop_accepting() {
    asio::post(mailbox_->ioc, [weak = weak_from_this()] {
        if (std::shared_ptr<ManagedListenerImpl> self = weak.lock()) {
            self->acceptor_.reset();
        }
    });
}

void ManagedListenerImpl::request_stop() { request_stop(std::function<void()>()); }

void ManagedListenerImpl::request_stop(std::function<void()> on_io_stopped) {
    bool invoke_now = false;
    bool should_post = false;
    {
        std::lock_guard<std::mutex> lock(stop_callback_mutex_);
        if (io_stopped_ || !io_running_.load(std::memory_order_acquire)) {
            invoke_now = static_cast<bool>(on_io_stopped);
        } else {
            if (on_io_stopped) {
                stop_callbacks_.push_back(std::move(on_io_stopped));
            }
            should_post = !stop_posted_;
            stop_posted_ = true;
        }
    }
    stop_requested_.store(true, std::memory_order_release);
    // Fail closed at the mailbox: late events drop instead of accumulating.
    mailbox_->close();
    if (invoke_now) {
        on_io_stopped();
        return;
    }
    if (should_post) {
        // Wake the io thread; it closes the acceptor + every session, and run()
        // drains naturally. The post goes through the mailbox, which outlives
        // this ManagedListenerImpl (the pool's sink holds it), so the wake is always safe.
        asio::post(mailbox_->ioc, [weak = weak_from_this()] {
            if (std::shared_ptr<ManagedListenerImpl> self = weak.lock()) {
                self->stop_from_io();
            }
        });
    }
}

void ManagedListenerImpl::stop_from_io() {
    acceptor_.reset(); // cancels the pending async_accept
    for (auto& [pool_key, pq] : pool_queues_) {
        (void)pool_key;
        if (pq.timer) {
            pq.timer->cancel();
            pq.timer.reset();
        }
        pq.entries.clear();
        pq.queued_bytes = 0;
    }
    pool_queues_.clear();
    std::vector<Command>().swap(command_pool_);
    const std::vector<std::uint64_t> session_ids = [this] {
        std::vector<std::uint64_t> ids;
        ids.reserve(sessions_.size());
        for (const auto& entry : sessions_) {
            ids.push_back(entry.first);
        }
        return ids;
    }();
    std::vector<std::shared_ptr<WebSocketSession>> active_websockets;
    active_websockets.reserve(websockets_.size());
    for (const auto& entry : websockets_) {
        if (entry.second) {
            active_websockets.push_back(entry.second);
        }
    }
    for (const std::uint64_t id : session_ids) {
        auto it = sessions_.find(id);
        if (it != sessions_.end() && it->second->websocket_.expired()) {
            it->second->close();
        }
    }
    for (const auto& ws : active_websockets) {
        ws->shutdown();
    }
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(stop_callback_mutex_);
        io_stopped_ = true;
        callbacks.swap(stop_callbacks_);
    }
    for (auto& cb : callbacks) {
        if (cb) {
            cb();
        }
    }
}

bool ManagedListenerImpl::wait(std::string* error) {
    request_stop(); // wait() implies the stop request (idempotent)
    std::call_once(wait_once_, [this] {
        if (io_thread_.joinable()) {
            io_thread_.join();
        }
    });
    if (error != nullptr) {
        *error = "listener stopped";
    }
    return true;
}

void ManagedListenerImpl::drop_session(const std::shared_ptr<ListenerSession>& session) {
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if (it->second == session) {
            sessions_.erase(it);
            if (connections_ > 0) {
                --connections_;
            }
            return;
        }
    }
}

void ManagedListenerImpl::dispatch_request(const std::shared_ptr<GenerationPool>& pool,
                                           GenerationPool::DispatchLease lease,
                                           const std::shared_ptr<ListenerSession>& session,
                                           http::request<http::string_body> request,
                                           Command begin_command, bool upgrade) {
    const std::shared_ptr<WorkerExecutor> executor = lease.executor();
    std::uint64_t& next = next_request_id_[executor->id()];
    const std::uint64_t request_id = ++next;
    session->current_executor_ = executor;
    session->current_request_id_ = request_id;
    session->current_pool_ = pool;
    begin_request(pool, std::move(lease), request_id, session, std::move(request),
                  std::move(begin_command), upgrade);
    session->start_disconnect_probe();
}

void ManagedListenerImpl::enqueue_or_reject(const std::shared_ptr<GenerationPool>& pool,
                                            const std::shared_ptr<ListenerSession>& session,
                                            http::request<http::string_body> request,
                                            Command begin_command, bool upgrade) {
    const std::uint64_t max_q = pool->max_queued_requests();
    if (max_q == 0) {
        release_command(std::move(begin_command));
        session->current_pool_.reset();
        record_pool_rejection(options_.metrics, options_.log, std::string(pool->application_id()),
                              std::string(pool->tenant_id()),
                              std::string(pool->generation_digest()), "queue_disabled",
                              LogLane::kApp);
        const bool cold = pool->ready_workers() == 0;
        session->send_simple(cold ? http::status::service_unavailable
                                  : http::status::too_many_requests,
                             cold ? "worker unavailable" : "worker at capacity",
                             cold ? false : request.keep_alive(), request.version());
        return;
    }
    const std::size_t req_bytes = estimate_request_bytes(request);
    const std::uint64_t max_hdr_bytes = pool->queue_header_bytes();
    PoolQueue& pq = pool_queues_[pool.get()];
    if (pq.entries.size() >= max_q ||
        (max_hdr_bytes != 0 && pq.queued_bytes + req_bytes > max_hdr_bytes)) {
        release_command(std::move(begin_command));
        session->current_pool_.reset();
        record_pool_rejection(options_.metrics, options_.log, std::string(pool->application_id()),
                              std::string(pool->tenant_id()),
                              std::string(pool->generation_digest()), "queue_full", LogLane::kApp);
        if (pq.entries.empty()) {
            pool_queues_.erase(pool.get());
        }
        session->send_simple(http::status::too_many_requests, "request queue full",
                             request.keep_alive(), request.version());
        return;
    }
    const std::uint64_t q_timeout_ms = pool->queue_timeout_ms();
    QueuedRequest entry;
    entry.session = session;
    entry.pool = pool;
    entry.request = std::move(request);
    entry.begin_command = std::move(begin_command);
    entry.upgrade = upgrade;
    entry.bytes = req_bytes;
    if (q_timeout_ms != 0) {
        entry.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(q_timeout_ms);
    }
    pq.queue_timeout_ms = q_timeout_ms;
    pq.entries.push_back(std::move(entry));
    pq.queued_bytes += req_bytes;
    arm_queue_timer(pool.get());
}

void ManagedListenerImpl::pump_pool_queue(const GenerationPool* pool_key) {
    if (pool_key == nullptr) {
        return;
    }
    const auto q_it = pool_queues_.find(pool_key);
    if (q_it == pool_queues_.end()) {
        return;
    }
    PoolQueue& pq = q_it->second;
    const auto now = std::chrono::steady_clock::now();
    while (!pq.entries.empty()) {
        QueuedRequest& front = pq.entries.front();
        if (front.deadline && now >= *front.deadline) {
            expire_front_queued(pq);
            continue;
        }
        std::shared_ptr<GenerationPool> pool = front.pool;
        bool at_max_inflight = false;
        GenerationPool::DispatchLease lease =
            pool ? pool->acquire_worker(&at_max_inflight) : GenerationPool::DispatchLease{};
        if (!lease && !at_max_inflight) {
            if (pool && pool->state() == GenerationPool::State::kActive &&
                (pool->scale_out_in_flight() ||
                 (pool->is_elastic() &&
                  pool->request_scale_out() == GenerationPool::ScaleOutResult::kSpawnInFlight))) {
                break;
            }
            QueuedRequest unavailable = std::move(front);
            pq.entries.pop_front();
            pq.queued_bytes -= unavailable.bytes;
            if (unavailable.session && !unavailable.session->closed()) {
                unavailable.session->current_pool_.reset();
                unavailable.session->send_simple(http::status::service_unavailable,
                                                 "worker unavailable", false,
                                                 unavailable.request.version());
            }
            continue;
        }
        if (!lease || at_max_inflight) {
            lease.release();
            if (pool && pool->is_elastic() && !pool->scale_out_in_flight() &&
                pool->ready_workers() < pool->max_workers()) {
                (void)pool->request_scale_out();
            }
            break;
        }
        QueuedRequest entry = std::move(front);
        pq.entries.pop_front();
        pq.queued_bytes -= entry.bytes;
        if (!entry.session || entry.session->closed()) {
            release_command(std::move(entry.begin_command));
            continue;
        }
        dispatch_request(entry.pool, std::move(lease), entry.session, std::move(entry.request),
                         std::move(entry.begin_command), entry.upgrade);
    }
    arm_queue_timer(pool_key);
}

void ManagedListenerImpl::fail_pool_queue_unavailable(const GenerationPool* pool_key) {
    if (pool_key == nullptr) {
        return;
    }
    const auto q_it = pool_queues_.find(pool_key);
    if (q_it == pool_queues_.end()) {
        return;
    }
    PoolQueue& pq = q_it->second;
    while (!pq.entries.empty()) {
        std::shared_ptr<GenerationPool> pool = pq.entries.front().pool;
        if (pool && (pool->pick_worker() != nullptr || pool->scale_out_in_flight())) {
            pump_pool_queue(pool_key);
            return;
        }
        QueuedRequest unavailable = std::move(pq.entries.front());
        pq.entries.pop_front();
        pq.queued_bytes -= unavailable.bytes;
        if (unavailable.session && !unavailable.session->closed()) {
            unavailable.session->current_pool_.reset();
            unavailable.session->send_simple(http::status::service_unavailable,
                                             "worker unavailable", false,
                                             unavailable.request.version());
        }
    }
    arm_queue_timer(pool_key);
}

void ManagedListenerImpl::wire_pool(const std::shared_ptr<GenerationPool>& pool) {
    if (!pool) {
        return;
    }
    pool->set_shared_event_batch_sink(
        [mailbox = mailbox_](const std::shared_ptr<WorkerExecutor>& executor,
                             std::vector<WorkerEvent>& events) {
            mailbox->post_batch(executor, events);
        });
    std::weak_ptr<GenerationPool> weak_pool = pool;
    pool->set_scale_callbacks(
        [weak = weak_from_this(), mailbox = mailbox_, weak_pool] {
            mailbox->post_task([weak, weak_pool] {
                if (const auto self = weak.lock()) {
                    if (const auto target = weak_pool.lock()) {
                        self->pump_pool_queue(target.get());
                    }
                }
            });
        },
        [weak = weak_from_this(), mailbox = mailbox_, weak_pool](const std::string&) {
            mailbox->post_task([weak, weak_pool] {
                if (const auto self = weak.lock()) {
                    if (const auto target = weak_pool.lock()) {
                        self->fail_pool_queue_unavailable(target.get());
                    }
                }
            });
        });
}

void ManagedListenerImpl::arm_queue_timer(const GenerationPool* pool_key) {
    const auto q_it = pool_queues_.find(pool_key);
    if (q_it == pool_queues_.end()) {
        return;
    }
    PoolQueue& pq = q_it->second;
    if (pq.entries.empty()) {
        if (pq.timer) {
            pq.timer->cancel();
            pq.timer.reset();
        }
        pool_queues_.erase(q_it);
        return;
    }
    if (pq.queue_timeout_ms == 0 || !pq.entries.front().deadline) {
        if (pq.timer) {
            pq.timer->cancel();
            pq.timer.reset();
        }
        return;
    }
    if (!pq.timer) {
        pq.timer.emplace(mailbox_->ioc);
    }
    pq.timer->expires_at(*pq.entries.front().deadline);
    pq.timer->async_wait([weak = weak_from_this(), pool_key](const beast::error_code ec) {
        if (const std::shared_ptr<ManagedListenerImpl> self = weak.lock()) {
            self->on_queue_timer(pool_key, ec);
        }
    });
}

void ManagedListenerImpl::expire_front_queued(PoolQueue& pq) {
    QueuedRequest expired = std::move(pq.entries.front());
    pq.entries.pop_front();
    pq.queued_bytes -= expired.bytes;
    if (expired.pool) {
        record_pool_rejection(
            options_.metrics, options_.log, std::string(expired.pool->application_id()),
            std::string(expired.pool->tenant_id()), std::string(expired.pool->generation_digest()),
            "queue_timeout", LogLane::kApp);
    }
    if (expired.session && !expired.session->closed()) {
        expired.session->current_pool_.reset();
        expired.session->send_simple(http::status::gateway_timeout, "queued request timeout",
                                     expired.request.keep_alive(), expired.request.version());
    }
}

void ManagedListenerImpl::on_queue_timer(const GenerationPool* pool_key,
                                         const beast::error_code ec) {
    if (ec == asio::error::operation_aborted || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    const auto q_it = pool_queues_.find(pool_key);
    if (q_it == pool_queues_.end()) {
        return;
    }
    PoolQueue& pq = q_it->second;
    const auto now = std::chrono::steady_clock::now();
    while (!pq.entries.empty() && pq.entries.front().deadline &&
           now >= *pq.entries.front().deadline) {
        expire_front_queued(pq);
    }
    arm_queue_timer(pool_key);
}

void ManagedListenerImpl::cancel_queued_for_session(
    const GenerationPool* pool_key, const std::shared_ptr<ListenerSession>& session) {
    const auto q_it = pool_queues_.find(pool_key);
    if (q_it == pool_queues_.end()) {
        return;
    }
    PoolQueue& pq = q_it->second;
    for (auto it = pq.entries.begin(); it != pq.entries.end(); ++it) {
        if (it->session == session) {
            pq.queued_bytes -= it->bytes;
            pq.entries.erase(it);
            arm_queue_timer(pool_key);
            return;
        }
    }
}

void ManagedListenerImpl::begin_request(const std::shared_ptr<GenerationPool>& pool,
                                        GenerationPool::DispatchLease lease,
                                        std::uint64_t request_id,
                                        const std::shared_ptr<ListenerSession>& session,
                                        http::request<http::string_body> request,
                                        Command begin_command, bool upgrade) {
    const std::shared_ptr<WorkerExecutor> executor = lease.executor();
    if (!executor) {
        release_command(std::move(begin_command));
        session->current_request_id_.reset();
        session->current_executor_.reset();
        session->current_pool_.reset();
        session->send_simple(http::status::service_unavailable, "worker unavailable", false,
                             request.version());
        return;
    }
    PendingRequest pending;
    pending.pool = pool;
    if (upgrade && !(executor->effective_channel_caps() & WORKERLET_PROTOCOL_CAP_UPGRADE)) {
        release_command(std::move(begin_command));
        session->current_request_id_.reset();
        session->current_executor_.reset();
        session->current_pool_.reset();
        session->send_simple(http::status::service_unavailable, "worker does not support WebSocket",
                             false, request.version());
        return;
    }
    if (upgrade) {
        pending.lease = std::make_shared<ChannelLease>(channel_ledger_, true);
        if (!pending.lease->valid()) {
            release_command(std::move(begin_command));
            session->current_request_id_.reset();
            session->current_executor_.reset();
            session->current_pool_.reset();
            session->send_simple(http::status::too_many_requests, "channel capacity exhausted",
                                 false, request.version());
            return;
        }
        pending.upgrade_key = std::string(request[http::field::sec_websocket_key]);
        for (const auto& field : request.base())
            if (field.name() == http::field::sec_websocket_protocol) {
                if (!pending.upgrade_protocols.empty())
                    pending.upgrade_protocols += ",";
                pending.upgrade_protocols += std::string(field.value());
            }
    } else {
        if (!channel_ledger_.try_reserve_http()) {
            release_command(std::move(begin_command));
            session->current_request_id_.reset();
            session->current_executor_.reset();
            session->current_pool_.reset();
            session->send_simple(http::status::too_many_requests, "channel capacity exhausted",
                                 false, request.version());
            return;
        }
        pending.http_lease = InlineHttpLease(&channel_ledger_);
    }
    pending.executor = executor;
    pending.session = session;
    pending.head_only = request.method() == http::verb::head;
    pending.keep_alive = request.keep_alive();
    pending.version = request.version();
    pending.request_body = std::move(request.body());
    const bool has_body = !pending.request_body.empty();

    begin_command.type = CommandType::kBeginRequest;
    begin_command.request_id = request_id;
    const auto method_sv = request.method_string();
    begin_command.method.assign(method_sv.data(), method_sv.size());
    begin_command.upgrade_request = upgrade;
    begin_command.channel_max_message = executor->channel_limits().max_message_bytes;
    if (upgrade)
        begin_command.headers.append("upgrade", "websocket");
    const bool send_fused_end = upgrade || (bodyless_enabled_ && !has_body);
    begin_command.end_request = send_fused_end;
    const std::uint64_t exec_id = executor->id();
    if (!lease.submit_begin(std::move(begin_command))) {
        session->current_request_id_.reset();
        session->current_executor_.reset();
        session->current_pool_.reset();
        session->send_simple(http::status::service_unavailable, "worker exited", false,
                             pending.version);
        return;
    }
    pending.request_ended = send_fused_end && !has_body;
    requests_[{exec_id, request_id}] = std::move(pending);
}

void ManagedListenerImpl::handle_worker_event(const std::shared_ptr<WorkerExecutor>& executor,
                                              WorkerEvent& event) {
    if (!executor) {
        return;
    }
    const std::uint64_t exec_id = executor->id();
    if (event.type == WorkerEvent::Type::kChannelData ||
        event.type == WorkerEvent::Type::kChannelCredit ||
        event.type == WorkerEvent::Type::kChannelClose ||
        event.type == WorkerEvent::Type::kChannelCancel ||
        event.type == WorkerEvent::Type::kChannelAck) {
        auto found = websockets_.find({exec_id, event.channel_id});
        if (found != websockets_.end()) {
            auto connection = found->second;
            connection->on_event(std::move(event));
        } else if (event.channel_id != 0 && (event.type == WorkerEvent::Type::kChannelCancel ||
                                             (event.type == WorkerEvent::Type::kChannelClose &&
                                              (event.close_kind == 2 || event.close_kind == 3)))) {
            Command ack;
            ack.type = CommandType::kChannelConfirm;
            ack.channel_id = event.channel_id;
            ack.channel_flags = (event.type == WorkerEvent::Type::kChannelCancel) ? 1U : 2U;
            executor->try_submit_channel(std::move(ack));
        }
        return;
    }
    switch (event.type) {
    case WorkerEvent::Type::kChannelDial:
    case WorkerEvent::Type::kChannelReady:
        return; // owned by the executor's dialer
    case WorkerEvent::Type::kChannelData:
    case WorkerEvent::Type::kChannelCredit:
    case WorkerEvent::Type::kChannelClose:
    case WorkerEvent::Type::kChannelCancel:
    case WorkerEvent::Type::kChannelAck:
        return;
    case WorkerEvent::Type::kRequestCredit: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        it->second.request_credit += event.credit;
        advance_request_body(executor, event.request_id);
        return;
    }
    case WorkerEvent::Type::kResponseHead: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        if (event.upgrade) {
            std::string handshake;
            const bool sanitized_ok = sanitize_response_headers(&event.headers);
            const auto upgrade_pairs = sanitized_ok
                                           ? event.headers.to_pairs()
                                           : std::vector<std::pair<std::string, std::string>>{};
            if (pending.upgrade_key.empty() || !pending.lease || !pending.session ||
                pending.session->closed() || !sanitized_ok ||
                !websocket_handshake(pending.upgrade_key, pending.upgrade_protocols, upgrade_pairs,
                                     &handshake)) {
                Command cancel;
                cancel.type = CommandType::kChannelCancel;
                cancel.channel_id = event.channel_id;
                cancel.channel_flags = WORKERLET_CANCEL_REASON_PROTOCOL_VIOLATION;
                executor->submit(std::move(cancel));
                reject_response_head(executor, event.request_id, "invalid WebSocket response");
                return;
            }
            auto session = pending.session;
            auto lease = pending.lease;
            const std::shared_ptr<GenerationPool> pool = pending.pool;
            lease->commit_upgrade();
            session->stream_.expires_never();
            auto ws_net = std::make_shared<WebSocketSession::Network>();
            ws_net->executor = session->stream_.get_executor();
            ws_net->read = [&stream = session->stream_](asio::mutable_buffer buffer,
                                                        WebSocketSession::Completion done) {
                stream.async_read_some(buffer, std::move(done));
            };
            ws_net->write = [&stream = session->stream_](asio::const_buffer buffer,
                                                         WebSocketSession::Completion done) {
                asio::async_write(stream, buffer, std::move(done));
            };
            ws_net->close = [&stream = session->stream_] {
                beast::error_code error;
                stream.socket().cancel(error);
                stream.close();
            };
            auto connection = std::make_shared<WebSocketSession>(
                std::move(ws_net), session, std::move(lease), event.channel_id,
                executor->channel_limits(), options_.config.limits.stream_idle_timeout_ms,
                [executor](Command command) {
                    return executor->try_submit_channel(std::move(command));
                },
                [weak = weak_from_this(), exec_id, id = event.channel_id, session] {
                    if (auto alive = weak.lock()) {
                        alive->websockets_.erase({exec_id, id});
                        session->close();
                        alive->write_channel_metrics_line();
                    }
                },
                channel_budget_);
            session->websocket_ = connection;
            session->current_request_id_.reset();
            session->current_executor_.reset();
            std::vector<uint8_t> leftovers(session->buffer_.size());
            asio::buffer_copy(asio::buffer(leftovers), session->buffer_.data());
            session->buffer_.consume(leftovers.size());
            websockets_.emplace(std::make_pair(exec_id, event.channel_id), connection);
            requests_.erase(it);
            executor->retire_terminal_request(event.request_id);
            pump_pool_queue(pool.get());
            connection->start(std::move(handshake), std::move(leftovers));
            write_channel_metrics_line();
            return;
        }
        if (pending.lease)
            pending.lease->reject_upgrade();
        if (event.status < 200 || event.status > 599) {
            reject_response_head(executor, event.request_id, "invalid worker response status");
            return;
        }
        // Listener-level CORS is authoritative when configured: the App
        // cannot write its own Access-Control-Allow-Origin (that would
        // bypass the Host allow-list) or Access-Control-Allow-Credentials
        // (the Host emits it if and only if allowCredentials is true for an
        // exact allowed origin, and always strips App-owned credentials).
        // Vary is merged token-wise so `Vary: Accept-Encoding` cannot
        // suppress the required `Vary: Origin`.
        if (pending.session && pending.session->cors_) {
            auto cors_pairs = event.headers.to_pairs();
            pending.session->cors_->filter_headers(&cors_pairs);
            event.headers.from_pairs(cors_pairs);
        }
        if (!sanitize_response_headers(&event.headers)) {
            reject_response_head(executor, event.request_id, "invalid worker response headers");
            return;
        }
        bool is_sse = false;
        for (std::size_t i = 0; i < event.headers.size(); ++i) {
            if (ascii_iequals(event.headers.name_at(i), "content-type")) {
                is_sse = is_event_stream_content_type(event.headers.value_at(i));
                break;
            }
        }
        if (is_sse && !acquire_streaming_permit(exec_id, pending)) {
            reject_response_head(executor, event.request_id, "streaming capacity exhausted");
            return;
        }
        if (is_bodyless_status(event.status)) {
            pending.head_only = true;
        }
        if (event.fixed_body) {
            std::shared_ptr<FixedResponseState> fixed;
            if (pending.session && pending.session->fixed_response_scratch_ &&
                pending.session->fixed_response_scratch_.use_count() == 1 &&
                pending.session->fixed_response_scratch_->wire.capacity() <=
                    kMaxCachedFixedWireCapacity) {
                fixed = pending.session->fixed_response_scratch_;
            } else {
                fixed = std::make_shared<FixedResponseState>();
            }
            if (!build_fixed_response_head(pending.version, event.status, pending.keep_alive,
                                           event.fixed_body_size, event.headers, fixed.get())) {
                reject_response_head(executor, event.request_id,
                                     "fixed response Content-Length mismatch");
                return;
            }
            if (pending.session) {
                if (fixed->wire.capacity() <= kMaxCachedFixedWireCapacity) {
                    pending.session->fixed_response_scratch_ = fixed;
                } else if (pending.session->fixed_response_scratch_ == fixed) {
                    pending.session->fixed_response_scratch_.reset();
                }
            }
            pending.fixed = std::move(fixed);
            pending.fixed_body_expected = event.fixed_body_size;
            pending.fixed_body_received = 0;
            return;
        }
        std::shared_ptr<StreamResponseState> stream;
        if (pending.session && pending.session->stream_response_scratch_ &&
            pending.session->stream_response_scratch_.use_count() == 1 &&
            pending.session->stream_response_scratch_->head_wire.capacity() <=
                kMaxCachedFixedWireCapacity &&
            pending.session->stream_response_scratch_->outgoing.capacity() <=
                kMaxCachedFixedWireCapacity) {
            stream = pending.session->stream_response_scratch_;
        } else {
            stream = std::make_shared<StreamResponseState>();
        }
        bool cl_known = false;
        std::size_t cl_remaining = 0;
        if (!build_stream_response_head(pending.version, event.status, pending.head_only,
                                        &pending.keep_alive, event.headers, stream.get(), &cl_known,
                                        &cl_remaining)) {
            reject_response_head(executor, event.request_id, "invalid worker Content-Length");
            return;
        }
        if (pending.session) {
            if (stream->head_wire.capacity() <= kMaxCachedFixedWireCapacity) {
                pending.session->stream_response_scratch_ = stream;
            } else if (pending.session->stream_response_scratch_ == stream) {
                pending.session->stream_response_scratch_.reset();
            }
        }
        pending.cl_known = cl_known;
        pending.cl_remaining = cl_remaining;
        pending.stream = std::move(stream);
        if (!pending.cl_known && !pending.head_only) {
            pending.head_deferred = true;
            deferred_heads_.emplace_back(executor, event.request_id);
        } else {
            start_streaming_head_write(executor, event.request_id, pending);
        }
        return;
    }
    case WorkerEvent::Type::kResponseBody: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        if (pending.holds_streaming_permit && !pending.end_seen) {
            arm_stream_idle_timer(executor, event.request_id, pending);
        }
        if (pending.fixed) {
            if (pending.fixed_body_received > pending.fixed_body_expected ||
                event.body.size() > pending.fixed_body_expected - pending.fixed_body_received) {
                fail_request(executor, event.request_id, pending.session);
                return;
            }
            pending.fixed_body_received += event.body.size();
            if (!pending.head_only && !event.body.empty()) {
                if (pending.fixed->body.empty()) {
                    pending.fixed->body = std::move(event.body);
                } else {
                    pending.fixed->body.insert(pending.fixed->body.end(), event.body.begin(),
                                               event.body.end());
                }
            }
            return;
        }
        // Response credit (spec §8.1): return credit as soon as the frame
        // is received, not after the client write completes, while the
        // per-request write queue stays shallow — one fewer host
        // round-trip per frame. Beyond the window credit falls back to
        // write-completion, so a slow client cannot make the host buffer
        // unboundedly.
        const bool credit_returned_early = pending.body_queue_bytes < kEarlyCreditWindow;
        if (credit_returned_early) {
            pending.pending_response_credit += static_cast<std::uint32_t>(event.body.size());
            if (!pending.end_seen && !pending.credit_flush_deferred &&
                (credit_grant_threshold_ == 0 ||
                 pending.pending_response_credit >= credit_grant_threshold_)) {
                pending.credit_flush_deferred = true;
                deferred_credits_.emplace_back(executor, event.request_id);
            }
        }
        if (pending.head_only) {
            // HEAD consumes the worker body without exposing it.
            return;
        }
        if (pending.writing || pending.head_deferred) {
            pending.body_queue_bytes += event.body.size();
            pending.body_queue.push_back(
                PendingRequest::QueuedBody{std::move(event.body), credit_returned_early});
            return;
        }
        write_body_block(executor, event.request_id, std::move(event.body), credit_returned_early);
        return;
    }
    case WorkerEvent::Type::kResponseEnd: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        pending.end_seen = true;
        if (pending.idle_timer) {
            pending.idle_timer->cancel();
            pending.idle_timer.reset();
        }
        // The Runtime already erased this request with RESPONSE_END, so any
        // accumulated credit is moot; clear it without waking the executor.
        pending.pending_response_credit = 0;
        pending_retire_ids_.push_back(event.request_id);
        PendingRequest* active_pending = &pending;
        if (!pool_queues_.empty()) {
            const std::shared_ptr<GenerationPool> pool = pending.pool;
            flush_pending_retires(executor);
            pump_pool_queue(pool.get());
            auto still_it = requests_.find({exec_id, event.request_id});
            if (still_it == requests_.end()) {
                return;
            }
            active_pending = &still_it->second;
        }
        if (active_pending->fixed) {
            if (active_pending->fixed_body_received != active_pending->fixed_body_expected) {
                fail_request(executor, event.request_id, active_pending->session);
                return;
            }
            write_fixed_response(executor, event.request_id);
            return;
        }
        if (active_pending->head_deferred) {
            return;
        }
        if (active_pending->head_only) {
            if (!active_pending->writing) {
                finalize_request(executor, event.request_id, active_pending->session);
            }
            return;
        }
        if (!active_pending->writing) {
            write_end_block(executor, event.request_id);
        }
        return;
    }
    case WorkerEvent::Type::kLog:
        if (options_.log != nullptr) {
            const WorkerLogExtra* log_extra = event.log_extra.get();
            LogFields fields;
            fields.level = (log_extra && log_extra->binding_log) ? log_extra->log_level : "info";
            fields.event = log_events::kAppLog;
            if (log_extra != nullptr) {
                fields.app = log_extra->application_id;
                fields.generation = log_extra->generation_digest;
                fields.binding = log_extra->binding_id;
                fields.fields = log_extra->log_fields_json;
            }
            if (event.request_id != 0) {
                fields.request_id = std::to_string(event.request_id);
            }
            fields.message = event.text;
            options_.log->log(LogLane::kApp, std::move(fields));
        } else {
            write_stderr(event.text);
        }
        return;
    case WorkerEvent::Type::kError: {
        write_stderr(std::string("workerlet: worker error: ") + event.text + " (request " +
                     std::to_string(event.request_id) + ")");
        if (event.request_id == 0) {
            return;
        }
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        const std::shared_ptr<ListenerSession> session = pending.session;
        const bool head_sent = pending.head_sent;
        const bool writing = pending.writing;
        const bool keep_alive = pending.keep_alive;
        const unsigned version = pending.version;
        retire_worker_terminated_request(executor, event.request_id);
        if (head_sent || writing) {
            if (session && !session->closed()) {
                session->close();
            }
        } else if (session && !session->closed()) {
            if (event.status == 503) {
                session->send_simple(http::status::service_unavailable,
                                     "worker execution terminated", keep_alive, version);
            } else {
                session->send_simple(http::status::internal_server_error, "worker request error",
                                     keep_alive, version);
            }
        }
        return;
    }
    case WorkerEvent::Type::kRequestTimeout: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        const std::shared_ptr<ListenerSession> session = pending.session;
        const bool head_sent = pending.head_sent;
        const bool writing = pending.writing;
        const bool keep_alive = pending.keep_alive;
        const unsigned version = pending.version;
        retire_worker_terminated_request(executor, event.request_id);
        // Once any response byte reached the wire, only a connection close
        // is legal (a fresh response would corrupt the stream).
        if (head_sent || writing) {
            if (session && !session->closed()) {
                session->close();
            }
        } else if (session && !session->closed()) {
            session->send_simple(http::status::gateway_timeout, "worker request timeout",
                                 keep_alive, version);
        }
        return;
    }
    case WorkerEvent::Type::kRequestFailure: {
        auto it = requests_.find({exec_id, event.request_id});
        if (it == requests_.end()) {
            return;
        }
        PendingRequest& pending = it->second;
        const std::shared_ptr<ListenerSession> session = pending.session;
        const bool head_sent = pending.head_sent;
        const bool writing = pending.writing;
        const bool keep_alive = pending.keep_alive;
        const unsigned version = pending.version;
        retire_worker_terminated_request(executor, event.request_id);
        if (head_sent || writing) {
            if (session && !session->closed()) {
                session->close();
            }
        } else if (session && !session->closed()) {
            session->send_simple(http::status::service_unavailable, "worker request failed",
                                 keep_alive, version);
        }
        return;
    }
    case WorkerEvent::Type::kExit: {
        std::vector<std::shared_ptr<WebSocketSession>> abandoned;
        for (auto& item : websockets_)
            if (item.first.first == exec_id)
                abandoned.push_back(item.second);
        for (auto& connection : abandoned)
            connection->abort(false);
        // A worker died: every request pinned to this executor is gone with
        // it (the executor emits no per-request failure for an exit). The
        // pool handles the replacement — the listener only fails the
        // requests, and keeps accepting: a replacement worker serves the
        // next request.
        const std::vector<std::pair<std::uint64_t, std::uint64_t>> pinned = [this, exec_id] {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> ids;
            for (const auto& entry : requests_) {
                if (entry.first.first == exec_id) {
                    ids.push_back(entry.first);
                }
            }
            return ids;
        }();
        for (const auto& key : pinned) {
            auto it = requests_.find(key);
            if (it == requests_.end()) {
                continue;
            }
            PendingRequest& pending = it->second;
            const std::shared_ptr<ListenerSession> session = pending.session;
            const bool head_sent = pending.head_sent;
            const bool writing = pending.writing;
            const unsigned version = pending.version;
            cancel_request(executor, key.second);
            if (head_sent || writing) {
                if (session && !session->closed()) {
                    session->close();
                }
            } else if (session && !session->closed()) {
                session->send_simple(http::status::service_unavailable, "worker exited", false,
                                     version);
            }
        }
        next_request_id_.erase(exec_id);
        streaming_inflight_.erase(exec_id);
        return;
    }
    }
}

void ManagedListenerImpl::start_streaming_head_write(
    const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id,
    PendingRequest& pending) {
    pending.writing = true;
    pending.stream->head_written = true;
    arm_write_timer(request_id, pending);
    asio::async_write(
        pending.session->stream(), asio::buffer(pending.stream->head_wire),
        [self = shared_from_this(), stream = pending.stream, session = pending.session, executor,
         request_id](beast::error_code ec, std::size_t) {
            (void)stream;
            (void)session;
            auto it = self->requests_.find({executor->id(), request_id});
            if (it == self->requests_.end()) {
                return;
            }
            PendingRequest& pending = it->second;
            pending.writing = false;
            self->disarm_write_timer(pending);
            if (ec) {
                self->fail_request(executor, request_id, pending.session);
                return;
            }
            pending.head_sent = true;
            if (pending.holds_streaming_permit && !pending.end_seen) {
                self->arm_stream_idle_timer(executor, request_id, pending);
            }
            if (!pending.body_queue.empty()) {
                PendingRequest::QueuedBody queued = take_coalesced_response_body(
                    &pending.body_queue, &pending.body_queue_bytes, kResponseBodyWriteBatchLimit);
                self->write_body_block(executor, request_id, std::move(queued.bytes),
                                       queued.credit_returned_early);
            } else if (pending.end_seen) {
                if (pending.head_only) {
                    self->finalize_request(executor, request_id, pending.session);
                } else {
                    self->write_end_block(executor, request_id);
                }
            }
        });
}

void ManagedListenerImpl::flush_deferred_response_heads() {
    if (deferred_heads_.empty()) {
        return;
    }
    std::vector<std::pair<std::shared_ptr<WorkerExecutor>, std::uint64_t>> batch;
    batch.swap(deferred_heads_);
    for (const auto& [executor, request_id] : batch) {
        if (!executor) {
            continue;
        }
        auto it = requests_.find({executor->id(), request_id});
        if (it == requests_.end()) {
            continue;
        }
        PendingRequest& pending = it->second;
        if (!pending.head_deferred || !pending.stream) {
            continue;
        }
        pending.head_deferred = false;
        if (!pending.head_only && !pending.body_queue.empty()) {
            PendingRequest::QueuedBody queued = take_coalesced_response_body(
                &pending.body_queue, &pending.body_queue_bytes, kResponseBodyWriteBatchLimit);
            write_body_block(executor, request_id, std::move(queued.bytes),
                             queued.credit_returned_early);
        } else if (!pending.head_only && pending.end_seen) {
            write_end_block(executor, request_id);
        } else {
            start_streaming_head_write(executor, request_id, pending);
        }
    }
}

void ManagedListenerImpl::flush_deferred_response_credits() {
    if (deferred_credits_.empty()) {
        return;
    }
    std::vector<std::pair<std::shared_ptr<WorkerExecutor>, std::uint64_t>> batch;
    batch.swap(deferred_credits_);
    for (const auto& [executor, request_id] : batch) {
        if (!executor) {
            continue;
        }
        auto it = requests_.find({executor->id(), request_id});
        if (it == requests_.end()) {
            continue;
        }
        PendingRequest& pending = it->second;
        pending.credit_flush_deferred = false;
        if (!pending.end_seen && pending.pending_response_credit > 0) {
            flush_pending_credit(executor, request_id, pending, false);
        }
    }
}

void ManagedListenerImpl::advance_request_body(const std::shared_ptr<WorkerExecutor>& executor,
                                               std::uint64_t request_id) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    PendingRequest& pending = it->second;
    // One write per credit event: the worker replenishes request credit
    // only after consuming the previous chunk, so submitting several chunks
    // at once would race the worker's window and be rejected as an invalid
    // frame.
    if (pending.request_credit > 0 && pending.request_body_offset < pending.request_body.size()) {
        const std::size_t remaining = pending.request_body.size() - pending.request_body_offset;
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(pending.request_credit, remaining));
        Command command;
        command.type = CommandType::kWriteRequest;
        command.request_id = request_id;
        command.body.assign(pending.request_body.data() + pending.request_body_offset,
                            pending.request_body.data() + pending.request_body_offset + chunk);
        executor->submit(std::move(command));
        pending.request_credit -= chunk;
        pending.request_body_offset += chunk;
    }
    if (pending.request_body_offset == pending.request_body.size() && !pending.request_ended) {
        pending.request_ended = true;
        if (!pending.end_seen) {
            Command command;
            command.type = CommandType::kEndRequest;
            command.request_id = request_id;
            executor->submit(std::move(command));
        }
    }
}

void ManagedListenerImpl::write_body_block(const std::shared_ptr<WorkerExecutor>& executor,
                                           std::uint64_t request_id,
                                           std::vector<std::uint8_t> bytes,
                                           bool credit_returned_early) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    PendingRequest& pending = it->second;
    if (pending.cl_known) {
        if (bytes.size() > pending.cl_remaining) {
            // The worker produced more body than its declared
            // Content-Length: fail the connection closed.
            fail_request(executor, request_id, pending.session);
            return;
        }
        pending.cl_remaining -= bytes.size();
    }
    const bool final_block = pending.end_seen && pending.body_queue.empty();
    if (final_block && pending.cl_known && pending.cl_remaining > 0) {
        // The worker ended the response short of its declared Content-Length.
        fail_request(executor, request_id, pending.session);
        return;
    }
    const std::size_t payload_size = bytes.size();
    StreamResponseState* stream_state = pending.stream.get();
    stream_state->outgoing = std::move(bytes);
    pending.outgoing_credit_returned_early = credit_returned_early;

    SmallConstBuffers bufs;
    if (!stream_state->head_written) {
        bufs.push(asio::buffer(stream_state->head_wire));
    }
    if (!stream_state->outgoing.empty()) {
        if (stream_state->chunked) {
            stream_state->chunk_hdr_len =
                format_chunk_header(stream_state->outgoing.size(), stream_state->chunk_hdr);
            bufs.push(asio::buffer(stream_state->chunk_hdr, stream_state->chunk_hdr_len));
        }
        bufs.push(asio::buffer(stream_state->outgoing));
        if (stream_state->chunked) {
            static constexpr char kChunkTermFinal[] = "\r\n0\r\n\r\n";
            static constexpr char kChunkTerm[] = "\r\n";
            if (final_block) {
                bufs.push(asio::buffer(kChunkTermFinal, 7));
            } else {
                bufs.push(asio::buffer(kChunkTerm, 2));
            }
        }
    } else if (final_block && stream_state->chunked) {
        static constexpr char kChunkEmptyFinal[] = "0\r\n\r\n";
        bufs.push(asio::buffer(kChunkEmptyFinal, 5));
    }

    stream_state->head_written = true;
    if (final_block) {
        stream_state->end_written = true;
    }

    if (bufs.count == 0) {
        release_stream_outgoing(stream_state);
        if (final_block) {
            finalize_request(executor, request_id, pending.session);
            return;
        }
        pending.outgoing_credit_returned_early = false;
        if (!pending.body_queue.empty()) {
            PendingRequest::QueuedBody queued = take_coalesced_response_body(
                &pending.body_queue, &pending.body_queue_bytes, kResponseBodyWriteBatchLimit);
            write_body_block(executor, request_id, std::move(queued.bytes),
                             queued.credit_returned_early);
        } else if (pending.end_seen) {
            write_end_block(executor, request_id);
        }
        return;
    }

    pending.writing = true;
    arm_write_timer(request_id, pending);
    asio::async_write(
        pending.session->stream(), bufs,
        [self = shared_from_this(), stream = pending.stream, session = pending.session, executor,
         request_id, bytes = payload_size, final_block](beast::error_code ec, std::size_t) {
            (void)session;
            if (stream->outgoing.capacity() > 0 &&
                stream->outgoing.capacity() <= kMaxCachedFixedWireCapacity) {
                std::vector<std::uint8_t> recycled;
                recycled.swap(stream->outgoing);
                executor->recycle_body_buffer(std::move(recycled));
            } else {
                release_stream_outgoing(stream.get());
            }
            auto it = self->requests_.find({executor->id(), request_id});
            if (it == self->requests_.end()) {
                return;
            }
            PendingRequest& pending = it->second;
            pending.writing = false;
            self->disarm_write_timer(pending);
            if (ec) {
                self->fail_request(executor, request_id, pending.session);
                return;
            }
            pending.head_sent = true;
            if (final_block) {
                self->finalize_request(executor, request_id, pending.session);
                return;
            }
            if (pending.holds_streaming_permit && !pending.end_seen) {
                self->arm_stream_idle_timer(executor, request_id, pending);
            }
            // Credit is returned only after the client write succeeded, for
            // exactly the bytes that were written (early-credited blocks
            // were reimbursed at receive time and must not be doubled).
            // Once the response ended, the Runtime erased the request and
            // the credit is moot; submitting the frame would only be
            // rejected, so it is skipped.
            if (!pending.end_seen && !pending.outgoing_credit_returned_early) {
                pending.pending_response_credit += static_cast<std::uint32_t>(bytes);
                const bool force_credit = pending.body_queue.empty();
                self->flush_pending_credit(executor, request_id, pending, force_credit);
            }
            pending.outgoing_credit_returned_early = false;
            if (!pending.body_queue.empty()) {
                PendingRequest::QueuedBody queued = take_coalesced_response_body(
                    &pending.body_queue, &pending.body_queue_bytes, kResponseBodyWriteBatchLimit);
                self->write_body_block(executor, request_id, std::move(queued.bytes),
                                       queued.credit_returned_early);
            } else if (pending.end_seen) {
                self->write_end_block(executor, request_id);
            }
        });
}

// Spec §8.1: submit accumulated response credit in >=16 KiB batches mid-stream,
// or force-flush smaller tails at write completion / end.
void ManagedListenerImpl::flush_pending_credit(const std::shared_ptr<WorkerExecutor>& executor,
                                               std::uint64_t request_id, PendingRequest& pending,
                                               bool force) {
    if (pending.pending_response_credit == 0 ||
        (credit_grant_threshold_ > 0 && !force &&
         pending.pending_response_credit < credit_grant_threshold_)) {
        return;
    }
    Command grant;
    grant.type = CommandType::kGrantResponseCredit;
    grant.request_id = request_id;
    grant.credit = pending.pending_response_credit;
    pending.pending_response_credit = 0;
    executor->submit(std::move(grant));
}

void ManagedListenerImpl::write_fixed_response(const std::shared_ptr<WorkerExecutor>& executor,
                                               std::uint64_t request_id) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    PendingRequest& pending = it->second;
    if (pending.session && pending.session->fixed_response_scratch_ == pending.fixed &&
        pending.fixed->wire.capacity() > kMaxCachedFixedWireCapacity) {
        pending.session->fixed_response_scratch_.reset();
    }
    pending.fixed_write_started = true;
    pending.writing = true;
    arm_write_timer(request_id, pending);
    SmallConstBuffers bufs;
    bufs.push(asio::buffer(pending.fixed->wire));
    if (!pending.head_only && !pending.fixed->body.empty()) {
        bufs.push(asio::buffer(pending.fixed->body));
    }
    asio::async_write(pending.session->stream(), bufs,
                      [self = shared_from_this(), fixed = pending.fixed, session = pending.session,
                       executor, request_id](beast::error_code ec, std::size_t) {
                          (void)session;
                          if (fixed && fixed->body.capacity() > 0) {
                              if (fixed->body.capacity() <= kMaxCachedFixedWireCapacity) {
                                  std::vector<std::uint8_t> recycled;
                                  recycled.swap(fixed->body);
                                  executor->recycle_body_buffer(std::move(recycled));
                              } else {
                                  std::vector<std::uint8_t>().swap(fixed->body);
                              }
                          }
                          auto it = self->requests_.find({executor->id(), request_id});
                          if (it == self->requests_.end()) {
                              return;
                          }
                          PendingRequest& pending = it->second;
                          pending.writing = false;
                          self->disarm_write_timer(pending);
                          if (ec) {
                              self->fail_request(executor, request_id, pending.session);
                              return;
                          }
                          pending.head_sent = true;
                          self->finalize_request(executor, request_id, pending.session);
                      });
}

void ManagedListenerImpl::write_end_block(const std::shared_ptr<WorkerExecutor>& executor,
                                          std::uint64_t request_id) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    PendingRequest& pending = it->second;
    if (pending.cl_known && pending.cl_remaining > 0) {
        // The worker ended the response short of its declared
        // content-length; the client would wait forever.
        fail_request(executor, request_id, pending.session);
        return;
    }
    StreamResponseState* stream_state = pending.stream.get();
    release_stream_outgoing(stream_state);
    SmallConstBuffers bufs;
    if (!stream_state->head_written) {
        bufs.push(asio::buffer(stream_state->head_wire));
    }
    if (stream_state->chunked) {
        static constexpr char kChunkEmptyFinal[] = "0\r\n\r\n";
        bufs.push(asio::buffer(kChunkEmptyFinal, 5));
    }
    stream_state->head_written = true;
    stream_state->end_written = true;
    if (bufs.count == 0) {
        finalize_request(executor, request_id, pending.session);
        return;
    }
    pending.writing = true;
    arm_write_timer(request_id, pending);
    asio::async_write(pending.session->stream(), bufs,
                      [self = shared_from_this(), stream = pending.stream,
                       session_ref = pending.session, executor,
                       request_id](beast::error_code ec, std::size_t) {
                          (void)stream;
                          (void)session_ref;
                          auto it = self->requests_.find({executor->id(), request_id});
                          if (it == self->requests_.end()) {
                              return;
                          }
                          PendingRequest& pending = it->second;
                          pending.writing = false;
                          self->disarm_write_timer(pending);
                          if (ec) {
                              self->fail_request(executor, request_id, pending.session);
                              return;
                          }
                          pending.head_sent = true;
                          self->finalize_request(executor, request_id, pending.session);
                      });
}

bool ManagedListenerImpl::response_may_complete_early(std::uint64_t executor_id,
                                                      std::uint64_t request_id) const {
    const auto it = requests_.find({executor_id, request_id});
    if (it == requests_.end())
        return false;
    const PendingRequest& pending = it->second;
    if (pending.fixed)
        return pending.end_seen && pending.fixed_body_received == pending.fixed_body_expected;
    if (pending.head_only)
        return pending.writing || pending.head_sent;
    if (pending.cl_known)
        return pending.cl_remaining == 0;
    return pending.end_seen && pending.stream && pending.stream->end_written;
}

void ManagedListenerImpl::write_channel_metrics_line() {
    if (!options_.emit_channel_metrics) {
        return;
    }
    const std::string line =
        "workerlet: channel-metrics {\"service\":" +
        channel_budget_metrics_json(service_channel_budget_->snapshot()) +
        ",\"listener\":" + channel_budget_metrics_json(channel_budget_->snapshot()) + "}\n";
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fflush(stderr);
}

void ManagedListenerImpl::finalize_request(const std::shared_ptr<WorkerExecutor>& executor,
                                           std::uint64_t request_id,
                                           std::shared_ptr<ListenerSession> session) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    disarm_write_timer(it->second);
    release_streaming_permit(it->second);
    const bool keep_alive = it->second.keep_alive;
    const std::shared_ptr<GenerationPool> pool = it->second.pool;
    requests_.erase(it);
    if (session && !session->closed()) {
        if (keep_alive) {
            session->read_head();
        } else {
            session->close();
        }
    }
    pump_pool_queue(pool.get());
    write_channel_metrics_line();
}

void ManagedListenerImpl::cancel_request(const std::shared_ptr<WorkerExecutor>& executor,
                                         std::uint64_t request_id) {
    if (!executor) {
        return;
    }
    const std::uint64_t exec_id = executor->id();
    auto it = requests_.find({exec_id, request_id});
    if (it == requests_.end()) {
        return;
    }
    disarm_write_timer(it->second);
    release_streaming_permit(it->second);
    if (it->second.fixed && !it->second.fixed_write_started &&
        it->second.fixed->body.capacity() > 0) {
        std::vector<std::uint8_t>().swap(it->second.fixed->body);
    }
    const std::shared_ptr<GenerationPool> pool = it->second.pool;
    requests_.erase(it);
    executor->mark_canceled(request_id);
    Command cancel;
    cancel.type = CommandType::kCancel;
    cancel.request_id = request_id;
    executor->submit(std::move(cancel));
    pump_pool_queue(pool.get());
    write_channel_metrics_line();
}

void ManagedListenerImpl::retire_worker_terminated_request(
    const std::shared_ptr<WorkerExecutor>& executor, std::uint64_t request_id) {
    if (!executor) {
        return;
    }
    const std::uint64_t exec_id = executor->id();
    auto it = requests_.find({exec_id, request_id});
    if (it == requests_.end()) {
        return;
    }
    disarm_write_timer(it->second);
    release_streaming_permit(it->second);
    if (it->second.fixed && !it->second.fixed_write_started &&
        it->second.fixed->body.capacity() > 0) {
        std::vector<std::uint8_t>().swap(it->second.fixed->body);
    }
    const std::shared_ptr<GenerationPool> pool = it->second.pool;
    requests_.erase(it);
    // The worker has already terminated and retired this request on its side;
    // retire the executor's terminal tombstone without calling mark_canceled()
    // or sending a redundant CANCEL frame.
    executor->retire_terminal_request(request_id);
    pump_pool_queue(pool.get());
    write_channel_metrics_line();
}

void ManagedListenerImpl::fail_request(const std::shared_ptr<WorkerExecutor>& executor,
                                       std::uint64_t request_id,
                                       std::shared_ptr<ListenerSession> session) {
    cancel_request(executor, request_id);
    if (session && !session->closed()) {
        session->close();
    }
}

void ManagedListenerImpl::reject_response_head(const std::shared_ptr<WorkerExecutor>& executor,
                                               std::uint64_t request_id,
                                               const std::string& reason) {
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    const std::shared_ptr<ListenerSession> session = it->second.session;
    const bool keep_alive = it->second.keep_alive;
    const unsigned version = it->second.version;
    cancel_request(executor, request_id);
    if (session && !session->closed()) {
        // Worker/IPC failure before the response head → 503.
        session->send_simple(http::status::service_unavailable, reason, keep_alive, version);
    }
}

bool ManagedListenerImpl::sanitize_response_headers(FlatHeaderList* headers) {
    bool has_connection = false;
    bool has_removable = false;
    unsigned content_length_count = 0;
    for (std::size_t i = 0; i < headers->size(); ++i) {
        const std::string_view name = headers->name_at(i);
        const std::string_view value = headers->value_at(i);
        if (name.empty()) {
            return false;
        }
        for (const unsigned char c : name) {
            if (!is_token_char(c)) {
                return false;
            }
        }
        for (const unsigned char c : value) {
            if (!valid_field_value_byte(c)) {
                return false;
            }
        }
        if (ascii_iequals(name, "connection")) {
            has_connection = true;
            has_removable = true;
        } else if (ascii_iequals(name, "content-length")) {
            ++content_length_count;
            if (content_length_count > 1 || value.empty()) {
                return false;
            }
            for (const unsigned char c : value) {
                if (c < '0' || c > '9') {
                    return false;
                }
            }
        } else if (!has_removable && is_hop_by_hop_response_header(name)) {
            has_removable = true;
        }
    }
    if (!has_connection && !has_removable) {
        return true;
    }
    std::vector<std::string_view> nominated;
    if (has_connection) {
        nominated.reserve(8);
        for (std::size_t i = 0; i < headers->size(); ++i) {
            if (ascii_iequals(headers->name_at(i), "connection") &&
                !collect_connection_nominations(headers->value_at(i), &nominated)) {
                return false;
            }
        }
        std::size_t write = 0;
        for (std::size_t read = 0; read < headers->size(); ++read) {
            const std::string_view name = headers->name_at(read);
            bool remove = is_hop_by_hop_response_header(name);
            if (!remove) {
                for (const std::string_view token : nominated) {
                    if (ascii_iequals_anycase(name, token)) {
                        remove = true;
                        break;
                    }
                }
            }
            if (remove) {
                continue;
            }
            if (write != read) {
                headers->spans[write] = headers->spans[read];
            }
            ++write;
        }
        headers->spans.resize(write);
        return true;
    }
    std::size_t write = 0;
    for (std::size_t read = 0; read < headers->size(); ++read) {
        if (is_hop_by_hop_response_header(headers->name_at(read))) {
            continue;
        }
        if (write != read) {
            headers->spans[write] = headers->spans[read];
        }
        ++write;
    }
    headers->spans.resize(write);
    return true;
}

bool ManagedListenerImpl::acquire_streaming_permit(std::uint64_t executor_id,
                                                   PendingRequest& pending) {
    std::uint64_t max_sse = 2;
    if (pending.pool && pending.pool->max_streaming_inflight_per_worker() != 0) {
        max_sse = pending.pool->max_streaming_inflight_per_worker();
    }
    if (pending.pool && pending.pool->max_inflight_per_worker() == 1 && max_sse > 1) {
        max_sse = 1;
    }
    std::uint64_t& active = streaming_inflight_[executor_id];
    if (active >= max_sse) {
        return false;
    }
    ++active;
    pending.holds_streaming_permit = true;
    return true;
}

void ManagedListenerImpl::release_streaming_permit(PendingRequest& pending) {
    if (!pending.holds_streaming_permit) {
        return;
    }
    pending.holds_streaming_permit = false;
    if (pending.idle_timer) {
        pending.idle_timer->cancel();
        pending.idle_timer.reset();
    }
    if (!pending.executor) {
        return;
    }
    auto it = streaming_inflight_.find(pending.executor->id());
    if (it != streaming_inflight_.end()) {
        if (it->second <= 1) {
            streaming_inflight_.erase(it);
        } else {
            --it->second;
        }
    }
}

std::uint64_t
ManagedListenerImpl::resolve_stream_idle_timeout_ms(const PendingRequest& pending) const {
    if (pending.pool && pending.pool->stream_idle_timeout_ms() != 0) {
        return pending.pool->stream_idle_timeout_ms();
    }
    if (options_.config.limits.stream_idle_timeout_ms != 0) {
        return options_.config.limits.stream_idle_timeout_ms;
    }
    return 60000;
}

std::uint64_t ManagedListenerImpl::resolve_write_timeout_ms(const PendingRequest& pending) const {
    if (pending.pool && pending.pool->write_timeout_ms() != 0) {
        return pending.pool->write_timeout_ms();
    }
    if (options_.config.limits.write_timeout_ms != 0) {
        return options_.config.limits.write_timeout_ms;
    }
    return options_.config.limits.stream_idle_timeout_ms;
}

void ManagedListenerImpl::arm_stream_idle_timer(const std::shared_ptr<WorkerExecutor>& executor,
                                                std::uint64_t request_id, PendingRequest& pending) {
    const std::uint64_t ms = resolve_stream_idle_timeout_ms(pending);
    if (ms == 0) {
        return;
    }
    if (!pending.idle_timer) {
        pending.idle_timer.emplace(mailbox_->ioc);
    }
    pending.idle_timer->expires_after(std::chrono::milliseconds(ms));
    pending.idle_timer->async_wait(
        [self = shared_from_this(), executor, request_id](const beast::error_code ec) {
            self->on_stream_idle_timer(executor, request_id, ec);
        });
}

void ManagedListenerImpl::on_stream_idle_timer(const std::shared_ptr<WorkerExecutor>& executor,
                                               std::uint64_t request_id,
                                               const beast::error_code ec) {
    if (ec || !executor) {
        return;
    }
    auto it = requests_.find({executor->id(), request_id});
    if (it == requests_.end()) {
        return;
    }
    const std::shared_ptr<ListenerSession> session = it->second.session;
    cancel_request(executor, request_id);
    if (session && !session->closed()) {
        session->close();
    }
}

void ManagedListenerImpl::arm_write_timer(std::uint64_t, PendingRequest& pending) {
    const std::uint64_t ms = resolve_write_timeout_ms(pending);
    if (ms == 0 || !pending.session) {
        return;
    }
    pending.session->arm_write_deadline(ms);
}

void ManagedListenerImpl::disarm_write_timer(PendingRequest& pending) {
    if (pending.session) {
        pending.session->disarm_write_deadline();
    }
}

// --------------------------------------------------------------------------
// Facade
// --------------------------------------------------------------------------

ManagedListener::ManagedListener(ManagedListenerOptions options)
    : impl_(std::make_shared<ManagedListenerImpl>(std::move(options))) {}

ManagedListener::~ManagedListener() {
    impl_->request_stop();
    std::string error;
    impl_->wait(&error);
}

bool ManagedListener::start(std::string* error) { return impl_->start(error); }

void ManagedListener::wire_pool(const std::shared_ptr<GenerationPool>& pool) {
    impl_->wire_pool(pool);
}

void ManagedListener::stop_accepting() { impl_->stop_accepting(); }

void ManagedListener::request_stop() { impl_->request_stop(); }

void ManagedListener::request_stop(std::function<void()> on_io_stopped) {
    impl_->request_stop(std::move(on_io_stopped));
}

bool ManagedListener::wait(std::string* error) { return impl_->wait(error); }

std::uint16_t ManagedListener::bound_port() const { return impl_->bound_port(); }

bool ManagedListener::running() const {
    return !impl_->stop_requested_.load(std::memory_order_relaxed);
}

std::size_t ManagedListener::max_session_fixed_wire_capacity_for_test() const {
    return impl_->max_session_fixed_wire_capacity_for_test();
}

std::size_t ManagedListener::max_session_fixed_body_capacity_for_test() const {
    return impl_->max_session_fixed_body_capacity_for_test();
}

std::size_t ManagedListener::max_session_stream_outgoing_capacity_for_test() const {
    return impl_->max_session_stream_outgoing_capacity_for_test();
}

} // namespace workerlet::host
