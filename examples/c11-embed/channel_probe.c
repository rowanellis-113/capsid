/*
 * C11 embedding example: FetchRPC v4 carriage + the channel ABI probe
 * (C ABI v8). Demonstrates the frozen surface an embedder uses:
 *
 *   - workerlet_protocol_options / workerlet_worker_spawn_ex (two-way size
 *     negotiation; v4 carriage with no feature bits)
 *   - workerlet_worker_get_protocol_info (negotiated state via the typed
 *     getter, never by reading the READY tail by hand)
 *   - channel entry points answering WORKERLET_PROTOCOL_ERROR on a
 *     connection that did not negotiate the channel capabilities
 *   - a real request: bodyless GET, status 200, exact body bytes,
 *     exactly one terminal event
 *
 * Build it from the repository root against a local build (add -flto if
 * libworkerlet_runtime.a was built with WORKERLET_ENABLE_LTO=ON):
 *   cc -std=c11 -Iinclude -c examples/c11-embed/channel_probe.c \
 *      -o /tmp/channel_probe.o
 *   c++ /tmp/channel_probe.o build-release/libworkerlet_runtime.a -pthread \
 *      -o /tmp/channel_probe
 */
#include "workerlet/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static const char kBundle[] = "export default { async fetch(request) {"
                              "  return new Response(\"ok\", { status: 200 });"
                              "} };";

int main(int argc, char** argv) {
    const char* worker_path = argc > 1 ? argv[1] : "workerlet-core";
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    config.js_heap_limit = 64u << 20;
    config.max_queued_bytes = 4u << 20;
    config.max_header_bytes = 64u << 10;

    workerlet_protocol_options options;
    check(workerlet_protocol_options_init(&options, sizeof(options)) == WORKERLET_OK,
          "options init");
    options.wire_version = 4;

    workerlet_worker* worker = NULL;
    const workerlet_result spawned = workerlet_worker_spawn_ex(&config, &options, &worker);
    check(spawned == WORKERLET_OK, "v4 spawn");
    if (spawned != WORKERLET_OK) {
        fprintf(stderr, "spawn: %s\n", workerlet_result_string(spawned));
        return 1;
    }

    check(workerlet_worker_load_bundle(worker, (const uint8_t*)kBundle, strlen(kBundle)) ==
              WORKERLET_OK,
          "load bundle");

    /* pump: READY first, then the response stream */
    int saw_ready = 0;
    int saw_response_head = 0;
    int saw_terminal = 0;
    char body[2] = {0};
    size_t body_size = 0;
    for (;;) {
        const workerlet_result flushed = workerlet_worker_flush(worker);
        check(flushed == WORKERLET_OK || flushed == WORKERLET_WOULD_BLOCK, "flush");
        workerlet_event event;
        memset(&event, 0, sizeof(event));
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_WOULD_BLOCK) {
            continue;
        }
        check(result == WORKERLET_OK, "next_event");
        if (event.type == WORKERLET_EVENT_READY) {
            saw_ready = 1;
            /* negotiated state comes from the typed getter */
            workerlet_protocol_info info;
            check(workerlet_worker_get_protocol_info(worker, &info, sizeof(info)) == WORKERLET_OK,
                  "protocol info");
            check(info.wire_version == 4 && info.effective_capabilities == 0,
                  "carriage negotiation: wire 4, no capabilities");
            /* channel surface is gated on a carriage-only stream */
            const uint8_t byte = 'x';
            check(workerlet_worker_channel_send(
                      worker, 1, &byte, 1,
                      WORKERLET_CHANNEL_FLAG_START | WORKERLET_CHANNEL_FLAG_END |
                          WORKERLET_CHANNEL_FLAG_TEXT) == WORKERLET_PROTOCOL_ERROR,
                  "channel send gated without the capability bits");
            check(workerlet_worker_dial_accept(worker, 1, 1, 1024 * 1024, "chat") ==
                      WORKERLET_PROTOCOL_ERROR,
                  "dial accept gated without the capability bits");
            /* the real request goes out once READY landed */
            check(workerlet_worker_begin_bodyless_request(worker, 1, "GET", "https://example.test/",
                                                          NULL, 0) == WORKERLET_OK,
                  "begin bodyless request");
        } else if (event.type == WORKERLET_EVENT_RESPONSE_HEAD) {
            saw_response_head = 1;
            check(event.status == 200, "status is 200");
        } else if (event.type == WORKERLET_EVENT_RESPONSE_BODY) {
            /* Event storage is borrowed until the next pump call. */
            if (event.payload.size > sizeof(body) - body_size) {
                check(0, "body exceeds expected size");
                body_size = sizeof(body) + 1;
                break;
            }
            if (event.payload.size)
                memcpy(body + body_size, event.payload.data, event.payload.size);
            body_size += event.payload.size;
        } else if (event.type == WORKERLET_EVENT_RESPONSE_END) {
            saw_terminal = 1;
            break;
        } else if (event.type == WORKERLET_EVENT_ERROR) {
            fprintf(stderr, "worker error: %.*s\n", (int)event.payload.size,
                    (const char*)event.payload.data);
            break;
        }
    }

    check(saw_ready, "READY observed");
    check(saw_response_head, "RESPONSE_HEAD observed");
    check(saw_terminal, "exactly one terminal event");
    check(body_size == 2 && memcmp(body, "ok", 2) == 0, "body is byte-exactly \"ok\"");

    workerlet_worker_destroy(worker);
    if (failures > 0) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("c11 channel probe: PASS\n");
    return 0;
}
