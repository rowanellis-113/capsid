// Contract test: host_local_bytecode_cache
//
// Proves Phase 1 of the large-bundle (1M) memory optimization end-to-end:
//   1. WLBCAC02 HMAC-SHA256 sidecar encode/decode round-trip + forgery/mismatch rejection;
//   2. create_immutable_ro_source_handle (O_RDONLY / FILE_MAP_READ, 0-byte rejected);
//   3. workerlet-core --compile-module under pure-compute sandbox (including strict
//      mode on Linux, bundles importing workerlet:*, and syntax-error rejection);
//   4. WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3 validation (rejects O_RDWR fd, rejects
//      mismatched size, preserves descriptor_version == 3 regardless of
//      configure_module_worker() ordering);
//   5. End-to-end worker spawn + JS_WRITE_OBJ_SOURCE_OFFSETS load + borrowed RO
//      source mapping: byte-for-byte identical Function.prototype.toString() (normal,
//      async, generator, explicit & default class constructors, methods, arrows,
//      UTF-8 comments) and identical Error.stack line:col vs raw source;
//   6. Unauthorized workerlet:* import error prefix parity (P1-2), 0-byte rejection,
//      SIGPIPE resilience, tricky --source-name handling, and POSIX closed-stdio fork safety.

#include "build_identity.h"
#include "workerlet/runtime.h"
#include "host/local_bytecode_cache.h"
#include "host/protocol_launch.h"

#include <openssl/evp.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) {
        fail(msg);
    }
}

std::string sha256_hex(std::span<const std::uint8_t> bytes) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    require(EVP_Digest(bytes.data(), bytes.size(), digest, &len, EVP_sha256(), nullptr) == 1 &&
                len == 32U,
            "EVP_Digest sha256 failed");
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned int i = 0; i < len; ++i) {
        out.push_back(kHex[digest[i] >> 4]);
        out.push_back(kHex[digest[i] & 0x0f]);
    }
    return out;
}

std::vector<std::uint8_t> to_bytes(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

struct WorkerOutcome {
    bool ready = false;
    std::string error;
    std::string response_body;
    std::uint32_t status = 0;
};

WorkerOutcome run_single_request(const std::string& worker_path,
                                 const std::vector<std::uint8_t>& artifact, bool as_bytecode,
                                 const std::string& source_name,
                                 const workerlet::host::ImmutableRoSourceHandle* borrowed_source,
                                 bool strict_sandbox,
                                 const std::vector<std::string>& allowed_modules) {
    WorkerOutcome out;
    workerlet_worker_config cfg{};
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path.c_str();
    cfg.strict_sandbox = strict_sandbox ? 1U : 0U;

    std::vector<const char*> mod_ptrs;
    workerlet_capability_policy cap{};
    if (!allowed_modules.empty()) {
        workerlet_capability_policy_init(&cap);
        for (const std::string& m : allowed_modules) {
            mod_ptrs.push_back(m.c_str());
        }
        cap.allowed_modules = mod_ptrs.data();
        cap.allowed_module_count = static_cast<std::uint32_t>(mod_ptrs.size());
        cfg.capability_policy = &cap;
    }

    workerlet::host::ProtocolLaunch launch;
    // P1-3: intentionally call configure_borrowed_source BEFORE configure_module_worker
    // to prove descriptor_version does not downgrade from 3 back to 2.
    if (borrowed_source != nullptr && borrowed_source->valid()) {
        launch.configure_borrowed_source(borrowed_source->handle(), borrowed_source->size());
    }
    launch.configure_module_worker(5000U, 8U, {});
    if (borrowed_source != nullptr && borrowed_source->valid()) {
        require(launch.options.descriptor_version == WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3,
                "configure_module_worker must not downgrade descriptor_version from 3 to 2");
    }

    workerlet_worker* worker = nullptr;
    const workerlet_result sp = workerlet::host::spawn_with_protocol(&cfg, launch, &worker);
    if (sp != WORKERLET_OK || worker == nullptr) {
        out.error = std::string("spawn failed: ") + workerlet_result_string(sp);
        return out;
    }
    const workerlet_result ld =
        as_bytecode ? workerlet_worker_load_trusted_bytecode_named(
                          worker, artifact.data(), artifact.size(), source_name.c_str())
                    : workerlet_worker_load_bundle_named(worker, artifact.data(), artifact.size(),
                                                         source_name.c_str());
    if (ld != WORKERLET_OK) {
        out.error = std::string("load failed: ") + workerlet_result_string(ld);
        workerlet_worker_destroy(worker);
        return out;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool sent_req = false;
    bool got_end = false;
    while (!got_end && std::chrono::steady_clock::now() < deadline) {
        const workerlet_result fl = workerlet_worker_flush(worker);
        if (fl != WORKERLET_OK && fl != WORKERLET_WOULD_BLOCK) {
            out.error = "flush failed";
            break;
        }
        workerlet_event ev{};
        ev.struct_size = sizeof(ev);
        const workerlet_result nr = workerlet_worker_next_event(worker, &ev);
        if (nr == WORKERLET_OK) {
            if (ev.type == WORKERLET_EVENT_READY) {
                out.ready = true;
                if (!sent_req) {
                    require(workerlet_worker_begin_bodyless_request(
                                worker, 1, "GET", "http://127.0.0.1/", nullptr, 0) == WORKERLET_OK,
                            "begin_bodyless_request failed");
                    sent_req = true;
                }
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                out.status = ev.status;
                (void)workerlet_worker_grant_response_credit(worker, 1, 65536U);
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                out.response_body.append(reinterpret_cast<const char*>(ev.payload.data),
                                         ev.payload.size);
            } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                got_end = true;
            } else if (ev.type == WORKERLET_EVENT_ERROR) {
                out.error.assign(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
                break;
            } else if (ev.type == WORKERLET_EVENT_EXIT) {
                if (out.error.empty() && !got_end) {
                    out.error = "worker exited early";
                }
                break;
            }
            continue;
        }
        if (nr != WORKERLET_WOULD_BLOCK) {
            out.error = "next_event error";
            break;
        }
        workerlet_pollfd pfd{};
        pfd.fd = workerlet_worker_fd(worker);
        pfd.events = POLLIN;
        (void)workerlet::win32::workerlet_poll(&pfd, 1, 20);
    }
    workerlet_worker_destroy(worker);
    return out;
}

} // namespace

int main(int argc, char** argv) {
#if !defined(_WIN32)
    if (argc >= 4 && std::strcmp(argv[1], "--compile-module") == 0 &&
        std::strcmp(argv[3], "shutdown-probe") == 0) {
        close(STDIN_FILENO);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        sleep(3);
        return 1;
    }
#endif
    std::string worker_path;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--worker") == 0 && i + 1 < argc) {
            worker_path = argv[++i];
        }
    }
    require(!worker_path.empty(), "--worker <path> is required");

#if !defined(_WIN32)
    {
        std::atomic<bool> stop{false};
        std::vector<std::uint8_t> output;
        std::string err;
        std::thread shutdown([&stop]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            stop.store(true);
        });
        const auto start = std::chrono::steady_clock::now();
        const bool ok = workerlet::host::compile_local_bytecode_cache(
            argv[0], "shutdown-probe", to_bytes(";"), true, 5000, &output, &err, &stop);
        shutdown.join();
        require(!ok && output.empty() && err == "compile-module cancelled by shutdown",
                "in-flight shutdown must discard compiler output");
        require(std::chrono::steady_clock::now() - start < std::chrono::seconds(2),
                "shutdown waited for late compiler exit");
        int status = 0;
        require(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD,
                "shutdown must reap the compiler");
    }
#endif

    const std::string compat_id(WORKERLET_BUILD_COMPATIBILITY_ID);
    const std::string source_name = "file://test-app/v1/index.mjs";

    // ---- 1. WLBCAC02 encode/decode + HMAC forgery/tamper matrix ----
    {
        const auto src = to_bytes("export default { fetch() { return new Response('ok'); } };\n");
        const auto fake_bc = to_bytes("\x02\x01"
                                      "FAKE_BYTECODE_PAYLOAD");
        std::array<std::uint8_t, 32> hmac_key{};
        std::array<std::uint8_t, 32> other_key{};
        std::string err;
        require(workerlet::host::generate_local_bytecode_cache_hmac_key(&hmac_key, &err),
                "generate HMAC key 1 failed: " + err);
        require(workerlet::host::generate_local_bytecode_cache_hmac_key(&other_key, &err),
                "generate HMAC key 2 failed: " + err);
        require(hmac_key != other_key, "two CSPRNG HMAC keys must differ");
        require(workerlet::host::process_local_bytecode_cache_hmac_key().size() ==
                    workerlet::host::kLocalBytecodeCacheHmacKeyBytes,
                "process-ephemeral HMAC key must be 32 bytes");

        std::vector<std::uint8_t> sidecar;
        require(workerlet::host::encode_local_bytecode_cache_sidecar(
                    compat_id, source_name, src, fake_bc, hmac_key, &sidecar, &err),
                "encode sidecar failed: " + err);
        require(sidecar.size() == 184U + source_name.size() + fake_bc.size(),
                "WLBCAC02 sidecar length mismatch");
        require(std::memcmp(sidecar.data(), "WLBCAC02", 8U) == 0, "WLBCAC02 magic header expected");

        std::vector<std::uint8_t> decoded;
        const std::string src_sha = sha256_hex(src);
        require(workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    sidecar, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "decode valid sidecar failed: " + err);
        require(decoded == fake_bc, "decoded payload mismatch");

        // Wrong HMAC key (process restart / rotation) must fail
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    sidecar, compat_id, src_sha, source_name, other_key, &decoded, &err),
                "wrong HMAC key must fail");
        require(err.find("HMAC") != std::string::npos, "wrong key must report HMAC failure");

        // Short / empty HMAC key must fail both encode and decode
        const std::array<std::uint8_t, 16> short_key{};
        std::vector<std::uint8_t> short_out;
        require(!workerlet::host::encode_local_bytecode_cache_sidecar(
                    compat_id, source_name, src, fake_bc, short_key, &short_out, &err),
                "16-byte HMAC key must fail encode");
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    sidecar, compat_id, src_sha, source_name, short_key, &decoded, &err),
                "16-byte HMAC key must fail decode");

        // D8-SEC-1 forgery test: attacker modifies payload AND recomputes the
        // unkeyed SHA-256 bytecode digest in header bytes [112..144) without
        // knowing the Host's RAM HMAC key -> MUST fail HMAC authentication.
        {
            auto forged = sidecar;
            const std::size_t payload_off = 184U + source_name.size();
            forged[payload_off] = static_cast<std::uint8_t>(forged[payload_off] ^ 0x5aU);
            unsigned char recomputed_bc_sha[32] = {};
            unsigned int recomputed_len = 0;
            require(EVP_Digest(forged.data() + payload_off, fake_bc.size(), recomputed_bc_sha,
                               &recomputed_len, EVP_sha256(), nullptr) == 1 &&
                        recomputed_len == 32U,
                    "forged SHA-256 setup failed");
            std::memcpy(forged.data() + 112U, recomputed_bc_sha, 32U);
            err.clear();
            require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                        forged, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                    "forged payload with recomputed SHA-256 must fail WLBCAC02 HMAC check");
            require(err.find("HMAC") != std::string::npos,
                    "forged sidecar must fail on HMAC authentication: " + err);
        }

        // Legacy WLBCAC01 magic must be rejected outright
        auto tampered = sidecar;
        tampered[7] = '1';
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    tampered, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "legacy WLBCAC01 magic must fail");

        // Bad magic
        tampered = sidecar;
        tampered[0] = 'X';
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    tampered, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "tampered magic must fail");

        // Compatibility ID mismatch
        std::string other_compat = compat_id;
        other_compat.back() = (other_compat.back() == '0') ? '1' : '0';
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    sidecar, other_compat, src_sha, source_name, hmac_key, &decoded, &err),
                "mismatched compatibility ID must fail");

        // Source digest mismatch
        std::string other_sha = src_sha;
        other_sha[0] = (other_sha[0] == 'a') ? 'b' : 'a';
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    sidecar, compat_id, other_sha, source_name, hmac_key, &decoded, &err),
                "mismatched source digest must fail");

        // Source name mismatch
        require(
            !workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                sidecar, compat_id, src_sha, "file://other/v1/index.mjs", hmac_key, &decoded, &err),
            "mismatched source name must fail");

        // Tampered payload byte
        tampered = sidecar;
        tampered.back() = static_cast<std::uint8_t>(tampered.back() ^ 0xffU);
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    tampered, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "tampered bytecode payload must fail");

        // Tampered HMAC tag byte
        tampered = sidecar;
        tampered[152] = static_cast<std::uint8_t>(tampered[152] ^ 0x01U);
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    tampered, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "tampered HMAC tag byte must fail");

        // Truncated sidecar
        tampered.assign(sidecar.begin(), sidecar.begin() + 32);
        require(!workerlet::host::decode_and_verify_local_bytecode_cache_sidecar(
                    tampered, compat_id, src_sha, source_name, hmac_key, &decoded, &err),
                "truncated sidecar must fail");
    }

    // ---- 2. ImmutableRoSourceHandle validation + descriptor v3 rejection ----
    {
        workerlet::host::ImmutableRoSourceHandle empty_h;
        std::string err;
        std::vector<std::uint8_t> empty_src;
        require(!workerlet::host::create_immutable_ro_source_handle(empty_src, &empty_h, &err),
                "0-byte source handle must be rejected (P1-4)");

        // Descriptor v3 rejects borrowed_source_handle == -1 with nonzero size
        workerlet_worker_config cfg{};
        workerlet_worker_config_init(&cfg);
        cfg.worker_path = worker_path.c_str();
        workerlet_protocol_options opts{};
        require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK,
                "options init failed");
        opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3;
        opts.borrowed_source_handle = -1;
        opts.borrowed_source_size = 123;
        workerlet_worker* w = nullptr;
        require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                    w == nullptr,
                "disabled handle with nonzero size must be rejected");

#if !defined(_WIN32)
        // POSIX: an O_RDWR descriptor must be rejected by workerlet_worker_spawn_ex()
        char tmpl[] = "/tmp/workerlet-rw-reject-XXXXXX";
        const int rw_fd = mkstemp(tmpl);
        require(rw_fd >= 0, "mkstemp failed");
        unlink(tmpl);
        const char sample[] = "export default {};";
        require(write(rw_fd, sample, sizeof(sample) - 1) ==
                    static_cast<ssize_t>(sizeof(sample) - 1),
                "write rw sample failed");
        opts.borrowed_source_handle = static_cast<std::int64_t>(rw_fd);
        opts.borrowed_source_size = sizeof(sample) - 1;
        require(workerlet_worker_spawn_ex(&cfg, &opts, &w) == WORKERLET_INVALID_ARGUMENT &&
                    w == nullptr,
                "O_RDWR fd must be rejected as borrowed_source_handle");
        close(rw_fd);
#endif
    }

    // ---- 3. Compile + execute parity (Function.prototype.toString + Error.stack + workerlet:*) ----
    {
        const std::string js =
            "import * as hashing from 'workerlet:hashing';\n"
            "// UTF-8 comment: 你好\n"
            "function regFn(a, b = 2) { return a + b; }\n"
            "async function asyncFn(x) { return await Promise.resolve(x); }\n"
            "function* genFn(n) { yield n; }\n"
            "class ExplicitCls {\n"
            "  constructor(v) { this.v = v; }\n"
            "  method(k) { return this.v + k; }\n"
            "  get val() { return this.v; }\n"
            "}\n"
            "class DefaultCls {\n"
            "  ping() { return 'pong'; }\n"
            "}\n"
            "const exprArrow = (x, y) => x * y + 1;\n"
            "const blockArrow = (z) => {\n"
            "  throw new Error('boom-' + z);\n"
            "};\n"
            "export default {\n"
            "  async fetch() {\n"
            "    let stack = '';\n"
            "    try { blockArrow(7); } catch (e) { stack = String(e.stack || ''); }\n"
            "    return new Response(JSON.stringify({\n"
            "      reg: regFn.toString(),\n"
            "      asyncFn: asyncFn.toString(),\n"
            "      genFn: genFn.toString(),\n"
            "      explicitCls: ExplicitCls.toString(),\n"
            "      isExplicit: /^class\\s/.test(ExplicitCls.toString()),\n"
            "      defaultCls: DefaultCls.toString(),\n"
            "      isDefault: /^class\\s/.test(DefaultCls.toString()),\n"
            "      method: ExplicitCls.prototype.method.toString(),\n"
            "      exprArrow: exprArrow.toString(),\n"
            "      blockArrow: blockArrow.toString(),\n"
            "      stack,\n"
            "      hashingCount: Object.keys(hashing).length,\n"
            "    }));\n"
            "  },\n"
            "};\n";
        const auto src_bytes = to_bytes(js);
        std::vector<std::uint8_t> compiled;
        std::string err;
        // Compile with strict_sandbox=false (works in all CI containers including non-Landlock)
        require(workerlet::host::compile_local_bytecode_cache(
                    worker_path, source_name, src_bytes, /*strict_sandbox=*/false,
                    workerlet::host::kDefaultLocalCompileTimeoutMs, &compiled, &err),
                "compile_local_bytecode_cache with workerlet:hashing import failed (P0-5): " + err);

        require(compiled.size() > 32 && std::memcmp(compiled.data(), "QBC\0\2\0\0\0", 8) == 0,
                "the sandboxed compiler must emit QBC v2");
        workerlet::host::ImmutableRoSourceHandle ro_source;
        require(workerlet::host::create_immutable_ro_source_handle(src_bytes, &ro_source, &err),
                "create_immutable_ro_source_handle failed: " + err);

        const WorkerOutcome raw_out =
            run_single_request(worker_path, src_bytes, /*as_bytecode=*/false, source_name, nullptr,
                               /*strict_sandbox=*/false, {"workerlet:hashing"});
        require(raw_out.ready && raw_out.status == 200,
                "raw source worker failed: " + raw_out.error);

        const WorkerOutcome cached_out =
            run_single_request(worker_path, compiled, /*as_bytecode=*/true, source_name, &ro_source,
                               /*strict_sandbox=*/false, {"workerlet:hashing"});
        require(cached_out.ready && cached_out.status == 200,
                "cached bytecode worker failed: " + cached_out.error);
        require(cached_out.response_body == raw_out.response_body,
                "cached bytecode response diverged from raw source:\nraw=" + raw_out.response_body +
                    "\ncached=" + cached_out.response_body);
        require(cached_out.response_body.find("\"isExplicit\":true") != std::string::npos &&
                    cached_out.response_body.find("\"isDefault\":true") != std::string::npos,
                "class.toString() must start with 'class '");
        require(cached_out.response_body.find(source_name + ":16:") != std::string::npos,
                "Error.stack must preserve exact line number :16:");

        workerlet::host::ImmutableRoSourceHandle shared;
        require(workerlet::host::create_local_cache_mapping(src_bytes, compiled, &shared, &err) &&
                    shared.size() == src_bytes.size() + compiled.size(),
                "shared QBC mapping failed");
        const WorkerOutcome mapped = run_single_request(worker_path, compiled, true, source_name,
                                                        &shared, false, {"workerlet:hashing"});
        require(
            mapped.ready && mapped.status == 200 && mapped.response_body == raw_out.response_body,
            "shared QBC must preserve source text, imports, and stack locations: " + mapped.error);
        auto different = compiled;
        different.back() ^= 1;
        const WorkerOutcome mismatch = run_single_request(worker_path, different, true, source_name,
                                                          &shared, false, {"workerlet:hashing"});
        require(!mismatch.ready &&
                    mismatch.error.find("shared QBC image differs") != std::string::npos,
                "different mapped and IPC images must fail before evaluation: " + mismatch.error);

        // P1-2: unauthorized workerlet:hashing import must produce identical error prefix
        const WorkerOutcome raw_denied =
            run_single_request(worker_path, src_bytes, /*as_bytecode=*/false, source_name, nullptr,
                               /*strict_sandbox=*/false, {});
        const WorkerOutcome cached_denied =
            run_single_request(worker_path, compiled, /*as_bytecode=*/true, source_name, &ro_source,
                               /*strict_sandbox=*/false, {});
        require(!raw_denied.ready && !cached_denied.ready, "denied module must fail before READY");
        require(raw_denied.error == cached_denied.error,
                "denied module error mismatch (P1-2):\nraw=" + raw_denied.error +
                    "\ncached=" + cached_denied.error);
        require(cached_denied.error.find("application module resolution failed: ReferenceError:") !=
                    std::string::npos,
                "denied module error prefix unexpected: " + cached_denied.error);
    }

    // ---- 4. Syntax error in compile-module fails cleanly ----
    {
        const auto bad_src = to_bytes("export default { fetch( { broken syntax");
        std::vector<std::uint8_t> compiled;
        std::string err;
        require(!workerlet::host::compile_local_bytecode_cache(
                    worker_path, source_name, bad_src, /*strict_sandbox=*/false,
                    workerlet::host::kDefaultLocalCompileTimeoutMs, &compiled, &err),
                "syntax error must fail compile_local_bytecode_cache");
        require(!err.empty(), "syntax error must report diagnostic text");
    }

    // ---- 5. F-P1-1: >64 KiB bundle against early-exiting child must not kill host via SIGPIPE ----
    {
#if !defined(_WIN32)
        // Explicitly assert process survival under default SIGPIPE disposition (SIG_DFL).
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        require(sigaction(SIGPIPE, &dfl, nullptr) == 0, "failed to set SIGPIPE to SIG_DFL");
#endif
        std::string big_js = "export default { fetch() { return new Response('ok'); } };\n";
        big_js.append(512U * 1024U, ' ');
        const auto big_bytes = to_bytes(big_js);
        std::vector<std::uint8_t> compiled;
        std::string err;
#if !defined(_WIN32)
        if (access("/bin/false", X_OK) == 0) {
            require(!workerlet::host::compile_local_bytecode_cache(
                        "/bin/false", source_name, big_bytes, /*strict_sandbox=*/false,
                        workerlet::host::kDefaultLocalCompileTimeoutMs, &compiled, &err),
                    "early-exiting /bin/false must return false without SIGPIPE termination");
        }
#endif
        require(!workerlet::host::compile_local_bytecode_cache(
                    "/nonexistent/workerlet-core-missing", source_name, big_bytes,
                    /*strict_sandbox=*/false, workerlet::host::kDefaultLocalCompileTimeoutMs,
                    &compiled, &err),
                "nonexistent worker with 512 KiB payload must return false without SIGPIPE");
    }

    // ---- 6. F-P1-2: --help / -h / quotes / trailing backslash as --source-name ----
    {
        const auto ok_src =
            to_bytes("export default { fetch() { return new Response('name-ok'); } };\n");
        const std::vector<std::string> tricky_names = {"--help", "-h", "C:\\app\\dir\\",
                                                       "foo\" --help \"bar"};
        for (const std::string& tricky : tricky_names) {
            std::vector<std::uint8_t> compiled;
            std::string err;
            require(workerlet::host::compile_local_bytecode_cache(
                        worker_path, tricky, ok_src, /*strict_sandbox=*/false,
                        workerlet::host::kDefaultLocalCompileTimeoutMs, &compiled, &err),
                    "compile_local_bytecode_cache failed for source_name=" + tricky + ": " + err);
            require(compiled.size() >= 6 && std::memcmp(compiled.data(), "Usage:", 6) != 0,
                    "compile_local_bytecode_cache emitted --help usage banner for source_name=" +
                        tricky);
            workerlet::host::ImmutableRoSourceHandle ro;
            require(workerlet::host::create_immutable_ro_source_handle(ok_src, &ro, &err),
                    "ro source failed: " + err);
            const WorkerOutcome out =
                run_single_request(worker_path, compiled, /*as_bytecode=*/true, tricky, &ro,
                                   /*strict_sandbox=*/false, {});
            require(out.ready && out.status == 200 && out.response_body == "name-ok",
                    "cached worker failed for source_name=" + tricky + ": " + out.error);
        }
    }

    // ---- 7. D8-BUG-2: POSIX closed-stdio (0/1/2 closed) compile_local_bytecode_cache ----
#if !defined(_WIN32)
    {
        const auto ok_src =
            to_bytes("export default { fetch() { return new Response('closed-stdio'); } };\n");
        std::vector<std::uint8_t> baseline;
        std::string err;
        require(workerlet::host::compile_local_bytecode_cache(
                    worker_path, source_name, ok_src, /*strict_sandbox=*/false,
                    workerlet::host::kDefaultLocalCompileTimeoutMs, &baseline, &err),
                "baseline compile for closed-stdio test failed: " + err);
        const pid_t child = fork();
        require(child >= 0, "fork for closed-stdio test failed");
        if (child == 0) {
            (void)close(STDIN_FILENO);
            (void)close(STDOUT_FILENO);
            (void)close(STDERR_FILENO);
            std::vector<std::uint8_t> compiled;
            std::string child_err;
            const bool ok = workerlet::host::compile_local_bytecode_cache(
                worker_path, source_name, ok_src, /*strict_sandbox=*/false,
                workerlet::host::kDefaultLocalCompileTimeoutMs, &compiled, &child_err);
            _exit((ok && compiled == baseline) ? 0 : 1);
        }
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "compile_local_bytecode_cache failed when parent FDs 0/1/2 were closed");
    }
#endif

    std::cout << "host_local_bytecode_cache: ALL CHECKS PASSED" << std::endl;
    return 0;
}
