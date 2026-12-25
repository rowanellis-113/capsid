#ifndef WORKERLET_FETCH_HELPERS_H
#define WORKERLET_FETCH_HELPERS_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include "quickjs.h"
}

namespace workerlet {

// Lightweight C++11 non-owning byte slice for HeaderBagData hot paths.
struct HeaderSlice {
    const char* ptr;
    size_t len;

    HeaderSlice() noexcept : ptr(""), len(0) {}
    HeaderSlice(const char* p, size_t n) noexcept : ptr(p != nullptr ? p : ""), len(n) {}
    HeaderSlice(const std::string& s) noexcept : ptr(s.data()), len(s.size()) {}
    HeaderSlice(const char* cstr) noexcept
        : ptr(cstr != nullptr ? cstr : ""), len(cstr != nullptr ? std::strlen(cstr) : 0) {}

    const char* data() const noexcept { return ptr; }
    size_t size() const noexcept { return len; }
    bool empty() const noexcept { return len == 0; }
    bool equals(const char* other, size_t other_len) const noexcept {
        return len == other_len && (len == 0 || std::memcmp(ptr, other, len) == 0);
    }
    bool operator==(const char* cstr) const noexcept {
        return cstr != nullptr && equals(cstr, std::strlen(cstr));
    }
    bool operator==(const HeaderSlice& other) const noexcept {
        return equals(other.ptr, other.len);
    }
    bool operator<(const HeaderSlice& other) const noexcept {
        const size_t n = len < other.len ? len : other.len;
        const int cmp = n != 0 ? std::memcmp(ptr, other.ptr, n) : 0;
        return cmp < 0 || (cmp == 0 && len < other.len);
    }
};

enum class HeaderGuard : uint8_t {
    kNone = 0,
    kImmutable = 1,
    kRequest = 2,
    kRequestNoCors = 3,
};

// Native storage shared between lazy Response header bags and Headers instances.
// Owned strictly by one single-threaded JSRuntime; freed when ref_count hits 0.
struct HeaderBagData {
    struct Entry {
        uint32_t key_off;
        uint32_t key_len;
        uint32_t val_off;
        uint32_t val_len;
    };

    uint32_t ref_count = 1;
    uint64_t version = 0;
    HeaderGuard guard = HeaderGuard::kNone;
    bool has_non_ascii_key = false;
    std::vector<Entry> entries;
    std::string arena;
    size_t live_bytes = 0;
    std::unordered_map<std::string, size_t> index;
    std::vector<std::string> cookies;

    static HeaderBagData* create();
    static void recycle(HeaderBagData* bag);

    bool is_immutable() const noexcept { return guard == HeaderGuard::kImmutable; }
    void set_guard(HeaderGuard g) noexcept { guard = g; }

    void retain() { ++ref_count; }
    void release() {
        if (--ref_count == 0) {
            recycle(this);
        }
    }

    HeaderSlice key_view(const Entry& e) const noexcept {
        return HeaderSlice(arena.data() + e.key_off, e.key_len);
    }
    HeaderSlice val_view(const Entry& e) const noexcept {
        return HeaderSlice(arena.data() + e.val_off, e.val_len);
    }

    size_t find_index(const char* key, size_t len) const;
    size_t find_index(HeaderSlice key) const { return find_index(key.data(), key.size()); }
    bool get(const char* key, size_t len, HeaderSlice* out) const;
    bool get(HeaderSlice key, HeaderSlice* out) const { return get(key.data(), key.size(), out); }
    bool has(const char* key, size_t len) const;
    bool has(HeaderSlice key) const { return has(key.data(), key.size()); }
    bool has_content_length() const;
    void append_normalized(HeaderSlice key, HeaderSlice value, bool non_ascii_key);
    void set_normalized(HeaderSlice key, HeaderSlice value, bool non_ascii_key);
    void delete_normalized(HeaderSlice key);
    HeaderBagData* clone() const;
    size_t wire_count() const;

  private:
    void promote_index_if_needed();
    void rebuild_index();
    void compact_arena_if_needed();
};

// Installs Fetch/Headers native helpers onto `core` (`tjs:internal/core`) for
// the given context (used by both User and Binding runtimes).
bool install_fetch_helpers(JSContext* ctx, JSValueConst core);

// Wraps a newly allocated HeaderBagData as an internal RuntimeHeaderBag JSValue.
// Takes ownership of `bag` on both success and failure.
JSValue wrap_header_bag(JSContext* ctx, HeaderBagData* bag);

// Returns the underlying HeaderBagData if `val` is a native workerlet Headers or
// HeaderBag object belonging to `ctx`'s runtime, or nullptr otherwise.
const HeaderBagData* get_header_bag(JSContext* ctx, JSValueConst val);

enum class FastResponseKind : uint8_t {
    kNone = 0,     // Fallback to JS (not a fast response, 101, tampered, etc.)
    kBody = 1,     // Fast string or Uint8Array body in `body_val` (caller owns ref)
    kNullBody = 2, // Empty/null body (204/304/empty)
    kStream = 3,   // ReadableStream body in `body_val` (caller owns ref)
};

struct FastResponseExtract {
    FastResponseKind kind = FastResponseKind::kNone;
    uint16_t status = 200;
    JSValue status_text = JS_UNDEFINED;     // borrowed from ResponseData while response lives
    const HeaderBagData* headers = nullptr; // borrowed while response lives
    JSValue body_val = JS_UNDEFINED; // owned ref when kind == kBody or kStream (caller frees)
};

// Returns true without invoking JS getters if `val` is a genuine non-Proxy
// native Response whose prototype is the intrinsic Response.prototype.
bool is_plain_response_fast_candidate(JSContext* ctx, JSValueConst val);

// Inspects a Response object on the HTTP hot path. Returns true on success
// (check `out->kind`) or false if a JS exception was thrown.
bool try_extract_fast_response(JSContext* ctx, JSValueConst response, FastResponseExtract* out);

struct FastDefaultStreamDrain {
    const JSValue* chunks = nullptr;
    size_t count = 0;
    void* opaque = nullptr;
};

// Returns 1 if `stream` is an unmaterialized, unlocked, closed, non-errored
// native fast default ReadableStream whose own state properties are untampered,
// 0 if normal stream reading must be used, or -1 if a JS exception occurred.
int inspect_fast_default_stream_for_drain(JSContext* ctx, JSValueConst stream,
                                          FastDefaultStreamDrain* out);

// Marks an inspected fast default ReadableStream as disturbed, closed, and
// locked to the consumed-reader sentinel, releases its buffered chunks, and
// breaks the stream<->controller cycle so QuickJS frees both by refcount.
void complete_fast_default_stream_drain(JSContext* ctx, JSValueConst stream, void* opaque);

enum class IncomingSignalStatus : uint8_t {
    kNone = 0,
    kActive = 1,
    kSettled = 2,
    kCancelled = 3,
};

// Embedded in RequestData so fast-dispatched incoming Requests carry their
// settled/cancelled signal outcome for the full JS GC lifetime of the Request,
// independent of any bounded worker-side tombstone cache.
struct IncomingRequestSignal {
    using ActiveGcCallback = void (*)(void* owner, uint64_t request_id,
                                      IncomingRequestSignal* handle);

    uint64_t request_id = 0;
    IncomingSignalStatus status = IncomingSignalStatus::kNone;
    ActiveGcCallback on_gc_while_active = nullptr;
    void* owner = nullptr;

    void attach(uint64_t id, void* owner_ptr, ActiveGcCallback cb) {
        request_id = id;
        status = IncomingSignalStatus::kActive;
        on_gc_while_active = cb;
        owner = owner_ptr;
    }

    void mark_settled() {
        status = IncomingSignalStatus::kSettled;
        on_gc_while_active = nullptr;
        owner = nullptr;
    }

    void mark_cancelled() {
        status = IncomingSignalStatus::kCancelled;
        on_gc_while_active = nullptr;
        owner = nullptr;
    }

    void detach_from_owner() {
        if (status == IncomingSignalStatus::kActive && on_gc_while_active != nullptr) {
            ActiveGcCallback cb = on_gc_while_active;
            void* owner_ptr = owner;
            const uint64_t id = request_id;
            on_gc_while_active = nullptr;
            owner = nullptr;
            status = IncomingSignalStatus::kNone;
            cb(owner_ptr, id, this);
        } else {
            clear();
        }
    }

    void clear() {
        request_id = 0;
        status = IncomingSignalStatus::kNone;
        on_gc_while_active = nullptr;
        owner = nullptr;
    }
};

// Creates a genuine incoming bodyless GET/HEAD Request directly in C++,
// bypassing JS beginRequest and taking ownership of `headers_bag`.
JSValue create_incoming_bodyless_request(JSContext* ctx, JSValueConst url, bool is_head,
                                         HeaderBagData* headers_bag, JSValueConst signal_state,
                                         IncomingRequestSignal** out_signal);

} // namespace workerlet

#endif // WORKERLET_FETCH_HELPERS_H
