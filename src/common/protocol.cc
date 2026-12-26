#include "common/protocol.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace workerlet {
namespace protocol {

namespace {

uint16_t load_u16(const uint8_t* input) {
    return static_cast<uint16_t>(input[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(input[1]) << 8);
}

uint32_t load_u32(const uint8_t* input) {
    return static_cast<uint32_t>(input[0]) | (static_cast<uint32_t>(input[1]) << 8) |
           (static_cast<uint32_t>(input[2]) << 16) | (static_cast<uint32_t>(input[3]) << 24);
}

uint64_t load_u64(const uint8_t* input) {
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(input[i]) << (i * 8);
    }
    return value;
}

bool valid_type(uint16_t type) { return type >= kHello && type <= kTailLifecycle; }

// Hello v4 payload validation (docs/reference/fetchrpc-v4.md §1.2, amended): the
// startup-config payload (variable length) plus an 8-byte
// capability tail; only the tail is validated here - known capability
// bits only, reserved word zero.
bool valid_hello_v4_payload_slice(const uint8_t* data, size_t size) {
    if (size < kHelloFixedPayloadSize || !data) {
        return false;
    }
    const uint8_t* cursor = data + size - kHelloV4TailSize;
    const uint8_t* end = data + size;
    uint32_t capabilities = 0;
    uint32_t reserved = 0;
    if (!read_u32(&cursor, end, &capabilities) || !read_u32(&cursor, end, &reserved)) {
        return false;
    }
    return (capabilities & ~kCapabilitiesKnownMask) == 0 && reserved == 0;
}

bool valid_flags(uint16_t type, uint32_t flags) {
    if (type == kLoadBundle) {
        return (flags & ~(kFlagStart | kFlagEnd | kFlagBundleName | kFlagTrustedBytecode)) == 0 &&
               ((flags & kFlagBundleName) == 0 || (flags & kFlagStart) != 0) &&
               ((flags & kFlagTrustedBytecode) == 0 || (flags & kFlagStart) != 0);
    }
    if (type == kLoadBinding) {
        // The binding blob is opaque: only the chunk start/end flags apply.
        return (flags & ~(kFlagStart | kFlagEnd)) == 0;
    }
    if (type == kRequestHead)
        return (flags & ~(kFlagRequestEnd | kFlagRequestUpgrade)) == 0;
    if (type == kResponseHead)
        return (flags & ~(kFlagResponseFixedBody | kFlagResponseUpgrade)) == 0;
    if (type == kChannelData)
        return (flags & ~(kFlagStart | kFlagEnd | kFlagChanText)) == 0;
    if (type == kError) {
        return (flags & ~kErrorFlagTimeout) == 0;
    }
    if (type == kReady) {
        return (flags & ~kReadySandboxFeatureMask) == 0;
    }
    if (type == kLog) {
        return (flags & ~kFlagBindingLog) == 0;
    }
    if (type == kInspectorMessage) {
        return (flags & ~(kFlagStart | kFlagEnd)) == 0;
    }
    return flags == 0;
}

} // namespace

// Debug STL proxy allocation must propagate to the caller's error guard.
Parser::Parser()
    : buffer_(0), offset_(0), end_(0), read_window_(kMinReadWindow), last_grant_(0), error_("") {}

size_t Parser::recommended_read_size() const noexcept {
    size_t target = read_window_;
    const size_t buffered = end_ - offset_;
    if (buffered >= kHeaderSize) {
        const uint8_t* header = &buffer_[offset_];
        if (load_u32(header) == kMagic) {
            const uint32_t payload_size = load_u32(header + 20);
            if (payload_size <= kMaxPayloadSize) {
                const size_t frame_size = kHeaderSize + static_cast<size_t>(payload_size);
                if (buffered < frame_size) {
                    const size_t remaining = frame_size - buffered;
                    if (remaining > target) {
                        target = remaining;
                    }
                }
            }
        }
    }
    if (target < kMinReadWindow) {
        return kMinReadWindow;
    }
    return std::min<size_t>(target, kMaxReadWindow);
}

bool Parser::append(const uint8_t* data, size_t size) {
    if (!error_.empty()) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    if (!data) {
        error_ = "invalid parser input";
        return false;
    }
    if (offset_ == end_) {
        offset_ = 0;
        end_ = 0;
    }
    const size_t buffered = end_ - offset_;
    if (size > kMaxBufferedBytes - buffered) {
        error_ = "frame buffer limit exceeded";
        return false;
    }
    if (offset_ != 0 && (end_ + size > kMaxBufferedBytes || offset_ >= end_ / 2)) {
        if (buffered != 0) {
            std::memmove(buffer_.data(), buffer_.data() + offset_, buffered);
        }
        end_ = buffered;
        offset_ = 0;
    }
    if (buffer_.size() < end_ + size) {
        buffer_.resize(end_ + size);
    }
    std::memcpy(buffer_.data() + end_, data, size);
    end_ += size;
    return true;
}

uint8_t* Parser::prepare_write(size_t max_bytes, size_t* available_out) {
    if (!available_out) {
        return NULL;
    }
    *available_out = 0;
    if (!error_.empty()) {
        return NULL;
    }
    if (offset_ == end_) {
        offset_ = 0;
        end_ = 0;
        // High-watermark shrink: retain <= 64 KiB steady-state capacity with
        // zero reallocation churn, but release oversized spikes once drained.
        if (buffer_.capacity() > kHighWatermarkCapacity) {
            const size_t target = std::max<size_t>(kSteadyStateCapacity, max_bytes);
            if (target <= kHighWatermarkCapacity) {
                std::vector<uint8_t> compact(0);
                compact.reserve(target);
                buffer_.swap(compact);
            }
        }
    }
    const size_t buffered = end_ - offset_;
    if (buffered >= kMaxBufferedBytes) {
        error_ = "frame buffer limit exceeded";
        return NULL;
    }
    const size_t grant = std::min(max_bytes, kMaxBufferedBytes - buffered);
    if (grant == 0) {
        return NULL;
    }
    if (offset_ != 0 && (end_ + grant > buffer_.size() || end_ + grant > kMaxBufferedBytes ||
                         offset_ >= end_ / 2)) {
        if (buffered != 0) {
            std::memmove(buffer_.data(), buffer_.data() + offset_, buffered);
        }
        end_ = buffered;
        offset_ = 0;
    }
    if (buffer_.size() < end_ + grant) {
        buffer_.resize(end_ + grant);
    }
    last_grant_ = grant;
    *available_out = grant;
    return buffer_.data() + end_;
}

void Parser::commit_write(size_t written) {
    end_ += written;
    if (last_grant_ > 0 && written >= last_grant_) {
        if (read_window_ < kMaxReadWindow) {
            read_window_ = std::min<size_t>(kMaxReadWindow, read_window_ * 2);
        }
    } else if (written < kMinReadWindow / 2 && read_window_ > kMinReadWindow) {
        read_window_ = std::max<size_t>(kMinReadWindow, read_window_ / 2);
    }
    last_grant_ = 0;
}

void Parser::compact_after_startup() {
    read_window_ = kMinReadWindow;
    last_grant_ = 0;
    if (offset_ == end_) {
        offset_ = 0;
        end_ = 0;
        if (buffer_.capacity() > kSteadyStateCapacity) {
            std::vector<uint8_t> empty(0);
            buffer_.swap(empty);
        } else {
            buffer_.clear();
        }
        return;
    }
    const size_t buffered = end_ - offset_;
    if (buffered <= kSteadyStateCapacity && buffer_.capacity() > kSteadyStateCapacity) {
        std::vector<uint8_t> compact(buffer_.data() + offset_, buffer_.data() + end_);
        buffer_.swap(compact);
        offset_ = 0;
        end_ = buffered;
        return;
    }
    if (offset_ != 0) {
        std::memmove(buffer_.data(), buffer_.data() + offset_, buffered);
        offset_ = 0;
        end_ = buffered;
    }
}

ParseResult Parser::peek_frame(Frame* frame, const uint8_t** payload_data, size_t* payload_size_out,
                               size_t* frame_size_out) {
    if (!frame || !payload_data || !payload_size_out || !frame_size_out || !error_.empty()) {
        return kParseError;
    }
    if (offset_ == end_) {
        offset_ = 0;
        end_ = 0;
    }
    const size_t buffered = end_ - offset_;
    if (buffered < kHeaderSize) {
        return kParseNeedMore;
    }

    const uint8_t* header = &buffer_[offset_];
    if (load_u32(header) != kMagic) {
        error_ = "invalid frame magic";
        return kParseError;
    }
    const uint16_t wire_version = load_u16(header + 4);
    if (wire_version != kVersion) {
        error_ = "unsupported protocol version";
        return kParseError;
    }

    const uint16_t type = load_u16(header + 6);
    if (!valid_type(type)) {
        error_ = "invalid frame type";
        return kParseError;
    }
    const uint32_t flags = load_u32(header + 8);
    if (!valid_flags(type, flags)) {
        error_ = "invalid frame flags";
        return kParseError;
    }
    if (type >= kChannelOpen && type <= kConnectionLifetime && load_u64(header + 12) != 0) {
        error_ = "invalid channel payload";
        return kParseError;
    }

    const uint32_t payload_size = load_u32(header + 20);
    if (payload_size > kMaxPayloadSize) {
        error_ = "frame payload limit exceeded";
        return kParseError;
    }
    const size_t frame_size = kHeaderSize + payload_size;
    if (buffered < frame_size) {
        return kParseNeedMore;
    }

    const uint8_t* body = payload_size != 0 ? &buffer_[offset_ + kHeaderSize] : NULL;
    if (type == kHello && !valid_hello_v4_payload_slice(body, payload_size)) {
        error_ = "invalid hello capabilities";
        return kParseError;
    }

    frame->type = type;
    frame->flags = flags;
    frame->request_id = load_u64(header + 12);
    frame->version = kVersion;
    *payload_data = body;
    *payload_size_out = payload_size;
    *frame_size_out = frame_size;
    return kParseFrame;
}

ParseResult Parser::next(Frame* frame) { return next(frame, frame ? &frame->payload : NULL); }

ParseResult Parser::next(Frame* frame, std::vector<uint8_t>* payload) {
    if (!frame || !payload || !error_.empty()) {
        return kParseError;
    }
    const uint8_t* body = NULL;
    size_t body_size = 0;
    size_t frame_size = 0;
    const ParseResult result = peek_frame(frame, &body, &body_size, &frame_size);
    if (result != kParseFrame) {
        return result;
    }
    if (body_size != 0) {
        payload->assign(body, body + body_size);
    } else {
        payload->clear();
    }
    if (payload != &frame->payload) {
        frame->payload.clear();
    }
    offset_ += frame_size;
    if (offset_ == end_) {
        offset_ = 0;
        end_ = 0;
    }
    return kParseFrame;
}

ParseResult Parser::next_view(Frame* frame, const uint8_t** payload_data, size_t* payload_size) {
    size_t frame_size = 0;
    const ParseResult result = peek_frame(frame, payload_data, payload_size, &frame_size);
    if (result != kParseFrame) {
        return result;
    }
    offset_ += frame_size;
    return kParseFrame;
}

bool encode(const Frame& frame, std::vector<uint8_t>* output) {
    return encode_versioned(frame.version, frame, output);
}

bool encode_versioned(uint16_t version, const Frame& frame, std::vector<uint8_t>* output) {
    if (!output || version != kVersion || !valid_type(frame.type) ||
        !valid_flags(frame.type, frame.flags) || frame.payload.size() > kMaxPayloadSize ||
        (frame.type >= kChannelOpen && frame.type <= kConnectionLifetime &&
         frame.request_id != 0)) {
        return false;
    }
    output->clear();
    return append_encoded(frame.type, frame.flags, frame.request_id, frame.payload.data(),
                          frame.payload.size(), output);
}

bool append_encoded(uint16_t type, uint32_t flags, uint64_t request_id, const uint8_t* payload,
                    size_t payload_size, std::vector<uint8_t>* output) {
    return append_encoded_versioned(kVersion, type, flags, request_id, payload, payload_size,
                                    output);
}

bool append_encoded_versioned(uint16_t version, uint16_t type, uint32_t flags, uint64_t request_id,
                              const uint8_t* payload, size_t payload_size,
                              std::vector<uint8_t>* output) {
    if (!output || version != kVersion || !valid_type(type) || !valid_flags(type, flags) ||
        (type >= kChannelOpen && type <= kConnectionLifetime && request_id != 0) ||
        payload_size > kMaxPayloadSize || (payload_size != 0 && !payload) ||
        output->size() > std::numeric_limits<size_t>::max() - kHeaderSize - payload_size) {
        return false;
    }
    const size_t offset = output->size();
    output->resize(offset + kHeaderSize + payload_size);
    uint8_t* dst = output->data() + offset;
    store_frame_header(dst, version, type, flags, request_id, static_cast<uint32_t>(payload_size));
    if (payload_size != 0) {
        std::memcpy(dst + kHeaderSize, payload, payload_size);
    }
    return true;
}

bool append_encoded_scatter_versioned(uint16_t version, uint16_t type, uint32_t flags,
                                      uint64_t request_id, const PayloadSpan* spans,
                                      size_t span_count, size_t total_payload_size,
                                      std::vector<uint8_t>* output) {
    if (!output || version != kVersion || !valid_type(type) || !valid_flags(type, flags) ||
        (type >= kChannelOpen && type <= kConnectionLifetime && request_id != 0) ||
        total_payload_size > kMaxPayloadSize || (span_count != 0 && !spans) ||
        (total_payload_size != 0 && span_count == 0) ||
        output->size() > std::numeric_limits<size_t>::max() - kHeaderSize - total_payload_size) {
        return false;
    }
    size_t summed = 0;
    for (size_t i = 0; i < span_count; ++i) {
        if ((spans[i].size != 0 && !spans[i].data) || spans[i].size > total_payload_size - summed) {
            return false;
        }
        summed += spans[i].size;
    }
    if (summed != total_payload_size) {
        return false;
    }
    const size_t offset = output->size();
    output->resize(offset + kHeaderSize + total_payload_size);
    uint8_t* dst = output->data() + offset;
    store_frame_header(dst, version, type, flags, request_id,
                       static_cast<uint32_t>(total_payload_size));
    dst += kHeaderSize;
    for (size_t i = 0; i < span_count; ++i) {
        if (spans[i].size != 0) {
            std::memcpy(dst, spans[i].data, spans[i].size);
            dst += spans[i].size;
        }
    }
    return true;
}

uint16_t load_u16_at(const uint8_t* input) { return load_u16(input); }

uint32_t load_u32_at(const uint8_t* input) { return load_u32(input); }

void append_u16(std::vector<uint8_t>* output, uint16_t value) {
    const size_t offset = output->size();
    output->resize(offset + 2);
    store_u16(output->data() + offset, value);
}

void append_u32(std::vector<uint8_t>* output, uint32_t value) {
    const size_t offset = output->size();
    output->resize(offset + 4);
    store_u32(output->data() + offset, value);
}

void append_u64(std::vector<uint8_t>* output, uint64_t value) {
    const size_t offset = output->size();
    output->resize(offset + 8);
    store_u64(output->data() + offset, value);
}

bool read_u16(const uint8_t** cursor, const uint8_t* end, uint16_t* value) {
    if (!cursor || !*cursor || !value || end < *cursor || end - *cursor < 2) {
        return false;
    }
    *value = load_u16(*cursor);
    *cursor += 2;
    return true;
}

bool read_u32(const uint8_t** cursor, const uint8_t* end, uint32_t* value) {
    if (!cursor || !*cursor || !value || end < *cursor || end - *cursor < 4) {
        return false;
    }
    *value = load_u32(*cursor);
    *cursor += 4;
    return true;
}

bool read_u64(const uint8_t** cursor, const uint8_t* end, uint64_t* value) {
    if (!cursor || !*cursor || !value || end < *cursor || end - *cursor < 8) {
        return false;
    }
    *value = load_u64(*cursor);
    *cursor += 8;
    return true;
}

// ---- A2 amendment (v4.1): docs/reference/fetchrpc-v4.md sections 1.2.1, 3.2, 3.6 ----

bool capabilities_satisfy_closure(uint32_t capabilities) {
    if ((capabilities & ~kCapabilitiesKnownMask) != 0) {
        return false;
    }
    const bool duplex = (capabilities & kCapDuplexChannel) != 0;
    const bool upgrade = (capabilities & kCapUpgrade) != 0;
    const bool half_close = (capabilities & kCapHalfClose) != 0;
    const bool a2 = (capabilities & kCapChannelLayoutA2) != 0;
    if ((upgrade || half_close || (capabilities & kCapChannelConfirm)) && (!duplex || !a2)) {
        return false;
    }
    if ((capabilities & kCapChannelCloseFinal) && !(capabilities & kCapChannelConfirm)) {
        return false;
    }
    const uint32_t fetch_dependencies = kCapUpgrade | kCapChannelConfirm | kCapChannelCloseFinal;
    if ((capabilities & kCapFetchUpgrade) &&
        (capabilities & fetch_dependencies) != fetch_dependencies) {
        return false;
    }
    const uint32_t lifetime_dependencies = kCapUpgrade | kCapChannelConfirm;
    if ((capabilities & kCapConnectionLifetime) &&
        (capabilities & lifetime_dependencies) != lifetime_dependencies)
        return false;
    // DUPLEX requires A2; A2 without DUPLEX is equally malformed.
    if (duplex != a2) {
        return false;
    }
    // Service Worker syntax exposes FetchEvent.waitUntil(), which depends on the
    // Module Worker tail lifecycle negotiated via kCapModuleWorker.
    if ((capabilities & kCapServiceWorker) && !(capabilities & kCapModuleWorker)) {
        return false;
    }
    return true;
}

namespace {

bool reject_payload(std::string* error, const char* message) {
    if (error) {
        *error = message;
    }
    return false;
}

bool read_byte(const uint8_t** cursor, const uint8_t* end, uint8_t* value) {
    if (!cursor || !*cursor || end < *cursor || end - *cursor < 1) {
        return false;
    }
    *value = **cursor;
    ++*cursor;
    return true;
}

bool read_string_u16(const uint8_t** cursor, const uint8_t* end, size_t max_bytes,
                     std::string* out) {
    uint16_t size = 0;
    if (!read_u16(cursor, end, &size) || static_cast<size_t>(size) > max_bytes ||
        static_cast<size_t>(end - *cursor) < size) {
        return false;
    }
    out->assign(reinterpret_cast<const char*>(*cursor), size);
    *cursor += size;
    return true;
}

void append_string_u16(std::vector<uint8_t>* out, const std::string& value) {
    append_u16(out, static_cast<uint16_t>(value.size()));
    out->insert(out->end(), value.begin(), value.end());
}

bool fetch_upgrade_metadata_allowed(uint32_t capabilities) {
    return (capabilities & kCapFetchUpgrade) && capabilities_satisfy_closure(capabilities);
}

bool http_token(const std::string& value) {
    if (value.empty())
        return false;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            continue;
        if (c && std::strchr("!#$%&'*+-.^_`|~", c))
            continue;
        return false;
    }
    return true;
}

bool http_field_value(const std::string& value) {
    for (unsigned char c : value) {
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return false;
    }
    return true;
}

bool valid_http_headers(const std::vector<std::pair<std::string, std::string>>& headers) {
    if (headers.size() > kMaxChannelHttpHeaders)
        return false;
    size_t bytes = 2;
    for (const auto& header : headers) {
        if (!http_token(header.first) || !http_field_value(header.second) ||
            header.first.size() > UINT16_MAX || header.second.size() > UINT16_MAX)
            return false;
        const size_t charge = 4 + header.first.size() + header.second.size();
        if (charge > kMaxChannelHttpHeaderBytes - bytes)
            return false;
        bytes += charge;
    }
    return true;
}

void append_http_headers(std::vector<uint8_t>* out,
                         const std::vector<std::pair<std::string, std::string>>& headers) {
    append_u16(out, static_cast<uint16_t>(headers.size()));
    for (const auto& header : headers) {
        append_string_u16(out, header.first);
        append_string_u16(out, header.second);
    }
}

bool read_http_headers(const uint8_t** cursor, const uint8_t* end,
                       std::vector<std::pair<std::string, std::string>>* headers) {
    const uint8_t* begin = *cursor;
    uint16_t count = 0;
    if (!read_u16(cursor, end, &count) || count > kMaxChannelHttpHeaders)
        return false;
    headers->clear();
    for (uint16_t i = 0; i < count; ++i) {
        std::pair<std::string, std::string> field;
        if (!read_string_u16(cursor, end, kMaxChannelHttpHeaderBytes, &field.first) ||
            !read_string_u16(cursor, end, kMaxChannelHttpHeaderBytes, &field.second) ||
            static_cast<size_t>(*cursor - begin) > kMaxChannelHttpHeaderBytes ||
            !http_token(field.first) || !http_field_value(field.second))
            return false;
        headers->push_back(std::move(field));
    }
    return true;
}

bool valid_http_response(const FetchUpgradeResponse& response) {
    return (response.status == 101 || (response.status >= 200 && response.status <= 599)) &&
           response.status_text.size() <= kMaxChannelHttpStatusTextBytes &&
           http_field_value(response.status_text) && !response.url.empty() &&
           response.url.size() <= kMaxUrlBytes && http_field_value(response.url) &&
           valid_http_headers(response.headers);
}

} // namespace

bool validate_channel_limits(const ChannelLimits& limits) {
    if (limits.max_channels < 1 || limits.max_channels > 1024) {
        return false;
    }
    if (limits.max_message_bytes < kMinMessageBytes ||
        limits.max_message_bytes > kMaxMessageBytes) {
        return false;
    }
    const uint64_t k1MiB = 1024u * 1024u;
    const uint64_t k256MiB = 256u * 1024u * 1024u;
    if (limits.reassembly_budget_bytes < k1MiB || limits.reassembly_budget_bytes > k256MiB ||
        limits.send_budget_bytes < k1MiB || limits.send_budget_bytes > k256MiB) {
        return false;
    }
    if (limits.close_timeout_ms < 100 || limits.close_timeout_ms > 600000 ||
        limits.dial_timeout_ms < 100 || limits.dial_timeout_ms > 600000 ||
        limits.idle_timeout_ms > 86400000u) {
        return false;
    }
    if (limits.per_channel_queue_bytes < kInitialChannelCredit ||
        limits.per_channel_queue_bytes > kMaxBufferedBytes) {
        return false;
    }
    return true;
}

bool append_hello_a2_extension(std::vector<uint8_t>* payload, const ChannelLimits& limits) {
    if (!payload || !validate_channel_limits(limits)) {
        return false;
    }
    const size_t before = payload->size();
    append_u32(payload, kHelloA2ExtensionBodySize);
    append_u16(payload, kHelloA2ExtensionVersion);
    append_u16(payload, 0);
    append_u32(payload, limits.max_channels);
    append_u64(payload, limits.max_message_bytes);
    append_u64(payload, limits.reassembly_budget_bytes);
    append_u64(payload, limits.send_budget_bytes);
    append_u32(payload, limits.close_timeout_ms);
    append_u32(payload, limits.dial_timeout_ms);
    append_u32(payload, limits.idle_timeout_ms);
    append_u32(payload, limits.per_channel_queue_bytes);
    return payload->size() - before == kHelloA2ExtensionTotalSize;
}

bool decode_hello_a2_extension(const uint8_t* data, size_t size, ChannelLimits* out,
                               std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid hello extension");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    uint32_t extension_size = 0;
    uint16_t extension_version = 0;
    uint16_t reserved = 0;
    if (!read_u32(&cursor, end, &extension_size) || extension_size != kHelloA2ExtensionBodySize ||
        !read_u16(&cursor, end, &extension_version) ||
        extension_version != kHelloA2ExtensionVersion || !read_u16(&cursor, end, &reserved) ||
        reserved != 0) {
        return reject_payload(error, "invalid hello extension");
    }
    if (!read_u32(&cursor, end, &out->max_channels) ||
        !read_u64(&cursor, end, &out->max_message_bytes) ||
        !read_u64(&cursor, end, &out->reassembly_budget_bytes) ||
        !read_u64(&cursor, end, &out->send_budget_bytes) ||
        !read_u32(&cursor, end, &out->close_timeout_ms) ||
        !read_u32(&cursor, end, &out->dial_timeout_ms) ||
        !read_u32(&cursor, end, &out->idle_timeout_ms) ||
        !read_u32(&cursor, end, &out->per_channel_queue_bytes) || cursor != end ||
        !validate_channel_limits(*out)) {
        return reject_payload(error, "invalid hello extension");
    }
    return true;
}

bool is_sendable_close_code(uint16_t code) {
    if (code < 1000 || code > 4999) {
        return false;
    }
    return code != 1004 && code != 1005 && code != 1006 && code != 1015;
}

bool encode_channel_open(const ChannelOpenPayload& in, std::vector<uint8_t>* out,
                         uint32_t capabilities) {
    if (!out || in.url.size() > kMaxUrlBytes || in.protocols.size() > kMaxProtocolCount) {
        return false;
    }
    for (size_t i = 0; i < in.protocols.size(); ++i) {
        if (in.protocols[i].size() > kMaxProtocolBytes) {
            return false;
        }
    }
    if (in.max_message_bytes < kMinMessageBytes || in.max_message_bytes > kMaxMessageBytes) {
        return false;
    }
    const bool fetch = in.channel_kind == kChannelKindFetchUpgrade;
    if (fetch ? (!fetch_upgrade_metadata_allowed(capabilities) || !in.protocols.empty() ||
                 in.http_request.redirect > kFetchRedirectError ||
                 !valid_http_headers(in.http_request.headers))
              : (in.channel_kind != kChannelKindWebSocket || !in.http_request.headers.empty() ||
                 in.http_request.redirect != kFetchRedirectFollow))
        return false;
    out->clear();
    append_u32(out, in.channel_id);
    append_u64(out, in.dial_id);
    out->push_back(in.owner_kind);
    out->push_back(in.channel_kind);
    append_u16(out, 0);
    append_u64(out, in.owner_request_id);
    append_u64(out, in.max_message_bytes);
    append_u32(out, static_cast<uint32_t>(in.url.size()));
    out->insert(out->end(), in.url.begin(), in.url.end());
    append_u16(out, static_cast<uint16_t>(in.protocols.size()));
    for (size_t i = 0; i < in.protocols.size(); ++i) {
        append_string_u16(out, in.protocols[i]);
    }
    if (fetch) {
        append_u16(out, 1); // HTTP metadata version
        out->push_back(in.http_request.redirect);
        out->push_back(0); // reserved
        append_http_headers(out, in.http_request.headers);
    }
    return out->size() <= kMaxPayloadSize;
}

bool decode_channel_open(const uint8_t* data, size_t size, ChannelOpenPayload* out,
                         std::string* error, uint32_t capabilities) {
    if (!data || !out || size > kMaxPayloadSize) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    uint16_t reserved = 0;
    uint32_t url_size = 0;
    uint16_t protocol_count = 0;
    if (!read_u32(&cursor, end, &out->channel_id) || !read_u64(&cursor, end, &out->dial_id) ||
        !read_byte(&cursor, end, &out->owner_kind) ||
        !read_byte(&cursor, end, &out->channel_kind) || !read_u16(&cursor, end, &reserved) ||
        !read_u64(&cursor, end, &out->owner_request_id) ||
        !read_u64(&cursor, end, &out->max_message_bytes) || !read_u32(&cursor, end, &url_size) ||
        url_size > kMaxUrlBytes || static_cast<size_t>(end - cursor) < url_size) {
        return reject_payload(error, "invalid channel payload");
    }
    out->url.assign(reinterpret_cast<const char*>(cursor), url_size);
    cursor += url_size;
    if (!read_u16(&cursor, end, &protocol_count) || protocol_count > kMaxProtocolCount) {
        return reject_payload(error, "invalid channel payload");
    }
    out->protocols.clear();
    for (uint16_t i = 0; i < protocol_count; ++i) {
        std::string protocol;
        if (!read_string_u16(&cursor, end, kMaxProtocolBytes, &protocol)) {
            return reject_payload(error, "invalid channel payload");
        }
        out->protocols.push_back(protocol);
    }
    out->http_request = FetchUpgradeRequest();
    if (out->channel_kind == kChannelKindFetchUpgrade) {
        uint16_t version = 0;
        uint8_t reserved_http = 0;
        if (!fetch_upgrade_metadata_allowed(capabilities) || !out->protocols.empty() ||
            !read_u16(&cursor, end, &version) || version != 1 ||
            !read_byte(&cursor, end, &out->http_request.redirect) ||
            out->http_request.redirect > kFetchRedirectError ||
            !read_byte(&cursor, end, &reserved_http) || reserved_http != 0 ||
            !read_http_headers(&cursor, end, &out->http_request.headers)) {
            return reject_payload(error, "invalid channel payload");
        }
    }
    if (cursor != end || reserved != 0 || out->owner_kind > kOwnerTailTask ||
        (out->channel_kind != kChannelKindWebSocket &&
         out->channel_kind != kChannelKindFetchUpgrade) ||
        out->max_message_bytes < kMinMessageBytes || out->max_message_bytes > kMaxMessageBytes) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool encode_channel_accept(const ChannelAcceptPayload& in, std::vector<uint8_t>* out,
                           uint32_t capabilities) {
    if (!out || in.selected_protocol.size() > kMaxProtocolBytes ||
        in.accepted_max_message_bytes < kMinMessageBytes ||
        in.accepted_max_message_bytes > kMaxMessageBytes) {
        return false;
    }
    if (in.has_http_response
            ? (!fetch_upgrade_metadata_allowed(capabilities) || !in.selected_protocol.empty() ||
               !valid_http_response(in.http_response))
            : (in.http_response.status != 0 || in.http_response.redirected ||
               !in.http_response.status_text.empty() || !in.http_response.url.empty() ||
               !in.http_response.headers.empty()))
        return false;
    out->clear();
    append_u64(out, in.dial_id);
    append_u32(out, in.channel_id);
    append_u64(out, in.accepted_max_message_bytes);
    append_string_u16(out, in.selected_protocol);
    if (in.has_http_response) {
        append_u16(out, 1); // HTTP metadata version
        append_u16(out, in.http_response.status);
        out->push_back(in.http_response.redirected ? 1 : 0);
        out->push_back(0); // reserved
        append_string_u16(out, in.http_response.status_text);
        append_string_u16(out, in.http_response.url);
        append_http_headers(out, in.http_response.headers);
    }
    return out->size() <= kMaxPayloadSize;
}

bool decode_channel_accept(const uint8_t* data, size_t size, ChannelAcceptPayload* out,
                           std::string* error, uint32_t capabilities) {
    if (!data || !out || size > kMaxPayloadSize) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u64(&cursor, end, &out->dial_id) || !read_u32(&cursor, end, &out->channel_id) ||
        !read_u64(&cursor, end, &out->accepted_max_message_bytes) ||
        !read_string_u16(&cursor, end, kMaxProtocolBytes, &out->selected_protocol)) {
        return reject_payload(error, "invalid channel payload");
    }
    out->has_http_response = false;
    out->http_response = FetchUpgradeResponse();
    if (cursor != end) {
        uint16_t version = 0;
        uint8_t redirected = 0, reserved = 0;
        if (!fetch_upgrade_metadata_allowed(capabilities) || !out->selected_protocol.empty() ||
            !read_u16(&cursor, end, &version) || version != 1 ||
            !read_u16(&cursor, end, &out->http_response.status) ||
            !read_byte(&cursor, end, &redirected) || redirected > 1 ||
            !read_byte(&cursor, end, &reserved) || reserved != 0 ||
            !read_string_u16(&cursor, end, kMaxChannelHttpStatusTextBytes,
                             &out->http_response.status_text) ||
            !read_string_u16(&cursor, end, kMaxUrlBytes, &out->http_response.url) ||
            !read_http_headers(&cursor, end, &out->http_response.headers)) {
            return reject_payload(error, "invalid channel payload");
        }
        out->http_response.redirected = redirected != 0;
        if (!valid_http_response(out->http_response))
            return reject_payload(error, "invalid channel payload");
        out->has_http_response = true;
    }
    if (cursor != end || out->channel_id == 0 ||
        out->accepted_max_message_bytes < kMinMessageBytes ||
        out->accepted_max_message_bytes > kMaxMessageBytes) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool encode_channel_reject(const ChannelRejectPayload& in, std::vector<uint8_t>* out) {
    if (!out || in.reason_code > 9 || in.diagnostic.size() > kMaxDiagnosticBytes) {
        return false;
    }
    out->clear();
    append_u64(out, in.dial_id);
    append_u32(out, in.channel_id);
    append_u32(out, in.reason_code);
    append_string_u16(out, in.diagnostic);
    return true;
}

bool decode_channel_reject(const uint8_t* data, size_t size, ChannelRejectPayload* out,
                           std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u64(&cursor, end, &out->dial_id) || !read_u32(&cursor, end, &out->channel_id) ||
        !read_u32(&cursor, end, &out->reason_code) ||
        !read_string_u16(&cursor, end, kMaxDiagnosticBytes, &out->diagnostic) || cursor != end ||
        out->reason_code > 9) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool encode_channel_credit(const ChannelCreditPayload& in, std::vector<uint8_t>* out) {
    if (!out) {
        return false;
    }
    out->clear();
    append_u32(out, in.channel_id);
    append_u64(out, in.credit);
    return true;
}

bool decode_channel_credit(const uint8_t* data, size_t size, ChannelCreditPayload* out,
                           std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u32(&cursor, end, &out->channel_id) || !read_u64(&cursor, end, &out->credit) ||
        cursor != end) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool encode_channel_close(const ChannelClosePayload& in, std::vector<uint8_t>* out) {
    if (!out || in.reason.size() > kMaxCloseReasonBytes) {
        return false;
    }
    const bool code_present = (in.flags & kCloseFlagCodePresent) != 0;
    if (!code_present && in.close_kind != kCloseTransport && !in.reason.empty())
        return false;
    if ((in.flags & ~kCloseFlagCodePresent) != 0 || (code_present && in.code == 0) ||
        (!code_present && in.code != 0) || in.close_kind > kCloseFinal) {
        return false;
    }
    if (code_present) {
        if (in.close_kind == kCloseTransport) {
            if (in.code != 1006 && in.code != 1015) {
                return false;
            }
        } else if (!is_sendable_close_code(in.code)) {
            return false;
        }
    }
    out->clear();
    append_u32(out, in.channel_id);
    out->push_back(in.close_kind);
    out->push_back(in.flags);
    append_u16(out, in.code);
    append_u16(out, static_cast<uint16_t>(in.reason.size()));
    out->insert(out->end(), in.reason.begin(), in.reason.end());
    return true;
}

bool decode_channel_close(const uint8_t* data, size_t size, ChannelClosePayload* out,
                          std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    uint16_t reason_size = 0;
    if (!read_u32(&cursor, end, &out->channel_id) || !read_byte(&cursor, end, &out->close_kind) ||
        !read_byte(&cursor, end, &out->flags) || !read_u16(&cursor, end, &out->code) ||
        !read_u16(&cursor, end, &reason_size) || reason_size > kMaxCloseReasonBytes ||
        static_cast<size_t>(end - cursor) < reason_size) {
        return reject_payload(error, "invalid channel payload");
    }
    out->reason.assign(reinterpret_cast<const char*>(cursor), reason_size);
    cursor += reason_size;
    if (cursor != end) {
        return reject_payload(error, "invalid channel payload");
    }
    if ((out->flags & ~kCloseFlagCodePresent) != 0 || out->close_kind > kCloseFinal) {
        return reject_payload(error, "invalid close code");
    }
    const bool code_present = (out->flags & kCloseFlagCodePresent) != 0;
    if ((code_present && out->code == 0) || (!code_present && out->code != 0)) {
        return reject_payload(error, "invalid close code");
    }
    if (!code_present && out->close_kind != kCloseTransport && !out->reason.empty()) {
        return reject_payload(error, "invalid channel payload");
    }
    if (code_present) {
        if (out->close_kind == kCloseTransport) {
            if (out->code != 1006 && out->code != 1015) {
                return reject_payload(error, "invalid close code");
            }
        } else if (!is_sendable_close_code(out->code)) {
            return reject_payload(error, "invalid close code");
        }
    }
    return true;
}

bool encode_channel_cancel(const ChannelCancelPayload& in, std::vector<uint8_t>* out) {
    if (!out || ((in.channel_id == 0) == (in.dial_id == 0)) ||
        in.terminal_reason > kCancelProtocolViolation) {
        return false;
    }
    out->clear();
    append_u32(out, in.channel_id);
    append_u32(out, in.terminal_reason);
    if (in.channel_id == 0)
        append_u64(out, in.dial_id);
    return true;
}

bool decode_channel_cancel(const uint8_t* data, size_t size, ChannelCancelPayload* out,
                           std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    out->dial_id = 0;
    if (!read_u32(&cursor, end, &out->channel_id) ||
        !read_u32(&cursor, end, &out->terminal_reason) ||
        (out->channel_id == 0 && !read_u64(&cursor, end, &out->dial_id)) ||
        ((out->channel_id == 0) == (out->dial_id == 0)) ||
        out->terminal_reason > kCancelProtocolViolation || cursor != end) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool encode_channel_ack(const ChannelAckPayload& in, std::vector<uint8_t>* out) {
    if (!out || in.kind > kAckTransportClose || (in.kind == kAckDialResult && in.dial_id == 0) ||
        (in.kind == kAckCancel && ((in.channel_id == 0) == (in.dial_id == 0))) ||
        (in.kind == kAckTransportClose && (in.channel_id == 0 || in.dial_id != 0)))
        return false;
    out->clear();
    append_u32(out, in.channel_id);
    append_u64(out, in.dial_id);
    append_u32(out, in.kind);
    return true;
}

bool decode_channel_ack(const uint8_t* data, size_t size, ChannelAckPayload* out,
                        std::string* error) {
    if (!data || !out || size != 16)
        return reject_payload(error, "invalid channel payload");
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u32(&cursor, end, &out->channel_id) || !read_u64(&cursor, end, &out->dial_id) ||
        !read_u32(&cursor, end, &out->kind) || out->kind > kAckTransportClose ||
        (out->kind == kAckDialResult && out->dial_id == 0) ||
        (out->kind == kAckCancel && ((out->channel_id == 0) == (out->dial_id == 0))) ||
        (out->kind == kAckTransportClose && (out->channel_id == 0 || out->dial_id != 0)))
        return reject_payload(error, "invalid channel payload");
    return true;
}

bool encode_connection_lifetime(const ConnectionLifetimePayload& in, std::vector<uint8_t>* out) {
    if (!out || !in.channel_id || in.retained > 1)
        return false;
    out->clear();
    append_u32(out, in.channel_id);
    append_u32(out, in.retained);
    return true;
}

bool decode_connection_lifetime(const uint8_t* data, size_t size, ConnectionLifetimePayload* out,
                                std::string* error) {
    if (!data || !out || size != 8)
        return reject_payload(error, "invalid channel payload");
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u32(&cursor, end, &out->channel_id) || !read_u32(&cursor, end, &out->retained) ||
        !out->channel_id || out->retained > 1)
        return reject_payload(error, "invalid channel payload");
    return true;
}

bool encode_upgrade_tail(const UpgradeTail& in, std::vector<uint8_t>* out) {
    // APPEND semantics: upgrade tails follow the status prefix on
    // ResponseHead (and the head fields on RequestHead); callers
    // composing standalone tails start from an empty vector.
    if (!out || in.max_message_bytes < kMinMessageBytes ||
        in.max_message_bytes > kMaxMessageBytes) {
        return false;
    }
    append_u32(out, in.channel_id);
    append_u64(out, in.max_message_bytes);
    return true;
}

bool decode_upgrade_tail(const uint8_t* data, size_t size, UpgradeTail* out, std::string* error) {
    if (!data || !out) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u32(&cursor, end, &out->channel_id) ||
        !read_u64(&cursor, end, &out->max_message_bytes) || cursor != end || out->channel_id == 0 ||
        out->max_message_bytes < kMinMessageBytes || out->max_message_bytes > kMaxMessageBytes) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool decode_channel_data_id(const uint8_t* data, size_t size, uint32_t* channel_id,
                            std::string* error) {
    if (!data || !channel_id || size < 4) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    if (!read_u32(&cursor, end, channel_id)) {
        return reject_payload(error, "invalid channel payload");
    }
    return true;
}

bool decode_upgrade_head(const Frame& frame, UpgradeTail* tail, std::string* error) {
    if (frame.version != kVersion || frame.request_id == 0 || frame.payload.size() < 12) {
        return reject_payload(error, "invalid channel payload");
    }
    const uint8_t* cursor = frame.payload.data();
    const uint8_t* end = cursor + frame.payload.size() - 12;
    const auto skip16 = [&](bool nonempty) -> bool {
        uint16_t length = 0;
        if (!read_u16(&cursor, end, &length) || (nonempty && length == 0) ||
            static_cast<size_t>(end - cursor) < length)
            return false;
        cursor += length;
        return true;
    };
    const auto skip32 = [&](bool nonempty) -> bool {
        uint32_t length = 0;
        if (!read_u32(&cursor, end, &length) || (nonempty && length == 0) ||
            static_cast<size_t>(end - cursor) < length)
            return false;
        cursor += length;
        return true;
    };
    if (frame.type == kRequestHead) {
        if ((frame.flags & kFlagRequestUpgrade) == 0 || !skip16(true) || !skip32(true)) {
            return reject_payload(error, "invalid channel payload");
        }
    } else if (frame.type == kResponseHead) {
        uint16_t status = 0;
        if ((frame.flags & kFlagResponseUpgrade) == 0 ||
            (frame.flags & kFlagResponseFixedBody) != 0 || !read_u16(&cursor, end, &status) ||
            status != 101) {
            return reject_payload(error, "invalid upgrade response");
        }
        if (!skip16(false))
            return reject_payload(error, "invalid channel payload");
    } else {
        return reject_payload(error, "invalid channel payload");
    }
    uint16_t count = 0;
    if (!read_u16(&cursor, end, &count)) {
        return reject_payload(error, "invalid channel payload");
    }
    for (uint16_t i = 0; i < count; ++i) {
        if (!skip16(true) || !skip32(false)) {
            return reject_payload(error, "invalid channel payload");
        }
    }
    if (cursor != end)
        return reject_payload(error, "invalid channel payload");
    return decode_upgrade_tail(end, 12, tail, error);
}

// ---- Inspector wire payloads (docs/design/debugger/single-worker-cdp.md §7.3) ----

bool is_valid_utf8(const uint8_t* data, size_t size) {
    if (size != 0 && !data) {
        return false;
    }
    size_t i = 0;
    while (i < size) {
        const uint8_t c = data[i];
        if (c < 0x80u) {
            ++i;
            continue;
        }
        if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1 >= size || (data[i + 1] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2;
            continue;
        }
        if (c == 0xE0u) {
            if (i + 2 >= size || data[i + 1] < 0xA0u || data[i + 1] > 0xBFu ||
                (data[i + 2] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3;
            continue;
        }
        if ((c >= 0xE1u && c <= 0xECu) || (c >= 0xEEu && c <= 0xEFu)) {
            if (i + 2 >= size || (data[i + 1] & 0xC0u) != 0x80u || (data[i + 2] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3;
            continue;
        }
        if (c == 0xEDu) {
            if (i + 2 >= size || data[i + 1] < 0x80u || data[i + 1] > 0x9Fu ||
                (data[i + 2] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 3;
            continue;
        }
        if (c == 0xF0u) {
            if (i + 3 >= size || data[i + 1] < 0x90u || data[i + 1] > 0xBFu ||
                (data[i + 2] & 0xC0u) != 0x80u || (data[i + 3] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4;
            continue;
        }
        if (c >= 0xF1u && c <= 0xF3u) {
            if (i + 3 >= size || (data[i + 1] & 0xC0u) != 0x80u || (data[i + 2] & 0xC0u) != 0x80u ||
                (data[i + 3] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4;
            continue;
        }
        if (c == 0xF4u) {
            if (i + 3 >= size || data[i + 1] < 0x80u || data[i + 1] > 0x8Fu ||
                (data[i + 2] & 0xC0u) != 0x80u || (data[i + 3] & 0xC0u) != 0x80u) {
                return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

bool is_valid_uuid_v4(const std::string& uuid) {
    if (uuid.size() != kInspectorUuidLen) {
        return false;
    }
    const auto is_lower_hex = [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    };
    for (size_t i = 0; i < kInspectorUuidLen; ++i) {
        const char ch = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') {
                return false;
            }
        } else if (i == 14) {
            if (ch != '4') {
                return false;
            }
        } else if (i == 19) {
            if (ch != '8' && ch != '9' && ch != 'a' && ch != 'b') {
                return false;
            }
        } else if (!is_lower_hex(ch)) {
            return false;
        }
    }
    return true;
}

bool encode_inspector_config(const InspectorConfigPayload& in, std::vector<uint8_t>* out) {
    if (!out || in.app_mode < kInspectorAppRun || in.app_mode > kInspectorAppWait ||
        in.all_bindings > 1u || in.binding_filter.size() > kInspectorMaxFilterCount ||
        in.brk_binding_id.size() > kInspectorMaxIdBytes ||
        !is_valid_utf8(reinterpret_cast<const uint8_t*>(in.brk_binding_id.data()),
                       in.brk_binding_id.size())) {
        return false;
    }
    size_t total = 6u + in.brk_binding_id.size();
    for (const std::string& id : in.binding_filter) {
        if (id.empty() || id.size() > kInspectorMaxIdBytes ||
            !is_valid_utf8(reinterpret_cast<const uint8_t*>(id.data()), id.size())) {
            return false;
        }
        total += 2u + id.size();
    }
    if (total > kMaxPayloadSize) {
        return false;
    }
    out->clear();
    out->reserve(total);
    out->push_back(in.app_mode);
    out->push_back(in.all_bindings);
    append_u16(out, static_cast<uint16_t>(in.binding_filter.size()));
    append_u16(out, static_cast<uint16_t>(in.brk_binding_id.size()));
    out->insert(out->end(), in.brk_binding_id.begin(), in.brk_binding_id.end());
    for (const std::string& id : in.binding_filter) {
        append_u16(out, static_cast<uint16_t>(id.size()));
        out->insert(out->end(), id.begin(), id.end());
    }
    return true;
}

bool decode_inspector_config(const uint8_t* data, size_t size, InspectorConfigPayload* out,
                             std::string* error) {
    if (!data || !out || size < 6u || size > kMaxPayloadSize) {
        return reject_payload(error, "invalid inspector config payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    const uint8_t app_mode = *cursor++;
    const uint8_t all_bindings = *cursor++;
    uint16_t filter_count = 0;
    uint16_t brk_len = 0;
    if (!read_u16(&cursor, end, &filter_count) || !read_u16(&cursor, end, &brk_len) ||
        app_mode < kInspectorAppRun || app_mode > kInspectorAppWait || all_bindings > 1u ||
        filter_count > kInspectorMaxFilterCount || brk_len > kInspectorMaxIdBytes ||
        static_cast<size_t>(end - cursor) < brk_len) {
        return reject_payload(error, "invalid inspector config payload");
    }
    if (!is_valid_utf8(cursor, brk_len)) {
        return reject_payload(error, "invalid inspector config payload");
    }
    InspectorConfigPayload parsed;
    parsed.app_mode = app_mode;
    parsed.all_bindings = all_bindings;
    parsed.brk_binding_id.assign(reinterpret_cast<const char*>(cursor), brk_len);
    cursor += brk_len;
    parsed.binding_filter.reserve(filter_count);
    for (uint16_t i = 0; i < filter_count; ++i) {
        uint16_t id_len = 0;
        if (!read_u16(&cursor, end, &id_len) || id_len == 0 || id_len > kInspectorMaxIdBytes ||
            static_cast<size_t>(end - cursor) < id_len || !is_valid_utf8(cursor, id_len)) {
            return reject_payload(error, "invalid inspector config payload");
        }
        parsed.binding_filter.emplace_back(reinterpret_cast<const char*>(cursor), id_len);
        cursor += id_len;
    }
    if (cursor != end) {
        return reject_payload(error, "invalid inspector config payload");
    }
    *out = std::move(parsed);
    return true;
}

bool encode_inspector_control(const InspectorControlPayload& in, std::vector<uint8_t>* out) {
    if (!out) {
        return false;
    }
    out->clear();
    switch (in.op) {
    case kInspectorOpClientConnected:
    case kInspectorOpClientDisconnected:
    case kInspectorOpPauseInterrupt:
    case kInspectorOpTerminateInterrupt:
        if (in.conn_seq == 0) {
            return false;
        }
        out->reserve(5u);
        out->push_back(in.op);
        append_u32(out, in.conn_seq);
        return true;
    case kInspectorOpShutdownPrepare:
        out->push_back(in.op);
        return true;
    case kInspectorOpTargetRegistered:
        if (in.target_kind > kInspectorTargetBinding || in.target_name.empty() ||
            in.target_name.size() > kInspectorMaxIdBytes ||
            !is_valid_utf8(reinterpret_cast<const uint8_t*>(in.target_name.data()),
                           in.target_name.size()) ||
            !is_valid_uuid_v4(in.target_uuid)) {
            return false;
        }
        out->reserve(6u + in.target_name.size() + kInspectorUuidLen);
        out->push_back(in.op);
        out->push_back(in.target_kind);
        append_u16(out, static_cast<uint16_t>(in.target_name.size()));
        out->insert(out->end(), in.target_name.begin(), in.target_name.end());
        append_u16(out, static_cast<uint16_t>(in.target_uuid.size()));
        out->insert(out->end(), in.target_uuid.begin(), in.target_uuid.end());
        return true;
    case kInspectorOpPauseStateChanged:
        if (in.pause_state > kInspectorStatePaused) {
            return false;
        }
        out->reserve(2u);
        out->push_back(in.op);
        out->push_back(in.pause_state);
        return true;
    case kInspectorOpInspectorReady:
        if ((in.confirmed_capabilities & ~kCapabilitiesKnownMask) != 0 ||
            !capabilities_satisfy_closure(in.confirmed_capabilities)) {
            return false;
        }
        out->reserve(5u);
        out->push_back(in.op);
        append_u32(out, in.confirmed_capabilities);
        return true;
    case kInspectorOpRequestTargetDisconnect:
        if (in.conn_seq == 0 || in.ws_close_code < 1000u || in.ws_close_code > 4999u ||
            in.disconnect_reason.size() > kInspectorMaxCloseReasonBytes ||
            !is_valid_utf8(reinterpret_cast<const uint8_t*>(in.disconnect_reason.data()),
                           in.disconnect_reason.size())) {
            return false;
        }
        out->reserve(9u + in.disconnect_reason.size());
        out->push_back(in.op);
        append_u32(out, in.conn_seq);
        append_u16(out, in.ws_close_code);
        append_u16(out, static_cast<uint16_t>(in.disconnect_reason.size()));
        out->insert(out->end(), in.disconnect_reason.begin(), in.disconnect_reason.end());
        return true;
    case kInspectorOpRuntimeConsumptionAck:
        out->reserve(17u);
        out->push_back(in.op);
        append_u64(out, in.cumulative_consumed_bytes);
        append_u64(out, in.cumulative_consumed_frames);
        return true;
    case kInspectorOpRequestTerminated:
        if (in.terminated_request_id == 0) {
            return false;
        }
        out->reserve(9u);
        out->push_back(in.op);
        append_u64(out, in.terminated_request_id);
        return true;
    default:
        return false;
    }
}

bool decode_inspector_control(const uint8_t* data, size_t size, InspectorControlPayload* out,
                              std::string* error) {
    if (!data || !out || size < 1u || size > kMaxPayloadSize) {
        return reject_payload(error, "invalid inspector control payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    InspectorControlPayload parsed;
    parsed.op = *cursor++;
    switch (parsed.op) {
    case kInspectorOpClientConnected:
    case kInspectorOpClientDisconnected:
    case kInspectorOpPauseInterrupt:
    case kInspectorOpTerminateInterrupt:
        if (size != 5u || !read_u32(&cursor, end, &parsed.conn_seq) || parsed.conn_seq == 0 ||
            cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    case kInspectorOpShutdownPrepare:
        if (size != 1u || cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    case kInspectorOpTargetRegistered: {
        if (size < 43u || size > 170u) {
            return reject_payload(error, "invalid inspector control payload");
        }
        parsed.target_kind = *cursor++;
        uint16_t name_len = 0;
        if (parsed.target_kind > kInspectorTargetBinding || !read_u16(&cursor, end, &name_len) ||
            name_len == 0 || name_len > kInspectorMaxIdBytes ||
            static_cast<size_t>(end - cursor) < name_len || !is_valid_utf8(cursor, name_len)) {
            return reject_payload(error, "invalid inspector control payload");
        }
        parsed.target_name.assign(reinterpret_cast<const char*>(cursor), name_len);
        cursor += name_len;
        uint16_t uuid_len = 0;
        if (!read_u16(&cursor, end, &uuid_len) || uuid_len != kInspectorUuidLen ||
            static_cast<size_t>(end - cursor) != uuid_len) {
            return reject_payload(error, "invalid inspector control payload");
        }
        parsed.target_uuid.assign(reinterpret_cast<const char*>(cursor), uuid_len);
        cursor += uuid_len;
        if (!is_valid_uuid_v4(parsed.target_uuid) || cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    }
    case kInspectorOpPauseStateChanged:
        if (size != 2u) {
            return reject_payload(error, "invalid inspector control payload");
        }
        parsed.pause_state = *cursor++;
        if (parsed.pause_state > kInspectorStatePaused || cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    case kInspectorOpInspectorReady:
        if (size != 5u || !read_u32(&cursor, end, &parsed.confirmed_capabilities) ||
            cursor != end || (parsed.confirmed_capabilities & ~kCapabilitiesKnownMask) != 0 ||
            !capabilities_satisfy_closure(parsed.confirmed_capabilities)) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    case kInspectorOpRequestTargetDisconnect: {
        uint16_t reason_len = 0;
        if (size < 9u || size > 132u || !read_u32(&cursor, end, &parsed.conn_seq) ||
            parsed.conn_seq == 0 || !read_u16(&cursor, end, &parsed.ws_close_code) ||
            parsed.ws_close_code < 1000u || parsed.ws_close_code > 4999u ||
            !read_u16(&cursor, end, &reason_len) || reason_len > kInspectorMaxCloseReasonBytes ||
            static_cast<size_t>(end - cursor) != reason_len || !is_valid_utf8(cursor, reason_len)) {
            return reject_payload(error, "invalid inspector control payload");
        }
        parsed.disconnect_reason.assign(reinterpret_cast<const char*>(cursor), reason_len);
        *out = std::move(parsed);
        return true;
    }
    case kInspectorOpRuntimeConsumptionAck:
        if (size != 17u || !read_u64(&cursor, end, &parsed.cumulative_consumed_bytes) ||
            !read_u64(&cursor, end, &parsed.cumulative_consumed_frames) || cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    case kInspectorOpRequestTerminated:
        if (size != 9u || !read_u64(&cursor, end, &parsed.terminated_request_id) ||
            parsed.terminated_request_id == 0 || cursor != end) {
            return reject_payload(error, "invalid inspector control payload");
        }
        *out = std::move(parsed);
        return true;
    default:
        return reject_payload(error, "invalid inspector control payload");
    }
}

bool encode_inspector_message(uint32_t conn_seq, const uint8_t* slice, size_t slice_size,
                              std::vector<uint8_t>* out) {
    if (!out || conn_seq == 0 || !slice || slice_size == 0 ||
        slice_size > kInspectorMaxMessageSliceBytes) {
        return false;
    }
    out->clear();
    out->reserve(4u + slice_size);
    append_u32(out, conn_seq);
    out->insert(out->end(), slice, slice + slice_size);
    return true;
}

bool decode_inspector_message_view(const uint8_t* data, size_t size, uint32_t* conn_seq,
                                   const uint8_t** slice_data, size_t* slice_size,
                                   std::string* error) {
    if (!data || !conn_seq || !slice_data || !slice_size ||
        size < kInspectorMinMessagePayloadBytes || size > kMaxPayloadSize) {
        return reject_payload(error, "invalid inspector message payload");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    uint32_t seq = 0;
    if (!read_u32(&cursor, end, &seq) || seq == 0) {
        return reject_payload(error, "invalid inspector message payload");
    }
    *conn_seq = seq;
    *slice_data = cursor;
    *slice_size = static_cast<size_t>(end - cursor);
    return true;
}

bool append_string16(std::vector<uint8_t>* output, const uint8_t* data, size_t size) {
    if (!output || (size != 0 && !data) || size > std::numeric_limits<uint16_t>::max()) {
        return false;
    }
    const size_t offset = output->size();
    output->resize(offset + sizeof(uint16_t) + size);
    uint8_t* dst = output->data() + offset;
    store_u16(dst, static_cast<uint16_t>(size));
    if (size != 0) {
        std::memcpy(dst + sizeof(uint16_t), data, size);
    }
    return true;
}

bool append_string32(std::vector<uint8_t>* output, const uint8_t* data, size_t size) {
    if (!output || (size != 0 && !data) || size > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    const size_t offset = output->size();
    output->resize(offset + sizeof(uint32_t) + size);
    uint8_t* dst = output->data() + offset;
    store_u32(dst, static_cast<uint32_t>(size));
    if (size != 0) {
        std::memcpy(dst + sizeof(uint32_t), data, size);
    }
    return true;
}

bool read_string16(const uint8_t** cursor, const uint8_t* end, std::string* value) {
    uint16_t size = 0;
    if (!value || !read_u16(cursor, end, &size) || static_cast<size_t>(end - *cursor) < size) {
        return false;
    }
    value->assign(reinterpret_cast<const char*>(*cursor), size);
    *cursor += size;
    return true;
}

bool read_string32(const uint8_t** cursor, const uint8_t* end, std::string* value) {
    uint32_t size = 0;
    if (!value || !read_u32(cursor, end, &size) || static_cast<uint64_t>(end - *cursor) < size) {
        return false;
    }
    value->assign(reinterpret_cast<const char*>(*cursor), size);
    *cursor += size;
    return true;
}

bool valid_module_worker_binding_id(const std::string& value) {
    if (value.empty() || value.size() > 63 || value[0] < 'a' || value[0] > 'z') {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) {
            return false;
        }
    }
    return true;
}

bool valid_module_worker_env_name(const std::string& value) {
    if (value.empty() || value.size() > 256 || value == "__proto__") {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(value[0]);
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_')) {
        return false;
    }
    for (size_t i = 1; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '_')) {
            return false;
        }
    }
    return true;
}

size_t hello_module_worker_extension_body_size(const ModuleWorkerHelloExtension& ext) {
    size_t body_size = 14; // ext_version(2) + reserved16(2) + tail_timeout_ms(4) +
                           // max_active_tails(4) + binding_env_count(2)
    for (size_t i = 0; i < ext.binding_env_entries.size(); ++i) {
        body_size += 2 + ext.binding_env_entries[i].first.size() + 2 +
                     ext.binding_env_entries[i].second.size();
    }
    return body_size;
}

bool append_hello_module_worker_extension(std::vector<uint8_t>* payload,
                                          const ModuleWorkerHelloExtension& ext) {
    if (!payload || ext.tail_timeout_ms > kMaxModuleWorkerTailTimeoutMs ||
        ext.max_active_tails == 0 || ext.max_active_tails > kMaxModuleWorkerActiveTails ||
        ext.binding_env_entries.size() > kMaxModuleWorkerBindingEnvEntries) {
        return false;
    }
    std::vector<std::string> seen_env_names;
    seen_env_names.reserve(ext.binding_env_entries.size());
    for (size_t i = 0; i < ext.binding_env_entries.size(); ++i) {
        const std::string& binding_id = ext.binding_env_entries[i].first;
        const std::string& env_name = ext.binding_env_entries[i].second;
        if (!valid_module_worker_binding_id(binding_id) ||
            !valid_module_worker_env_name(env_name)) {
            return false;
        }
        if (i > 0 && !(ext.binding_env_entries[i - 1].first < binding_id)) {
            return false;
        }
        if (std::find(seen_env_names.begin(), seen_env_names.end(), env_name) !=
            seen_env_names.end()) {
            return false;
        }
        seen_env_names.push_back(env_name);
    }
    const size_t body_size = hello_module_worker_extension_body_size(ext);
    if (body_size > kMaxModuleWorkerHelloExtBytes) {
        return false;
    }
    const size_t saved = payload->size();
    append_u32(payload, static_cast<uint32_t>(body_size));
    append_u16(payload, kHelloModuleWorkerExtensionVersion);
    append_u16(payload, 0);
    append_u32(payload, ext.tail_timeout_ms);
    append_u32(payload, ext.max_active_tails);
    append_u16(payload, static_cast<uint16_t>(ext.binding_env_entries.size()));
    for (size_t i = 0; i < ext.binding_env_entries.size(); ++i) {
        const std::string& binding_id = ext.binding_env_entries[i].first;
        const std::string& env_name = ext.binding_env_entries[i].second;
        if (!append_string16(payload, reinterpret_cast<const uint8_t*>(binding_id.data()),
                             binding_id.size()) ||
            !append_string16(payload, reinterpret_cast<const uint8_t*>(env_name.data()),
                             env_name.size())) {
            payload->resize(saved);
            return false;
        }
    }
    return true;
}

bool decode_hello_module_worker_extension(const uint8_t* data, size_t size,
                                          ModuleWorkerHelloExtension* out, size_t* consumed_out,
                                          std::string* error) {
    if (!data || !out || size < 4) {
        return reject_payload(error, "invalid module worker hello extension");
    }
    const uint8_t* cursor = data;
    const uint8_t* end = data + size;
    uint32_t ext_size = 0;
    if (!read_u32(&cursor, end, &ext_size) || ext_size < 14 ||
        ext_size > kMaxModuleWorkerHelloExtBytes || static_cast<size_t>(end - cursor) < ext_size) {
        return reject_payload(error, "invalid module worker hello extension size");
    }
    const uint8_t* body_end = cursor + ext_size;
    uint16_t ext_version = 0;
    uint16_t reserved16 = 0;
    uint32_t tail_timeout_ms = 0;
    uint32_t max_active_tails = 0;
    uint16_t binding_env_count = 0;
    if (!read_u16(&cursor, body_end, &ext_version) || !read_u16(&cursor, body_end, &reserved16) ||
        !read_u32(&cursor, body_end, &tail_timeout_ms) ||
        !read_u32(&cursor, body_end, &max_active_tails) ||
        !read_u16(&cursor, body_end, &binding_env_count) ||
        ext_version != kHelloModuleWorkerExtensionVersion || reserved16 != 0 ||
        tail_timeout_ms > kMaxModuleWorkerTailTimeoutMs || max_active_tails == 0 ||
        max_active_tails > kMaxModuleWorkerActiveTails ||
        binding_env_count > kMaxModuleWorkerBindingEnvEntries) {
        return reject_payload(error, "invalid module worker hello extension header");
    }
    ModuleWorkerHelloExtension decoded;
    decoded.tail_timeout_ms = tail_timeout_ms;
    decoded.max_active_tails = max_active_tails;
    decoded.binding_env_entries.reserve(binding_env_count);
    std::vector<std::string> seen_env_names;
    seen_env_names.reserve(binding_env_count);
    for (uint16_t i = 0; i < binding_env_count; ++i) {
        std::string binding_id;
        std::string env_name;
        if (!read_string16(&cursor, body_end, &binding_id) ||
            !read_string16(&cursor, body_end, &env_name) ||
            !valid_module_worker_binding_id(binding_id) ||
            !valid_module_worker_env_name(env_name)) {
            return reject_payload(error, "invalid module worker binding env entry");
        }
        if (i > 0 && !(decoded.binding_env_entries[i - 1].first < binding_id)) {
            return reject_payload(error, "duplicate or unsorted module worker binding id");
        }
        if (std::find(seen_env_names.begin(), seen_env_names.end(), env_name) !=
            seen_env_names.end()) {
            return reject_payload(error, "duplicate module worker binding env name");
        }
        seen_env_names.push_back(env_name);
        decoded.binding_env_entries.emplace_back(std::move(binding_id), std::move(env_name));
    }
    if (cursor != body_end) {
        return reject_payload(error, "trailing bytes in module worker hello extension");
    }
    *out = std::move(decoded);
    if (consumed_out) {
        *consumed_out = static_cast<size_t>(body_end - data);
    }
    return true;
}

bool encode_tail_lifecycle(const TailLifecyclePayload& in, std::vector<uint8_t>* out) {
    if (!out || in.event_kind < kTailEntered || in.event_kind > kTailCancelled ||
        in.rejected_count > in.settled_count) {
        return false;
    }
    if (in.event_kind == kTailEntered &&
        (in.active_tails_total == 0 || in.settled_count != 0 || in.rejected_count != 0)) {
        return false;
    }
    out->clear();
    out->reserve(kTailLifecyclePayloadSize);
    out->push_back(in.event_kind);
    out->push_back(0);
    out->push_back(0);
    out->push_back(0);
    append_u32(out, in.active_tails_total);
    append_u32(out, in.settled_count);
    append_u32(out, in.rejected_count);
    return true;
}

bool decode_tail_lifecycle(const uint8_t* data, size_t size, TailLifecyclePayload* out,
                           std::string* error) {
    if (!data || !out || size != kTailLifecyclePayloadSize) {
        return reject_payload(error, "invalid tail lifecycle payload size");
    }
    const uint8_t kind = data[0];
    if (kind < kTailEntered || kind > kTailCancelled || data[1] != 0 || data[2] != 0 ||
        data[3] != 0) {
        return reject_payload(error, "invalid tail lifecycle header");
    }
    const uint32_t active_tails_total = load_u32(data + 4);
    const uint32_t settled_count = load_u32(data + 8);
    const uint32_t rejected_count = load_u32(data + 12);
    if (rejected_count > settled_count) {
        return reject_payload(error, "invalid tail lifecycle counts");
    }
    if (kind == kTailEntered &&
        (active_tails_total == 0 || settled_count != 0 || rejected_count != 0)) {
        return reject_payload(error, "invalid tail entered payload");
    }
    out->event_kind = kind;
    out->active_tails_total = active_tails_total;
    out->settled_count = settled_count;
    out->rejected_count = rejected_count;
    return true;
}

} // namespace protocol
} // namespace workerlet
