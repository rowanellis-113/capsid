// Protocol options descriptor: two-way size negotiation and spawn_ex
// gating (v0.3.0 remediation T01).
//
// Contract: docs/history/v0.3.0/implementation-design.md §2.2 — the published
// workerlet_worker_config uses ABI v8; channel capability selection
// lives in a separately versioned descriptor with explicit caller-size
// negotiation, validated before any OS side effect.
#include "workerlet/runtime.h"
#include "common/win32_compat.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

const char* kBundle = "export default { async fetch(r) {"
                      "  return new Response('x', { status: 200 });"
                      "}};\n";

void fail(const std::string& message) {
    std::fprintf(stderr, "FAIL: %s\n", message.c_str());
    std::exit(1);
}

void require_ok(workerlet_result result, const char* what) {
    if (result != WORKERLET_OK) {
        fail(std::string(what) + ": " + workerlet_result_string(result));
    }
}

void require_arg(workerlet_result result, const char* what) {
    if (result != WORKERLET_INVALID_ARGUMENT) {
        fail(std::string(what) +
             " must be INVALID_ARGUMENT, got: " + workerlet_result_string(result));
    }
}

void require_block(workerlet_result result, const char* what) {
    if (result != WORKERLET_WOULD_BLOCK) {
        fail(std::string(what) + " must be WOULD_BLOCK, got: " + workerlet_result_string(result));
    }
}

// Sentinel frame around an undersized caller buffer: the library must
// never write beyond caller_size.
struct Guarded {
    uint64_t before = UINT64_C(0x1122334455667788);
    workerlet_protocol_options options;
    uint64_t after = UINT64_C(0x8877665544332211);
};

struct Pump {
    workerlet_worker* worker = nullptr;
    bool ready = false;

    void step(const char* what) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        if (flush != WORKERLET_OK && flush != WORKERLET_WOULD_BLOCK) {
            fail(std::string(what) + " flush: " + workerlet_result_string(flush));
        }
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK) {
            if (event.type == WORKERLET_EVENT_READY) {
                ready = true;
            }
            if (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT) {
                fail(std::string(what) + ": worker error/exit");
            }
        } else if (result != WORKERLET_WOULD_BLOCK) {
            fail(std::string(what) + " event: " + workerlet_result_string(result));
        }
    }

    void wait_ready(const char* what) {
        for (int i = 0; i < 200 && !ready; ++i) {
            step(what);
            if (ready) {
                return;
            }
            workerlet_pollfd descriptor = {};
            descriptor.fd = workerlet_worker_fd(worker);
            descriptor.events = POLLIN;
            workerlet::win32::workerlet_poll(&descriptor, 1, 25);
        }
        if (!ready) {
            fail(std::string(what) + ": READY timeout");
        }
    }
};

void test_init_size_negotiation() {
    // Full-size buffer: defaults land.
    workerlet_protocol_options full;
    std::memset(&full, 0xA5, sizeof(full));
    require_ok(workerlet_protocol_options_init(&full, sizeof(full)), "init full");
    if (full.struct_size != sizeof(full) ||
        full.descriptor_version != WORKERLET_PROTOCOL_DESCRIPTOR_VERSION ||
        full.wire_version != 4 || full.spawn_flags != 0 || full.capabilities != 0 ||
        full.max_channels != 0) {
        fail("full-size init defaults");
    }

    // Smaller future-compatible buffer: only the covered prefix is
    // written, struct_size records the caller's size, and the tail of
    // the caller's buffer stays untouched (sentinels intact).
    Guarded guarded;
    std::memset(&guarded.options, 0xA5, sizeof(guarded.options));
    const uint32_t small = offsetof(workerlet_protocol_options, capabilities) + sizeof(uint32_t);
    require_ok(workerlet_protocol_options_init(&guarded.options, small), "init small");
    if (guarded.before != UINT64_C(0x1122334455667788) ||
        guarded.after != UINT64_C(0x8877665544332211)) {
        fail("small init overran the caller buffer");
    }
    if (guarded.options.struct_size != small) {
        fail("small init must record caller_size");
    }
    // Bytes past the covered prefix must be untouched by init.
    const unsigned char* raw = reinterpret_cast<const unsigned char*>(&guarded.options);
    for (size_t i = small; i < sizeof(guarded.options); ++i) {
        if (raw[i] != 0xA5) {
            fail("small init wrote beyond caller_size");
        }
    }

    // Too small to hold the fixed prefix: nothing is written.
    Guarded tiny;
    std::memset(&tiny.options, 0xA5, sizeof(tiny.options));
    require_arg(workerlet_protocol_options_init(&tiny.options, 4), "init tiny");
    if (tiny.before != UINT64_C(0x1122334455667788) || tiny.after != UINT64_C(0x8877665544332211)) {
        fail("tiny init overran");
    }
    const unsigned char* tiny_raw = reinterpret_cast<const unsigned char*>(&tiny.options);
    for (size_t i = 0; i < sizeof(tiny.options); ++i) {
        if (tiny_raw[i] != 0xA5) {
            fail("rejected init must write nothing");
        }
    }

    require_arg(workerlet_protocol_options_init(nullptr, sizeof(full)), "init null");
}

void test_spawn_ex_rejections(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;

    workerlet_protocol_options options;
    require_ok(workerlet_protocol_options_init(&options, sizeof(options)), "init for rejections");

    config.abi_version = 7;
    workerlet_worker* old_abi_worker = nullptr;
    require_arg(workerlet_worker_spawn_ex(&config, nullptr, &old_abi_worker), "retired config ABI");
    if (old_abi_worker)
        fail("retired config produced a worker");
    config.abi_version = WORKERLET_ABI_VERSION;

    // Unknown wire version.
    for (uint16_t version : {3, 5}) {
        options.wire_version = version;
        workerlet_worker* worker = reinterpret_cast<workerlet_worker*>(0x1);
        require_arg(workerlet_worker_spawn_ex(&config, &options, &worker), "unknown wire version");
        if (worker != nullptr) {
            fail("rejected spawn must NULL the out param");
        }
    }

    // Unknown capability bit (including internal-only kCapInspector = 1<<8 on public C ABI v8).
    require_ok(workerlet_protocol_options_init(&options, sizeof(options)), "reinit");
    options.capabilities = 1u << 8;
    {
        workerlet_worker* worker = nullptr;
        require_arg(workerlet_worker_spawn_ex(&config, &options, &worker),
                    "internal-only inspector capability rejected on public C ABI");
    }
    require_ok(workerlet_protocol_options_init(&options, sizeof(options)), "reinit");
    options.capabilities = 1u << 30;
    {
        workerlet_worker* worker = nullptr;
        require_arg(workerlet_worker_spawn_ex(&config, &options, &worker),
                    "unknown capability bit");
    }

    // Unknown spawn_flags bits must be rejected.
    require_ok(workerlet_protocol_options_init(&options, sizeof(options)), "reinit");
    options.spawn_flags = 2;
    {
        workerlet_worker* worker = nullptr;
        require_arg(workerlet_worker_spawn_ex(&config, &options, &worker), "unknown spawn_flags");
    }

    // Unknown descriptor version.
    require_ok(workerlet_protocol_options_init(&options, sizeof(options)), "reinit");
    options.descriptor_version = 99;
    {
        workerlet_worker* worker = nullptr;
        require_arg(workerlet_worker_spawn_ex(&config, &options, &worker),
                    "unknown descriptor version");
    }

    require_ok(workerlet_protocol_options_init(&options, sizeof(options)),
               "init for HELLO capacity");
    options.capabilities =
        WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2;
    config.max_queued_bytes = 140; // v4 header and fixed HELLO fit, A2 limits do not
    workerlet_worker* rejected = nullptr;
    require_arg(workerlet_worker_spawn_ex(&config, &options, &rejected), "A2 HELLO exceeds queue");
    if (rejected != nullptr)
        fail("rejected HELLO left a worker");

    // NULL pointers.
    require_arg(workerlet_worker_spawn_ex(nullptr, &options, nullptr), "null config");
    {
        workerlet_worker* worker = nullptr;
        require_arg(workerlet_worker_spawn_ex(nullptr, &options, &worker), "null config with out");
    }
}

void test_info_lifecycle(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;

    workerlet_protocol_options v4;
    require_ok(workerlet_protocol_options_init(&v4, sizeof(v4)), "init v4");
    v4.wire_version = 4;

    workerlet_worker* worker = nullptr;
    require_ok(workerlet_worker_spawn_ex(&config, &v4, &worker), "spawn v4");
    Pump pump;
    pump.worker = worker;

    // Before READY: WOULD_BLOCK, and the caller buffer is untouched.
    workerlet_protocol_info info;
    std::memset(&info, 0xA5, sizeof(info));
    require_block(workerlet_worker_get_protocol_info(worker, &info, sizeof(info)),
                  "info before READY");
    if (info.struct_size != 0xA5A5A5A5u) {
        fail("pre-READY info must not write the caller buffer");
    }

    require_ok(workerlet_worker_load_bundle(worker, reinterpret_cast<const uint8_t*>(kBundle),
                                            std::strlen(kBundle)),
               "load bundle");
    pump.wait_ready("v4 ready");

    // After READY: negotiated state, exact values for the carriage
    // slice (worker announces zero capability bits).
    require_ok(workerlet_worker_get_protocol_info(worker, &info, sizeof(info)), "info after READY");
    if (info.wire_version != 4 || info.host_capabilities != 0 || info.worker_capabilities != 0 ||
        info.effective_capabilities != 0) {
        fail("v4 protocol info values");
    }

    // Undersized info buffer: covered prefix only; a too-small buffer
    // is an argument error that writes nothing.
    workerlet_protocol_info small;
    std::memset(&small, 0xA5, sizeof(small));
    const uint32_t prefix = offsetof(workerlet_protocol_info, host_capabilities) + sizeof(uint32_t);
    require_ok(workerlet_worker_get_protocol_info(worker, &small, prefix), "info small");
    if (small.struct_size != prefix || small.wire_version != 4) {
        fail("small info contents");
    }
    const uint8_t* info_bytes = reinterpret_cast<const uint8_t*>(&small);
    for (size_t i = prefix; i < sizeof(small); ++i) {
        if (info_bytes[i] != 0xA5)
            fail("info wrote beyond caller_size");
    }
    workerlet_protocol_info tiny;
    std::memset(&tiny, 0xA5, sizeof(tiny));
    require_arg(workerlet_worker_get_protocol_info(worker, &tiny, 8), "info tiny");
    if (tiny.struct_size != 0xA5A5A5A5u) {
        fail("rejected info must write nothing");
    }
    require_arg(workerlet_worker_get_protocol_info(nullptr, &tiny, sizeof(tiny)),
                "info null worker");

    workerlet_worker_destroy(worker);
}

void test_null_options_is_v4(const char* worker_path) {
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path;
    workerlet_worker* worker = nullptr;
    require_ok(workerlet_worker_spawn_ex(&config, nullptr, &worker), "null options spawn");
    Pump pump;
    pump.worker = worker;
    require_ok(workerlet_worker_load_bundle(worker, reinterpret_cast<const uint8_t*>(kBundle),
                                            std::strlen(kBundle)),
               "load bundle");
    pump.wait_ready("v4 ready");
    // v4 connection: info reports the frozen v4 shape.
    workerlet_protocol_info info;
    require_ok(workerlet_worker_get_protocol_info(worker, &info, sizeof(info)), "info v4");
    if (info.wire_version != 4) {
        fail("null options must be v4");
    }
    workerlet_worker_destroy(worker);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <workerlet-core>\n", argv[0]);
        return 2;
    }
    const char* worker_path = argv[1];
    test_init_size_negotiation();
    test_spawn_ex_rejections(worker_path);
    test_info_lifecycle(worker_path);
    test_null_options_is_v4(worker_path);
    std::printf("protocol options size negotiation: PASS\n");
    return 0;
}
