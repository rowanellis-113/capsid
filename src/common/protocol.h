#ifndef WORKERLET_PROTOCOL_H
#define WORKERLET_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <utility>
#include <vector>

namespace workerlet {
namespace protocol {

static const uint32_t kMagic = 0x43545257u;
static const uint16_t kVersion = 4;
static const size_t kHeaderSize = 24;
static const size_t kHelloFixedPayloadSize = 116;
static const uint32_t kMaxPayloadSize = 64u * 1024u;
static const uint32_t kMaxFixedBodySize = 4u * 1024u;
static const size_t kMaxBufferedBytes = 4u * 1024u * 1024u;
static const uint32_t kFlagStart = 1u;
static const uint32_t kFlagEnd = 2u;
static const uint32_t kFlagBundleName = 4u;
static const uint32_t kFlagTrustedBytecode = 8u;
// RequestHead flag: request has no body (GET/HEAD). The worker skips the
// initial request-direction credit and marks request_ended immediately,
// saving one frame per bodyless request.
static const uint32_t kFlagRequestEnd = 16u;
// ResponseHead flag: js_response_final knows a small complete body already
// covered by the request's response credit and records its exact byte length
// in the four bytes after the status code. Hosts reserve at most
// kMaxFixedBodySize and use one fixed-length HTTP write; larger, credit-bound,
// or streamed responses keep flags == 0 and the original pipelined sequence.
static const uint32_t kFlagResponseFixedBody = 1u;
// LOG flag: payload uses the authenticated Binding-log v1 envelope. User
// JavaScript cannot choose frame flags, so it cannot forge Binding metadata.
static const uint32_t kFlagBindingLog = 1u;
static const uint32_t kErrorFlagTimeout = 1u;
static const uint32_t kReadySandboxFeatureMask = (1u << 14) - 1u;
// ---- v4 flags (flag namespaces stay per frame type) ----
// kChannelData: message payload is text (workerd WebSocket semantics).
static const uint32_t kFlagChanText = 4u;
// kRequestHead (v4): the request carries an accepted-pending Upgrade.
static const uint32_t kFlagRequestUpgrade = 32u;
// kResponseHead (v4): status 101 accept; payload carries channel_id.
static const uint32_t kFlagResponseUpgrade = 32u;
// Hello v4 appends a capability tail to the variable-length
// startup-config payload: u32 capabilities + u32 reserved. Validation
// reads the last 8 bytes.
static const size_t kHelloV4TailSize = 8;
static const uint32_t kCapDuplexChannel = 1u;
static const uint32_t kCapUpgrade = 2u;
static const uint32_t kCapHalfClose = 4u;
// A2 amendment (v4.1): channel payloads §3.6 of the contract; every
// channel feature requires it, and announcing it requires
// CAP_DUPLEX_CHANNEL.
static const uint32_t kCapChannelLayoutA2 = 8u;
// v4.2: result and terminal acknowledgements make the two independent
// IPC directions safe to cancel. Requires DUPLEX + A2.
static const uint32_t kCapChannelConfirm = 16u;
// Atomic WebSocket Close followed by transport termination. Requires CONFIRM.
static const uint32_t kCapChannelCloseFinal = 32u;
// Optional HTTP metadata for outbound Upgrade fetch. Legacy OPEN/ACCEPT
// payloads remain exact; the extension requires UPGRADE + CONFIRM + CLOSE_FINAL.
static const uint32_t kCapFetchUpgrade = 64u;
// Optional retained incoming I/O owners after their transport has retired.
// Requires UPGRADE + CONFIRM; legacy peers never receive lifetime frames.
static const uint32_t kCapConnectionLifetime = 128u;
// Dev-only single-worker CDP inspector (v0.5.0, docs/design/debugger/single-worker-cdp.md §7.3).
// Never exposed through public C ABI v8 workerlet_protocol_options; negotiated only internally by
// LocalDevHost when --inspect* is enabled.
static const uint32_t kCapInspector = 256u;
// Native Module Worker runtime (v0.5.0, docs/design/runtime/module-worker-runtime.md §5.1).
static const uint32_t kCapModuleWorker = 512u;
// Internal HELLO extension, a single u64 after the optional module payload.
// A physical memory budget is independent of the process address-space guard.
static const uint32_t kCapWorkerMemory = 1u << 10;
// Node.js compatibility layer (v0.7.0, User Runtime only).
static const uint32_t kCapNodejsCompat = 1u << 11;
// Explicit legacy Service Worker syntax (v0.7.0, User Runtime only).
static const uint32_t kCapServiceWorker = 1u << 12;
static const uint32_t kPublicCapabilitiesKnownMask =
    kCapDuplexChannel | kCapUpgrade | kCapHalfClose | kCapChannelLayoutA2 | kCapChannelConfirm |
    kCapChannelCloseFinal | kCapFetchUpgrade | kCapConnectionLifetime | kCapModuleWorker |
    kCapNodejsCompat | kCapServiceWorker;
static const uint32_t kCapabilitiesKnownMask =
    kPublicCapabilitiesKnownMask | kCapInspector | kCapWorkerMemory;
// true iff the bitset satisfies the A2 dependency closure (§1.2).
bool capabilities_satisfy_closure(uint32_t capabilities);

// ---- A2 limits extension (contract §1.2.1) ----
// extension_size field value AND the bytes it counts (version..
// per_channel_queue_bytes); the size field itself adds 4, so the
// extension block totals kHelloA2ExtensionTotalSize.
static const uint32_t kHelloA2ExtensionBodySize = 48;
static const size_t kHelloA2ExtensionTotalSize = 52;
static const uint16_t kHelloA2ExtensionVersion = 1;
struct ChannelLimits {
    // Deployment defaults (implementation design §5); spawn options
    // and the Hello extension override within the frozen bounds.
    uint32_t max_channels = 128;
    uint64_t max_message_bytes = 1024u * 1024u;
    uint64_t reassembly_budget_bytes = 16u * 1024u * 1024u;
    uint64_t send_budget_bytes = 16u * 1024u * 1024u;
    uint32_t close_timeout_ms = 5000;
    uint32_t dial_timeout_ms = 10000;
    uint32_t idle_timeout_ms = 0;
    uint32_t per_channel_queue_bytes = 4u * 1024u * 1024u;
};
// Frozen bounds; any violation is "invalid hello extension".
bool validate_channel_limits(const ChannelLimits& limits);

// ---- A2 channel payloads (contract §3.2) ----
static const size_t kMaxUrlBytes = 2048;
static const size_t kMaxProtocolBytes = 256;
static const size_t kMaxProtocolCount = 64;
static const size_t kMaxDiagnosticBytes = 256;
static const size_t kMaxCloseReasonBytes = 123;
static const uint64_t kMinMessageBytes = 1024;
static const uint64_t kMaxMessageBytes = 64u * 1024u * 1024u;
static const uint64_t kInitialChannelCredit = 65536;

enum ChannelOwnerKind {
    kOwnerHandshake = 0,
    kOwnerDuplexConnection = 1,
    kOwnerRequest = 2,
    kOwnerResponseStream = 3,
    kOwnerStandalone = 4,
    kOwnerTailTask = 5
};
enum ChannelKindCode {
    kChannelKindWebSocket = 0,
    kChannelKindFetchUpgrade = 1,
    // Registry-only result of a non-101 Upgrade fetch. Never legal in OPEN.
    kChannelKindHttpBody = 2
};

static const size_t kMaxChannelHttpHeaders = 128;
static const size_t kMaxChannelHttpHeaderBytes = 48u * 1024u;
static const size_t kMaxChannelHttpStatusTextBytes = 1024;
enum FetchUpgradeRedirect {
    kFetchRedirectFollow = 0,
    kFetchRedirectManual = 1,
    kFetchRedirectError = 2
};
// Header names are HTTP tokens; values are raw ByteString octets. Preserve
// order and duplicates, including separate Set-Cookie fields. HTTP bodies
// travel in credit-controlled DATA after ACCEPT, never in this metadata.
struct FetchUpgradeRequest {
    uint8_t redirect = kFetchRedirectFollow;
    std::vector<std::pair<std::string, std::string>> headers;
};
struct FetchUpgradeResponse {
    uint16_t status = 0;
    bool redirected = false;
    std::string status_text;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
};
enum ChannelCloseKind {
    kCloseInitiated = 0,
    kCloseObserved = 1,
    kCloseTransport = 2,
    kCloseFinal = 3
};
static const uint8_t kCloseFlagCodePresent = 1;
enum ChannelCancelReason {
    kCancelLocal = 0,
    kCancelDisconnect = 1,
    kCancelTimeout = 2,
    kCancelShutdown = 3,
    kCancelResourceLimits = 4,
    kCancelProtocolViolation = 5
};

struct ChannelOpenPayload {
    uint32_t channel_id = 0; // 0: dial request
    uint64_t dial_id = 0;    // nonzero for dials
    uint8_t owner_kind = 0;
    uint8_t channel_kind = 0;
    uint64_t owner_request_id = 0;
    uint64_t max_message_bytes = 0;
    std::string url;
    std::vector<std::string> protocols;
    FetchUpgradeRequest http_request;
};
struct ChannelAcceptPayload {
    uint64_t dial_id = 0;
    uint32_t channel_id = 0; // assigned, nonzero
    uint64_t accepted_max_message_bytes = 0;
    std::string selected_protocol; // may be empty
    bool has_http_response = false;
    FetchUpgradeResponse http_response;
};
struct ChannelRejectPayload {
    uint64_t dial_id = 0;
    uint32_t channel_id = 0; // 0 until assigned
    uint32_t reason_code = 0;
    std::string diagnostic;
};
struct ChannelCreditPayload {
    uint32_t channel_id = 0;
    uint64_t credit = 0;
};
struct ChannelClosePayload {
    uint32_t channel_id = 0;
    uint8_t close_kind = 0;
    uint8_t flags = 0;
    uint16_t code = 0;
    std::string reason;
};
struct ChannelCancelPayload {
    uint32_t channel_id = 0;
    uint32_t terminal_reason = 0;
    // Only the negotiated 16-byte pending-dial form carries this field.
    // Assigned-channel CANCEL keeps its original 8-byte encoding.
    uint64_t dial_id = 0;
};
enum ChannelAckKind { kAckDialResult = 0, kAckCancel = 1, kAckTransportClose = 2 };
struct ChannelAckPayload {
    uint32_t channel_id = 0;
    uint64_t dial_id = 0;
    uint32_t kind = kAckDialResult;
};
struct ConnectionLifetimePayload {
    uint32_t channel_id = 0;
    uint32_t retained = 0;
};
// Upgrade tails ride RequestHead/ResponseHead payloads (contract §2).
struct UpgradeTail {
    uint32_t channel_id = 0;
    uint64_t max_message_bytes = 0;
};

// Encode/decode pairs. Decoders are strict: any grammar violation
// (contract §3.2 bounds, §3.6 close matrix) returns false and sets
// *error to the exact contract string.
bool encode_channel_open(const ChannelOpenPayload& in, std::vector<uint8_t>* out,
                         uint32_t capabilities = 0);
bool decode_channel_open(const uint8_t* data, size_t size, ChannelOpenPayload* out,
                         std::string* error, uint32_t capabilities = 0);
bool encode_channel_accept(const ChannelAcceptPayload& in, std::vector<uint8_t>* out,
                           uint32_t capabilities = 0);
bool decode_channel_accept(const uint8_t* data, size_t size, ChannelAcceptPayload* out,
                           std::string* error, uint32_t capabilities = 0);
bool encode_channel_reject(const ChannelRejectPayload& in, std::vector<uint8_t>* out);
bool decode_channel_reject(const uint8_t* data, size_t size, ChannelRejectPayload* out,
                           std::string* error);
bool encode_channel_credit(const ChannelCreditPayload& in, std::vector<uint8_t>* out);
bool decode_channel_credit(const uint8_t* data, size_t size, ChannelCreditPayload* out,
                           std::string* error);
bool encode_channel_close(const ChannelClosePayload& in, std::vector<uint8_t>* out);
bool decode_channel_close(const uint8_t* data, size_t size, ChannelClosePayload* out,
                          std::string* error);
bool encode_channel_cancel(const ChannelCancelPayload& in, std::vector<uint8_t>* out);
bool decode_channel_cancel(const uint8_t* data, size_t size, ChannelCancelPayload* out,
                           std::string* error);
bool encode_channel_ack(const ChannelAckPayload& in, std::vector<uint8_t>* out);
bool decode_channel_ack(const uint8_t* data, size_t size, ChannelAckPayload* out,
                        std::string* error);
bool encode_connection_lifetime(const ConnectionLifetimePayload& in, std::vector<uint8_t>* out);
bool decode_connection_lifetime(const uint8_t* data, size_t size, ConnectionLifetimePayload* out,
                                std::string* error);
// APPEND semantics: the tail follows existing payload bytes (e.g. a
// ResponseHead status prefix); start from an empty vector for a
// standalone tail.
bool encode_upgrade_tail(const UpgradeTail& in, std::vector<uint8_t>* out);
bool decode_upgrade_tail(const uint8_t* data, size_t size, UpgradeTail* out, std::string* error);
// DATA prefix: first payload bytes are the u32 channel id.
bool decode_channel_data_id(const uint8_t* data, size_t size, uint32_t* channel_id,
                            std::string* error);
// A2 limits extension append/decode relative to a composed Hello
// payload (startup bytes already present; tail appended after).
bool append_hello_a2_extension(std::vector<uint8_t>* payload, const ChannelLimits& limits);
bool decode_hello_a2_extension(const uint8_t* data, size_t size, ChannelLimits* out,
                               std::string* error);

// ---- Native Module Worker Hello extension & kTailLifecycle (module-worker-runtime.md §5.2/§5.3) ----
static const uint16_t kHelloModuleWorkerExtensionVersion = 1;
static const size_t kMaxModuleWorkerHelloExtBytes = 8192;
static const size_t kMaxModuleWorkerBindingEnvEntries = 64;
static const uint32_t kMaxModuleWorkerTailTimeoutMs = 30000;
static const uint32_t kMaxModuleWorkerActiveTails = 1024;
static const size_t kTailLifecyclePayloadSize = 16;

struct ModuleWorkerHelloExtension {
    uint32_t tail_timeout_ms = 30000;
    uint32_t max_active_tails = 128;
    // Sparse explicit alias list (binding_id -> env_name), sorted ascending by binding_id.
    std::vector<std::pair<std::string, std::string>> binding_env_entries;
};

enum TailLifecycleKind : uint8_t {
    kTailEntered = 1,
    kTailCompleted = 2,
    kTailTimedOut = 3,
    kTailCancelled = 4
};

struct TailLifecyclePayload {
    uint8_t event_kind = 0;
    uint32_t active_tails_total = 0;
    uint32_t settled_count = 0;
    uint32_t rejected_count = 0;
};

bool valid_module_worker_binding_id(const std::string& value);
bool valid_module_worker_env_name(const std::string& value);
size_t hello_module_worker_extension_body_size(const ModuleWorkerHelloExtension& ext);
bool append_hello_module_worker_extension(std::vector<uint8_t>* payload,
                                          const ModuleWorkerHelloExtension& ext);
bool decode_hello_module_worker_extension(const uint8_t* data, size_t size,
                                          ModuleWorkerHelloExtension* out, size_t* consumed_out,
                                          std::string* error);
bool encode_tail_lifecycle(const TailLifecyclePayload& in, std::vector<uint8_t>* out);
bool decode_tail_lifecycle(const uint8_t* data, size_t size, TailLifecyclePayload* out,
                           std::string* error);
// RFC 6455 §7.4.1 sendable close code set shared by kinds 0/1.
bool is_sendable_close_code(uint16_t code);

enum FrameType {
    kHello = 1,
    kLoadBundle = 2,
    kReady = 3,
    kRequestHead = 4,
    kRequestBody = 5,
    kRequestEnd = 6,
    kResponseHead = 7,
    kResponseBody = 8,
    kResponseEnd = 9,
    kWindowUpdate = 10,
    kCancel = 11,
    kLog = 12,
    kError = 13,
    kShutdown = 14,
    kAudit = 15,
    kMemoryMetricsRequest = 16,
    kMemoryMetricsResponse = 17,
    // Binding v1 (§6): descriptor + source blob chunks between HELLO and
    // LOAD_BUNDLE. Chunking mirrors kLoadBundle (start/end flags).
    kLoadBinding = 18,
    // ---- FetchRPC v4 duplex channels (docs/reference/fetchrpc-v4.md §3) ----
    // Host-assigned u32 channel ids; independent per-direction byte
    // credits; ownership fixed at open drives cleanup.
    kChannelOpen = 19,
    kChannelAccept = 20,
    kChannelReject = 21,
    kChannelData = 22,
    kChannelCredit = 23,
    kChannelHalfClose = 24,
    kChannelClose = 25,
    kChannelCancel = 26,
    kChannelAck = 27,
    kConnectionLifetime = 28,
    // ---- FetchRPC v4 single-worker CDP inspector (docs/design/debugger/single-worker-cdp.md §7.3) ----
    kInspectorConfig = 29,
    kInspectorControl = 30,
    kInspectorMessage = 31,
    // ---- FetchRPC v4 native Module Worker tail lifecycle (docs/design/runtime/module-worker-runtime.md §5.3) ----
    kTailLifecycle = 32
};

// ---- Inspector wire payloads (single-worker-cdp.md §7.3) ----
static const size_t kInspectorMaxFilterCount = 64;
static const size_t kInspectorMaxIdBytes = 128;
static const size_t kInspectorUuidLen = 36;
static const size_t kInspectorMaxCloseReasonBytes = 123;
static const size_t kInspectorMinMessagePayloadBytes = 5;
static const size_t kInspectorMaxMessageSliceBytes = kMaxPayloadSize - 4;

enum InspectorAppMode : uint8_t {
    kInspectorAppRun = 1,
    kInspectorAppBrk = 2,
    kInspectorAppWait = 3
};

enum InspectorControlOp : uint8_t {
    kInspectorOpClientConnected = 1,
    kInspectorOpClientDisconnected = 2,
    kInspectorOpPauseInterrupt = 3,
    kInspectorOpTerminateInterrupt = 4,
    kInspectorOpShutdownPrepare = 5,
    kInspectorOpTargetRegistered = 10,
    kInspectorOpPauseStateChanged = 11,
    kInspectorOpInspectorReady = 12,
    kInspectorOpRequestTargetDisconnect = 13,
    kInspectorOpRuntimeConsumptionAck = 14,
    kInspectorOpRequestTerminated = 15
};

enum InspectorTargetKind : uint8_t { kInspectorTargetApp = 0, kInspectorTargetBinding = 1 };

enum InspectorPauseState : uint8_t {
    kInspectorStateRunning = 0,
    kInspectorStateWaiting = 1,
    kInspectorStatePaused = 2
};

struct InspectorConfigPayload {
    uint8_t app_mode = kInspectorAppRun;
    uint8_t all_bindings = 0;
    std::string brk_binding_id;
    std::vector<std::string> binding_filter;
};

struct InspectorControlPayload {
    uint8_t op = 0;
    uint32_t conn_seq = 0;
    uint8_t target_kind = 0;
    std::string target_name;
    std::string target_uuid;
    uint8_t pause_state = 0;
    uint32_t confirmed_capabilities = 0;
    uint16_t ws_close_code = 0;
    std::string disconnect_reason;
    uint64_t cumulative_consumed_bytes = 0;
    uint64_t cumulative_consumed_frames = 0;
    uint64_t terminated_request_id = 0;
};

bool is_valid_utf8(const uint8_t* data, size_t size);
bool is_valid_uuid_v4(const std::string& uuid);
bool encode_inspector_config(const InspectorConfigPayload& in, std::vector<uint8_t>* out);
bool decode_inspector_config(const uint8_t* data, size_t size, InspectorConfigPayload* out,
                             std::string* error);
bool encode_inspector_control(const InspectorControlPayload& in, std::vector<uint8_t>* out);
bool decode_inspector_control(const uint8_t* data, size_t size, InspectorControlPayload* out,
                              std::string* error);
bool encode_inspector_message(uint32_t conn_seq, const uint8_t* slice, size_t slice_size,
                              std::vector<uint8_t>* out);
bool decode_inspector_message_view(const uint8_t* data, size_t size, uint32_t* conn_seq,
                                   const uint8_t** slice_data, size_t* slice_size,
                                   std::string* error);

struct Frame {
    uint16_t type = 0;
    uint32_t flags = 0;
    uint64_t request_id = 0;
    uint16_t version = kVersion;
    // The C++11 count/value/allocator overload keeps Debug STL allocation
    // throwable and the frame empty, even without guaranteed elision.
    std::vector<uint8_t> payload{0, uint8_t{0}, std::allocator<uint8_t>{}};
};

enum ParseResult { kParseNeedMore, kParseFrame, kParseError };

class Parser {
  public:
    enum : size_t {
        kMinReadWindow = 8u * 1024u,
        kMaxReadWindow = 64u * 1024u,
        kSteadyStateCapacity = 16u * 1024u,
        kHighWatermarkCapacity = 128u * 1024u,
    };

    Parser();

    bool append(const uint8_t* data, size_t size);
    // Adaptive socket read window: starts at 8 KiB, scales up to 64 KiB when
    // reads fill the granted window or when an incomplete frame header
    // announces a larger payload, and eases back down on small steady traffic.
    size_t recommended_read_size() const noexcept;
    // Zero-copy socket read helpers: prepare_write returns a writable tail
    // inside buffer_ bounded by kMaxBufferedBytes, and commit_write publishes
    // the bytes actually read into that tail.
    uint8_t* prepare_write(size_t max_bytes, size_t* available_out);
    void commit_write(size_t written);
    // One-shot startup compaction (call only when no next_view() payload slice
    // is borrowed): reclaims large startup frame peaks (e.g. kLoadBundle) and
    // resets the adaptive read window to kMinReadWindow.
    void compact_after_startup();
    ParseResult next(Frame* frame);
    ParseResult next(Frame* frame, std::vector<uint8_t>* payload);
    // Zero-copy parse: *payload_data borrows from buffer_ until the next
    // append(), prepare_write(), compact_after_startup(), next(), or
    // next_view() call.
    ParseResult next_view(Frame* frame, const uint8_t** payload_data, size_t* payload_size);
    size_t buffered_bytes() const noexcept { return end_ - offset_; }
    size_t buffer_capacity() const noexcept { return buffer_.capacity(); }
    const std::string& error() const { return error_; }

  private:
    ParseResult peek_frame(Frame* frame, const uint8_t** payload_data, size_t* payload_size,
                           size_t* frame_size_out);

    std::vector<uint8_t> buffer_;
    size_t offset_;
    size_t end_;
    size_t read_window_;
    size_t last_grant_;
    std::string error_;
};

struct PayloadSpan {
    const uint8_t* data;
    size_t size;
};

bool encode(const Frame& frame, std::vector<uint8_t>* output);
// Encodes with an explicit wire version (v4 channel frames). Type and
// flag validity are checked against that version.
bool encode_versioned(uint16_t version, const Frame& frame, std::vector<uint8_t>* output);
bool append_encoded(uint16_t type, uint32_t flags, uint64_t request_id, const uint8_t* payload,
                    size_t payload_size, std::vector<uint8_t>* output);
// Append-semantics twin with an explicit wire version (v4 channel
// frames); preserves any prefix already in output.
bool append_encoded_versioned(uint16_t version, uint16_t type, uint32_t flags, uint64_t request_id,
                              const uint8_t* payload, size_t payload_size,
                              std::vector<uint8_t>* output);
bool append_encoded_scatter_versioned(uint16_t version, uint16_t type, uint32_t flags,
                                      uint64_t request_id, const PayloadSpan* spans,
                                      size_t span_count, size_t total_payload_size,
                                      std::vector<uint8_t>* output);

// Direct little-endian loads at an address (bounds belong to the
// caller); used by tail readers that index from a frame payload end.
uint16_t load_u16_at(const uint8_t* input);
uint32_t load_u32_at(const uint8_t* input);
// Validate the complete response or request head prefix before reading the appended A2
// tail. This prevents tail-only fixtures from standing in for real heads.
bool decode_upgrade_head(const Frame& frame, UpgradeTail* tail, std::string* error);
inline void store_u16(uint8_t* dst, uint16_t value) noexcept {
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
}

inline void store_u32(uint8_t* dst, uint32_t value) noexcept {
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
    dst[2] = static_cast<uint8_t>(value >> 16);
    dst[3] = static_cast<uint8_t>(value >> 24);
}

inline void store_u64(uint8_t* dst, uint64_t value) noexcept {
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
    dst[2] = static_cast<uint8_t>(value >> 16);
    dst[3] = static_cast<uint8_t>(value >> 24);
    dst[4] = static_cast<uint8_t>(value >> 32);
    dst[5] = static_cast<uint8_t>(value >> 40);
    dst[6] = static_cast<uint8_t>(value >> 48);
    dst[7] = static_cast<uint8_t>(value >> 56);
}

inline void store_frame_header(uint8_t* dst, uint16_t version, uint16_t type, uint32_t flags,
                               uint64_t request_id, uint32_t payload_size) noexcept {
    store_u32(dst, kMagic);
    store_u16(dst + 4, version);
    store_u16(dst + 6, type);
    store_u32(dst + 8, flags);
    store_u64(dst + 12, request_id);
    store_u32(dst + 20, payload_size);
}

void append_u16(std::vector<uint8_t>* output, uint16_t value);
void append_u32(std::vector<uint8_t>* output, uint32_t value);
void append_u64(std::vector<uint8_t>* output, uint64_t value);
bool read_u16(const uint8_t** cursor, const uint8_t* end, uint16_t* value);
bool read_u32(const uint8_t** cursor, const uint8_t* end, uint32_t* value);
bool read_u64(const uint8_t** cursor, const uint8_t* end, uint64_t* value);

// Overflow-checked length-prefixed wire byte-string helpers.
bool append_string16(std::vector<uint8_t>* output, const uint8_t* data, size_t size);
bool append_string32(std::vector<uint8_t>* output, const uint8_t* data, size_t size);
bool read_string16(const uint8_t** cursor, const uint8_t* end, std::string* value);
bool read_string32(const uint8_t** cursor, const uint8_t* end, std::string* value);

} // namespace protocol
} // namespace workerlet

#endif
