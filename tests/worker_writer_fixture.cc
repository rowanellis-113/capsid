#include "worker_writer_receipt.h"
#include "worker/worker_runtime.h"
#include "worker_writer_gate.h"

#include <cstdio>

using Gate = workerlet_test::WorkerWriterGate;

int main(int argc, char** argv) {
    workerlet_test::WriterReceipt receipt;
    if (!receipt.valid()) {
        std::fprintf(stderr, "WRITER_GATE could not create the exclusive owned receipt\n");
        return 74;
    }
    Gate gate;
    gate.pressure_ready = [](const Gate& value, void* state) {
        return static_cast<workerlet_test::WriterReceipt*>(state)->publish(
            value.dial, value.peak_queue, value.stalled_writes, value.blocked_acks);
    };
    gate.pressure_state = &receipt;
    WorkerCoreIo io;
    io.write = Gate::write;
    io.observe = Gate::observe;
    io.opaque = &gate;
    const int result = workerlet_worker_main(argc, argv, &io);
    std::fprintf(stderr,
                 "WRITER_GATE {\"complete\":%s,\"runtimeExit\":%d,\"queuePeak\":%zu,"
                 "\"stalls\":%llu,\"blockedAcks\":%llu,\"ack\":%u,\"cancel\":%u,\"invalid\":%s}\n",
                 gate.complete() ? "true" : "false", result, gate.peak_queue,
                 static_cast<unsigned long long>(gate.stalled_writes),
                 static_cast<unsigned long long>(gate.blocked_acks), gate.accepted_acks,
                 gate.accepted_cancels, gate.invalid ? "true" : "false");
    return result != 0 ? result : gate.complete() ? 0 : 73;
}
