// Fake worker-side IPC peer for the channel ABI tests (GLM T07).
//
// Spawned through workerlet_worker_spawn_ex with worker_path pointing at
// this binary: the client treats it as a worker process. The peer
// speaks the worker side of FetchRPC v4 from fd argv[1], drives a
// scenario from explicit test-only argv, and appends one hex line per
// received frame (type, flags, request_id, payload) to the file named
// by --test-log so the test can assert exact wire bytes. No ambient settings
// are inherited across the production spawn boundary.
#include "build_identity.h"
#include "common/protocol.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

int ipc_fd = -1;
std::string log_path;
FILE* log_file = nullptr;

void log_frame(const workerlet::protocol::Frame& frame) {
    if (log_file == nullptr) {
        return;
    }
    std::fprintf(log_file, "type=%u flags=%u rid=%llu payload=", frame.type, frame.flags,
                 static_cast<unsigned long long>(frame.request_id));
    for (size_t i = 0; i < frame.payload.size(); ++i) {
        std::fprintf(log_file, "%02x", frame.payload[i]);
    }
    std::fprintf(log_file, "\n");
    std::fflush(log_file);
}

void send_frame(uint16_t type, uint32_t flags, uint64_t request_id,
                const std::vector<uint8_t>& payload) {
    workerlet::protocol::Frame frame;
    frame.type = type;
    frame.flags = flags;
    frame.request_id = request_id;
    frame.version = workerlet::protocol::kVersion;
    frame.payload = payload;
    std::vector<uint8_t> wire;
    if (!workerlet::protocol::encode_versioned(4, frame, &wire)) {
        _exit(3);
    }
    size_t written = 0;
    while (written < wire.size()) {
        const ssize_t n = write(ipc_fd, wire.data() + written, wire.size() - written);
        if (n <= 0) {
            _exit(4);
        }
        written += static_cast<size_t>(n);
    }
}

void send_ready(uint32_t caps) {
    // Emit the real 71-byte compatibility id + 8-byte v4 capability tail.
    const std::string compat(WORKERLET_BUILD_COMPATIBILITY_ID);
    std::vector<uint8_t> payload(compat.begin(), compat.end());
    workerlet::protocol::append_u32(&payload, caps);
    workerlet::protocol::append_u32(&payload, 0);
    send_frame(workerlet::protocol::kReady, 0, 0, payload);
}

bool read_exact(size_t count, std::vector<uint8_t>* out) {
    out->resize(count);
    size_t got = 0;
    while (got < count) {
        const ssize_t n = read(ipc_fd, out->data() + got, count - got);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

// Reads one frame (blocking). Returns false on EOF/error.
bool read_frame(workerlet::protocol::Frame* frame) {
    std::vector<uint8_t> header;
    if (!read_exact(workerlet::protocol::kHeaderSize, &header)) {
        return false;
    }
    const uint32_t payload_size = workerlet::protocol::load_u32_at(header.data() + 20);
    std::vector<uint8_t> payload;
    if (payload_size > 0 && !read_exact(payload_size, &payload)) {
        return false;
    }
    frame->type = workerlet::protocol::load_u16_at(header.data() + 6);
    frame->flags = workerlet::protocol::load_u32_at(header.data() + 8);
    frame->request_id = workerlet::protocol::load_u32_at(header.data() + 12) |
                        static_cast<uint64_t>(workerlet::protocol::load_u32_at(header.data() + 16))
                            << 32;
    frame->version = workerlet::protocol::load_u16_at(header.data() + 4);
    frame->payload = payload;
    return true;
}

void send_dial(uint64_t dial_id, const char* url) {
    workerlet::protocol::ChannelOpenPayload open;
    open.channel_id = 0;
    open.dial_id = dial_id;
    open.owner_kind = workerlet::protocol::kOwnerStandalone;
    open.channel_kind = workerlet::protocol::kChannelKindWebSocket;
    open.max_message_bytes = 1024u * 1024u;
    open.url = url;
    open.protocols.push_back("chat");
    std::vector<uint8_t> payload;
    if (!workerlet::protocol::encode_channel_open(open, &payload)) {
        _exit(5);
    }
    send_frame(workerlet::protocol::kChannelOpen, 0, 0, payload);
}

} // namespace

int main(int argc, char** argv) {
    // The test's private launcher supplies fixture configuration explicitly.
    // The real spawn still supplies --ipc-fd and clears the parent environment.
    std::string early_mode;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--ipc-fd") == 0)
            ipc_fd = std::atoi(argv[++i]);
        else if (strcmp(argv[i], "--test-scenario") == 0)
            early_mode = argv[++i];
        else if (strcmp(argv[i], "--test-log") == 0)
            log_path = argv[++i];
    }
    if (ipc_fd < 0 || early_mode.empty() || log_path.empty())
        return 2;
    if (std::getenv("WORKERLET_FAKE_PEER_SCENARIO") || std::getenv("WORKERLET_FAKE_PEER_LOG"))
        return 3;
    log_file = std::fopen(log_path.c_str(), "w");
    if (!log_file)
        return 4;

    workerlet::protocol::Frame frame;
    const bool hello_ok = read_frame(&frame) && frame.type == workerlet::protocol::kHello &&
                          frame.version == workerlet::protocol::kVersion;
    if (!hello_ok) {
        _exit(6);
    }
    log_frame(frame);
    // HELLO payload: [startup][A2 ext when announced][tail]; the tail
    // carries the negotiated host capabilities.
    const uint32_t caps =
        workerlet::protocol::load_u32_at(frame.payload.data() + frame.payload.size() - 8);

    const std::string mode = early_mode;
    if (mode == "ready-bad-caps") {
        send_ready(1u << 13); // unknown bit -> client protocol error
        pause();
        return 0;
    }
    if (mode == "ready-short") {
        std::vector<uint8_t> payload(5, 0);
        send_frame(workerlet::protocol::kReady, 0, 0, payload);
        pause();
        return 0;
    }
    if (mode == "ready-a2-without-duplex") {
        // closure violation on the READY tail
        send_ready(workerlet::protocol::kCapChannelLayoutA2);
        pause();
        return 0;
    }

    const uint32_t full = workerlet::protocol::kCapChannelLayoutA2 |
                          workerlet::protocol::kCapDuplexChannel |
                          workerlet::protocol::kCapUpgrade | workerlet::protocol::kCapHalfClose;
    const bool confirm = mode == "confirm-pending" || mode == "confirm-crossed";
    send_ready(
        mode == "no-channels" ? 0 : full | (confirm ? workerlet::protocol::kCapChannelConfirm : 0));
    // mirror the host's own announcement so the effective set is the
    // intersection the test expects
    (void)caps;

    if (mode == "dial-flow" || mode == "queue-flow" || confirm) {
        send_dial(41, "wss://peer.test/echo");
    }
    if (mode == "confirm-pending") {
        workerlet::protocol::ChannelCancelPayload cancel;
        cancel.dial_id = 41;
        std::vector<uint8_t> payload;
        if (!workerlet::protocol::encode_channel_cancel(cancel, &payload))
            _exit(11);
        send_frame(workerlet::protocol::kChannelCancel, 0, 0, payload);
    }

    while (read_frame(&frame)) {
        log_frame(frame);
        if (mode == "confirm-crossed" && frame.type == workerlet::protocol::kChannelAccept) {
            workerlet::protocol::ChannelAckPayload ack;
            ack.channel_id = 1;
            ack.dial_id = 41;
            std::vector<uint8_t> payload;
            if (!workerlet::protocol::encode_channel_ack(ack, &payload))
                _exit(11);
            send_frame(workerlet::protocol::kChannelAck, 0, 0, payload);
            payload.clear();
            workerlet::protocol::append_u32(&payload, 1);
            payload.push_back('x');
            send_frame(workerlet::protocol::kChannelData, 3, 0, payload);
            workerlet::protocol::ChannelCancelPayload cancel;
            cancel.channel_id = 1;
            if (!workerlet::protocol::encode_channel_cancel(cancel, &payload))
                _exit(11);
            send_frame(workerlet::protocol::kChannelCancel, 0, 0, payload);
        }
        if (mode == "confirm-crossed" && frame.type == workerlet::protocol::kChannelCancel) {
            workerlet::protocol::ChannelAckPayload ack;
            ack.channel_id = 1;
            ack.kind = workerlet::protocol::kAckCancel;
            std::vector<uint8_t> payload;
            if (!workerlet::protocol::encode_channel_ack(ack, &payload))
                _exit(11);
            send_frame(workerlet::protocol::kChannelAck, 0, 0, payload);
        }
        if (confirm && frame.type == workerlet::protocol::kChannelAck) {
            workerlet::protocol::ChannelAckPayload ack;
            std::string error;
            if (!workerlet::protocol::decode_channel_ack(frame.payload.data(), frame.payload.size(),
                                                         &ack, &error) ||
                ack.kind != workerlet::protocol::kAckCancel)
                _exit(11);
            send_dial(42, "wss://peer.test/next");
        }
        if (confirm && frame.type == workerlet::protocol::kChannelReject) {
            workerlet::protocol::ChannelAckPayload ack;
            ack.dial_id = 42;
            std::vector<uint8_t> payload;
            if (!workerlet::protocol::encode_channel_ack(ack, &payload))
                _exit(11);
            send_frame(workerlet::protocol::kChannelAck, 0, 0, payload);
        }
        if ((mode == "upgrade-flow" || mode == "upgrade-reject") &&
            frame.type == workerlet::protocol::kRequestHead) {
            workerlet::protocol::UpgradeTail tail;
            std::string error;
            if (!workerlet::protocol::decode_upgrade_head(frame, &tail, &error))
                _exit(10);
            std::vector<uint8_t> response;
            workerlet::protocol::append_u16(&response, mode == "upgrade-flow" ? 101 : 403);
            workerlet::protocol::append_u16(&response, 0); // statusText length
            workerlet::protocol::append_u16(&response, 1);
            const std::string name = "sec-websocket-protocol", value = "chat";
            workerlet::protocol::append_u16(&response, name.size());
            response.insert(response.end(), name.begin(), name.end());
            workerlet::protocol::append_u32(&response, value.size());
            response.insert(response.end(), value.begin(), value.end());
            if (mode == "upgrade-flow")
                workerlet::protocol::encode_upgrade_tail(tail, &response);
            send_frame(workerlet::protocol::kResponseHead,
                       mode == "upgrade-flow" ? workerlet::protocol::kFlagResponseUpgrade : 0,
                       frame.request_id, response);
            if (mode == "upgrade-reject")
                send_frame(workerlet::protocol::kResponseEnd, 0, frame.request_id, {});
        }
        if (mode == "upgrade-flow" && frame.type == workerlet::protocol::kChannelData) {
            send_frame(workerlet::protocol::kChannelData, frame.flags, 0, frame.payload);
        }
        if ((mode == "dial-flow" || mode == "queue-flow") &&
            frame.type == workerlet::protocol::kChannelData) {
            // echo the fragment back on the same channel
            send_frame(workerlet::protocol::kChannelData, frame.flags, 0, frame.payload);
        }
    }
    if (log_file != nullptr) {
        std::fclose(log_file);
    }
    return 0;
}
