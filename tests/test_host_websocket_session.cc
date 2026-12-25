#include "host/metrics.h"
#include "host/websocket_session.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>

namespace {
namespace asio = boost::asio;
using workerlet::host::Command;
using workerlet::host::CommandType;
using workerlet::host::WebSocketSession;
using workerlet::host::WorkerEvent;
void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
struct Reservation {
    std::shared_ptr<workerlet::host::ServiceChannelBudget> budget;
    explicit Reservation(std::shared_ptr<workerlet::host::ServiceChannelBudget> value)
        : budget(std::move(value)) {
        require(budget->try_reserve_channel(), "reserve actual client channel");
        budget->activate_channel();
    }
    ~Reservation() {
        budget->deactivate_channel();
        budget->release_channel();
    }
};
struct Pump {
    asio::io_context io;
    std::shared_ptr<WebSocketSession::Network> network =
        std::make_shared<WebSocketSession::Network>();
    std::shared_ptr<workerlet::host::ServiceChannelBudget> budget;
    uint32_t id = 1;
    std::shared_ptr<WebSocketSession> session;
    WebSocketSession::Completion read_done, write_done;
    std::vector<std::vector<uint8_t>> wire;
    std::vector<Command> commands;
    unsigned closes = 0, completions = 0, confirms = 0;
    explicit Pump(uint64_t write_timeout = 1000,
                  std::shared_ptr<workerlet::host::ServiceChannelBudget> shared_budget = nullptr,
                  uint32_t channel_id = 1)
        : budget(shared_budget ? std::move(shared_budget)
                               : std::make_shared<workerlet::host::ServiceChannelBudget>()),
          id(channel_id) {
        network->executor = io.get_executor();
        network->read = [this](asio::mutable_buffer, WebSocketSession::Completion done) {
            require(!read_done, "at most one read in flight");
            read_done = std::move(done);
        };
        network->write = [this](asio::const_buffer buffer, WebSocketSession::Completion done) {
            require(!write_done && closes == 0, "no overlapping or post-close write");
            const auto* bytes = static_cast<const uint8_t*>(buffer.data());
            wire.emplace_back(bytes, bytes + buffer.size());
            write_done = std::move(done);
        };
        network->close = [this] { ++closes; };
        workerlet::protocol::ChannelLimits limits;
        limits.close_timeout_ms = 100;
        auto reservation = std::make_shared<Reservation>(budget);
        session = std::make_shared<WebSocketSession>(
            network, reservation, id, limits, write_timeout,
            [this](Command command) {
                if (command.type == CommandType::kChannelConfirm) {
                    require(closes == 1, "terminal ACK follows actual socket teardown");
                    require(command.channel_id == id && command.channel_flags == 2,
                            "final Close confirms transport termination exactly");
                    ++confirms;
                }
                commands.push_back(std::move(command));
                return true;
            },
            [this] { ++completions; }, budget);
        session->start_client({});
        require(budget->channels() == 1 && budget->snapshot().active == 1,
                "live client retains its channel reservation");
    }
    void data(const std::string& text = "a-before") {
        WorkerEvent event;
        event.type = WorkerEvent::Type::kChannelData;
        event.channel_flags =
            WORKERLET_CHANNEL_FLAG_START | WORKERLET_CHANNEL_FLAG_END | WORKERLET_CHANNEL_FLAG_TEXT;
        event.body.assign(text.begin(), text.end());
        session->on_event(std::move(event));
    }
    void close(unsigned kind = 3, uint16_t code = 1000) {
        WorkerEvent event;
        event.type = WorkerEvent::Type::kChannelClose;
        event.close_kind = kind;
        event.close_code = code;
        if (code)
            event.text = "done";
        session->on_event(std::move(event));
    }
    void wrote(boost::system::error_code error = {}) {
        require(bool(write_done), "a real write is pending");
        auto done = std::move(write_done);
        write_done = {};
        done(error, error ? 0 : wire.back().size());
    }
    void terminal() {
        require(closes == 1 && completions == 1 && confirms == 1,
                "one socket close, one completion and one transport ACK");
        require(budget->queued_bytes() == 0, "finished write queue releases service reservation");
        require(
            budget->channels() == 0 && budget->snapshot().active == 0,
            "closed client returns channel capacity while session and read completion remain retained");
        close();
        if (read_done) {
            auto done = std::move(read_done);
            done(asio::error::operation_aborted, 0);
        }
        io.restart();
        io.poll();
        require(closes == 1 && completions == 1 && confirms == 1,
                "late events and canceled read/timers cannot repeat termination");
    }
};
void flush_then_finish() {
    Pump pump;
    pump.data();
    pump.close();
    require(pump.wire.size() == 1 && pump.closes == 0 && pump.confirms == 0,
            "accepted Close waits for the earlier data write");
    pump.wrote();
    require(pump.wire.size() == 2 && pump.closes == 0 && pump.confirms == 0,
            "transport stays alive until the accepted Close write completes");
    pump.wrote();
    pump.terminal();
    workerlet::host::ws::StreamDecoder decoder(1024, workerlet::host::ws::kServer);
    for (size_t i = 0; i < pump.wire.size(); ++i) {
        workerlet::host::ws::StreamDecoder::Item item;
        size_t used = 0;
        require(decoder.consume(pump.wire[i].data(), pump.wire[i].size(), &used, 65536, &item) ==
                        workerlet::host::ws::StreamDecoder::ItemReady &&
                    used == pump.wire[i].size(),
                "the completed masked client write is an entire valid frame");
        if (i == 0)
            require(item.opcode == workerlet::host::ws::kText &&
                        item.payload ==
                            std::vector<uint8_t>({'a', '-', 'b', 'e', 'f', 'o', 'r', 'e'}),
                    "accepted text preserved");
        else
            require(item.opcode == workerlet::host::ws::kClose && item.code == 1000 &&
                        item.payload == std::vector<uint8_t>({3, 232, 'd', 'o', 'n', 'e'}),
                    "accepted Close code/reason preserved");
    }
}
void empty_close() {
    Pump pump;
    pump.close(3, 0);
    pump.wrote();
    pump.terminal();
    require((pump.wire[0][1] & 127) == 0, "final Close without a code stays empty on the wire");
}
void write_failure(bool close_write) {
    Pump pump;
    pump.data();
    pump.close();
    if (close_write)
        pump.wrote();
    pump.wrote(asio::error::connection_reset);
    pump.terminal();
}
void write_timeout() {
    Pump pump(10);
    pump.data();
    pump.close();
    pump.io.run_for(std::chrono::milliseconds(40));
    // The in-flight callback owns its buffer until cancellation completes.
    pump.wrote(asio::error::operation_aborted);
    pump.terminal();
}
void ordinary_close_still_waits() {
    Pump pump;
    pump.close(0);
    pump.wrote();
    pump.io.poll();
    require(pump.closes == 0 && pump.confirms == 0 && pump.completions == 0,
            "ordinary Close retains the peer handshake");
    require(pump.budget->channels() == 1 && pump.budget->snapshot().active == 1,
            "ordinary handshake still retains live client capacity");
    pump.session->abort(false);
    require(pump.closes == 1 && pump.confirms == 0 && pump.completions == 1,
            "ordinary teardown does not invent a terminal ACK");
    require(pump.budget->channels() == 0 && pump.budget->snapshot().active == 0,
            "ordinary completed transport returns client capacity before callback destruction");
}
void transport_close_drains_accepted_text() {
    Pump pump;
    pump.data("queued");
    pump.data("late");
    pump.close(2, 1006);
    require(pump.closes == 0 && pump.confirms == 0 && pump.wire.size() == 1,
            "transport terminal retains in-flight and queued accepted text before teardown");
    pump.wrote();
    require(pump.closes == 0 && pump.confirms == 0 && pump.wire.size() == 2,
            "accepted late text starts before transport teardown");
    pump.wrote();
    pump.terminal();
    require((pump.wire[0][0] & 15) == 1 && (pump.wire[1][0] & 15) == 1,
            "abnormal transport termination adds no WebSocket Close frame");
}
void transport_close_empty_and_failed_write() {
    Pump empty;
    empty.close(2, 1006);
    empty.terminal();
    require(empty.wire.empty(), "empty abnormal termination emits no synthetic network Close");
    Pump failed;
    failed.data("queued");
    failed.close(2, 1006);
    failed.wrote(asio::error::connection_reset);
    failed.terminal();
}
void abort_with_retained_write() {
    Pump pump;
    pump.data("still-owned-by-the-write");
    require(pump.budget->channels() == 1 && pump.budget->snapshot().active == 1,
            "a retained live client still owns its channel before teardown");
    pump.session->abort(false);
    require(pump.closes == 1 && pump.completions == 1 && pump.read_done && pump.write_done,
            "transport teardown completes with both I/O completions still retained");
    require(pump.budget->channels() == 0 && pump.budget->snapshot().active == 0,
            "closed client capacity does not follow the retained I/O callback lifetime");
    require(pump.budget->queued_bytes() > 0,
            "in-flight write retains its byte buffer reservation until its completion");
    pump.wrote(asio::error::operation_aborted);
    require(pump.budget->queued_bytes() == 0, "canceled write returns its actual byte reservation");
    auto done = std::move(pump.read_done);
    pump.read_done = {};
    done(asio::error::operation_aborted, 0);
    pump.io.restart();
    pump.io.poll();
    require(pump.closes == 1 && pump.completions == 1 && pump.confirms == 0,
            "late canceled I/O never duplicates close or invents an ACK");
}
void inbound_anchor_lifetime() {
    asio::io_context io;
    struct Owner {
        boost::beast::tcp_stream stream;
        explicit Owner(asio::io_context& loop) : stream(loop) {}
    };
    auto owner = std::make_shared<Owner>(io);
    std::weak_ptr<Owner> observed = owner;
    workerlet::protocol::ChannelLimits limits;
    auto network = std::make_shared<WebSocketSession::Network>();
    network->executor = owner->stream.get_executor();
    network->read = [&stream = owner->stream](asio::mutable_buffer buffer,
                                              WebSocketSession::Completion done) {
        stream.async_read_some(buffer, std::move(done));
    };
    network->write = [&stream = owner->stream](asio::const_buffer buffer,
                                               WebSocketSession::Completion done) {
        asio::async_write(stream, buffer, std::move(done));
    };
    network->close = [&stream = owner->stream] {
        boost::beast::error_code error;
        stream.socket().cancel(error);
        stream.close();
    };
    auto session = std::make_shared<WebSocketSession>(
        std::move(network), owner, nullptr, 1, limits, 1000, [](Command) { return true; }, [] {});
    owner.reset();
    session->abort(false);
    require(!observed.expired(),
            "accepted stream anchor survives transport close until session destruction");
    session.reset();
    require(observed.expired(),
            "accepted stream anchor is released when no session or I/O can refer to it");
}
void server_network_ctor_retains_lease_and_enforces_server_role() {
    asio::io_context io;
    auto budget = std::make_shared<workerlet::host::ServiceChannelBudget>(
        workerlet::host::ChannelBudgetLimits{4, 4, 65536});
    workerlet::host::ChannelLedger ledger(workerlet::host::ChannelLedger::Limits{}, budget.get());
    auto lease = std::make_shared<workerlet::host::ChannelLease>(ledger, true);
    require(lease->valid(), "server upgrade lease reservation failed");
    lease->commit_upgrade();
    require(ledger.active_channels() == 1 && budget->snapshot().active == 1 &&
                ledger.http_inflight() == 0,
            "committed upgrade lease must occupy channel slot and release HTTP slot");

    std::vector<std::vector<uint8_t>> writes;
    WebSocketSession::Completion read_done, write_done;
    asio::mutable_buffer read_buf;
    int closes = 0, completions = 0;
    std::vector<Command> commands;
    auto network = std::make_shared<WebSocketSession::Network>();
    network->executor = io.get_executor();
    network->read = [&](asio::mutable_buffer buffer, WebSocketSession::Completion done) {
        read_buf = buffer;
        read_done = std::move(done);
    };
    network->write = [&](asio::const_buffer buffer, WebSocketSession::Completion done) {
        const auto* bytes = static_cast<const uint8_t*>(buffer.data());
        writes.emplace_back(bytes, bytes + buffer.size());
        write_done = std::move(done);
    };
    network->close = [&] { ++closes; };

    workerlet::protocol::ChannelLimits limits;
    limits.idle_timeout_ms = 0;
    auto anchor = std::make_shared<int>(42);
    auto session = std::make_shared<WebSocketSession>(
        std::move(network), anchor, std::move(lease), 7, limits, 1000,
        [&](Command cmd) {
            commands.push_back(std::move(cmd));
            return true;
        },
        [&] { ++completions; }, budget);
    require(ledger.active_channels() == 1 && budget->snapshot().active == 1,
            "server WebSocketSession must retain ChannelLease after caller drops its reference");

    session->start("HTTP/1.1 101 Switching Protocols\r\n\r\n", {});
    require(writes.size() == 1 && bool(write_done), "server handshake write queued");
    {
        auto done = std::move(write_done);
        done({}, writes.back().size());
    }
    require(bool(read_done), "server begins reading client frames after handshake");

    // Server-role outbound text frames MUST be unmasked (RFC 6455 §5.1).
    workerlet::host::WorkerEvent outbound;
    outbound.type = workerlet::host::WorkerEvent::Type::kChannelData;
    outbound.channel_id = 7;
    outbound.channel_flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd |
                             workerlet::protocol::kFlagChanText;
    outbound.body = {'h', 'i'};
    session->on_event(std::move(outbound));
    require(writes.size() == 2 && writes[1].size() == 4, "server outbound text frame written");
    require((writes[1][1] & 0x80u) == 0 && writes[1][0] == 0x81u && writes[1][1] == 0x02u &&
                writes[1][2] == 'h' && writes[1][3] == 'i',
            "server WebSocketSession emitted masked or malformed frame (wrong ws::Role)");
    {
        auto done = std::move(write_done);
        done({}, writes.back().size());
    }

    // Server-role decoder MUST reject an unmasked inbound client text frame
    // with protocol error (1002) and release the ChannelLease on teardown.
    const uint8_t unmasked_client_text[] = {0x81u, 0x02u, 'o', 'k'};
    std::memcpy(read_buf.data(), unmasked_client_text, sizeof(unmasked_client_text));
    {
        auto done = std::move(read_done);
        done({}, sizeof(unmasked_client_text));
    }
    if (write_done) {
        auto done = std::move(write_done);
        done({}, writes.back().size());
    }
    require(closes == 1 && completions == 1,
            "unmasked client frame must fail server WebSocketSession");
    require(ledger.active_channels() == 0 && budget->snapshot().active == 0,
            "server WebSocketSession teardown must release ChannelLease");
}
void shared_service_queue_budget_rejection() {
    auto service = std::make_shared<workerlet::host::ServiceChannelBudget>(
        workerlet::host::ChannelBudgetLimits{4, 4, 1200});
    auto alpha = std::make_shared<workerlet::host::ServiceChannelBudget>(
        workerlet::host::ChannelBudgetLimits{4, 4, 1024}, service);
    auto beta = std::make_shared<workerlet::host::ServiceChannelBudget>(
        workerlet::host::ChannelBudgetLimits{4, 4, 1024}, service);
    workerlet::host::MetricsRegistry metrics;
    metrics.observe_channel_budget(service);
    metrics.observe_channel_budget(alpha, "alpha");
    metrics.observe_channel_budget(beta, "beta");

    Pump first(1000, alpha, 1);
    Pump second(1000, beta, 2);
    // WebSocketSession charges payload.size() + 270 = 770 B per frame: each frame
    // fits within per-channel (4 MiB) and listener (1024 B) caps, so holding the
    // first write in flight forces the second session onto the shared parent cap.
    const std::string payload(500, 'x');
    first.data(payload);
    require(first.wire.size() == 1 && first.closes == 0 && bool(first.write_done),
            "first session frame stays in flight within shared service budget");
    require(service->queued_bytes() == 770 && alpha->queued_bytes() == 770 &&
                service->snapshot().queue.rejected == 0,
            "first write charges both listener and parent service budget");

    second.data(payload);
    require(second.wire.empty() && second.closes == 1 && second.completions == 1 &&
                second.confirms == 0,
            "parent queue rejection closes second session without writing wire bytes");
    bool canceled = false;
    for (const auto& cmd : second.commands) {
        if (cmd.type == CommandType::kChannelCancel && cmd.channel_id == 2 &&
            cmd.channel_flags == WORKERLET_CANCEL_REASON_DISCONNECT)
            canceled = true;
    }
    require(canceled, "parent queue rejection notifies worker with channel cancel");
    const auto after_refusal = service->snapshot();
    require(after_refusal.queue.rejected == 1 && beta->snapshot().queue.rejected == 1 &&
                alpha->snapshot().queue.rejected == 0,
            "service and denying listener increment queue_bytes rejection counter");
    require(after_refusal.queue.used == 770 && after_refusal.queue.high_water == 770 &&
                after_refusal.queue.high_water <= after_refusal.queue.limit,
            "service occupancy and high-water stay within parent queue ceiling");
    require(beta->queued_bytes() == 0 && beta->channels() == 0 && beta->snapshot().active == 0,
            "rejected session rolls back listener queue charge and returns channel slot");
    require(first.closes == 0 && alpha->channels() == 1,
            "service refusal on second session does not disrupt in-flight first session");
    const std::string prom_after_refusal = metrics.render_prometheus_text();
    require(
        prom_after_refusal.find(
            "workerlet_channel_budget_rejections_total{resource=\"queue_bytes\",scope=\"service\",listener=\"\"} 1\n") !=
            std::string::npos,
        "Prometheus renders service queue_bytes rejection counter increment");
    require(
        prom_after_refusal.find(
            "workerlet_channel_budget_rejections_total{resource=\"queue_bytes\",scope=\"listener\",listener=\"beta\"} 1\n") !=
            std::string::npos,
        "Prometheus renders listener beta queue_bytes rejection counter increment");
    require(
        prom_after_refusal.find(
            "workerlet_channel_budget_high_water{resource=\"queue_bytes\",scope=\"service\",listener=\"\"} 770\n") !=
            std::string::npos,
        "Prometheus renders bounded service queue high-water");

    first.wrote();
    require(service->queued_bytes() == 0 && alpha->queued_bytes() == 0,
            "completed write releases shared service queue bytes");

    Pump third(1000, beta, 3);
    third.data(payload);
    require(third.wire.size() == 1 && third.closes == 0 && service->queued_bytes() == 770,
            "subsequent session succeeds after shared service budget drains");
    third.wrote();
    require(service->queued_bytes() == 0, "subsequent write returns shared service bytes");
    workerlet::host::ws::StreamDecoder decoder(1024, workerlet::host::ws::kServer);
    workerlet::host::ws::StreamDecoder::Item item;
    size_t used = 0;
    require(decoder.consume(third.wire[0].data(), third.wire[0].size(), &used, 65536, &item) ==
                    workerlet::host::ws::StreamDecoder::ItemReady &&
                used == third.wire[0].size() && item.opcode == workerlet::host::ws::kText &&
                item.payload == std::vector<uint8_t>(payload.begin(), payload.end()),
            "subsequent session delivers exact WebSocket frame payload");

    first.close();
    first.wrote();
    first.terminal();
    third.close();
    third.wrote();
    third.terminal();
    if (second.read_done) {
        auto done = std::move(second.read_done);
        done(asio::error::operation_aborted, 0);
    }
    second.io.restart();
    second.io.poll();

    const auto final_snap = service->snapshot();
    require(final_snap.queue.used == 0 && final_snap.queue.high_water == 770 &&
                final_snap.queue.rejected == 1 && final_snap.channels.used == 0 &&
                final_snap.active == 0,
            "all shared service queue and channel resources drain to zero");
    const std::string prom_final = metrics.render_prometheus_text();
    require(prom_final.find("workerlet_channel_queue_bytes{scope=\"service\",listener=\"\"} 0\n") !=
                std::string::npos,
            "Prometheus confirms service queue occupancy returns to zero");
}
}
int main() {
    abort_with_retained_write();
    inbound_anchor_lifetime();
    server_network_ctor_retains_lease_and_enforces_server_role();
    shared_service_queue_budget_rejection();
    flush_then_finish();
    empty_close();
    write_failure(false);
    write_failure(true);
    write_timeout();
    ordinary_close_still_waits();
    transport_close_drains_accepted_text();
    transport_close_empty_and_failed_write();
    std::puts("WebSocket final Close session lifecycle PASS");
}
