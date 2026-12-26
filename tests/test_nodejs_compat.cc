// Comprehensive v0.7.0 nodejs_compat and service_worker_syntax contract suite.
// Verifies N0..N4 and all 7 security invariants (ENV-ISO-01, ALS-ISO-01,
// BUF-ISO-01, PATH-ISO-01, NEXTTICK-01, ZLIB-QUOTA-01, PROTO-ISO-01) plus
// strict Linux sandbox OpenSSL & miniz execution.

#include "workerlet/runtime.h"
#include "common/win32_compat.h"
#include "host/binding_compile.h"
#include "host/config.h"
#include "host/host_config_model.h"
#include "host/local_dev_host.h"
#include "host/policy_compiler.h"
#include "host/secret_snapshot.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void fail(const std::string& msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond)
        fail(msg);
}

struct WorkerSession {
    workerlet_worker* worker = nullptr;
    bool ready = false;
    bool failed = false;
    std::string error;
    uint32_t effective_caps = 0;

    ~WorkerSession() {
        if (worker)
            workerlet_worker_destroy(worker);
    }

    void pump_until_ready() {
        for (int i = 0; i < 400 && !ready && !failed; ++i) {
            workerlet_result f = workerlet_worker_flush(worker);
            require(f == WORKERLET_OK || f == WORKERLET_WOULD_BLOCK,
                    std::string("flush failed: ") + workerlet_result_string(f));
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_READY) {
                    ready = true;
                    workerlet_protocol_info info{};
                    info.struct_size = sizeof(info);
                    if (workerlet_worker_get_protocol_info(worker, &info, sizeof(info)) ==
                        WORKERLET_OK) {
                        effective_caps = info.effective_capabilities;
                    }
                    return;
                }
                if (ev.type == WORKERLET_EVENT_ERROR) {
                    failed = true;
                    if (ev.payload.data && ev.payload.size) {
                        error.assign(reinterpret_cast<const char*>(ev.payload.data),
                                     ev.payload.size);
                    }
                    return;
                }
                if (ev.type == WORKERLET_EVENT_EXIT) {
                    failed = true;
                    error = "worker exited before READY";
                    return;
                }
            } else if (r == WORKERLET_WOULD_BLOCK) {
                workerlet_pollfd pfd{};
                pfd.fd = workerlet_worker_fd(worker);
                pfd.events = POLLIN;
                workerlet::win32::workerlet_poll(&pfd, 1, 25);
            } else {
                failed = true;
                error = workerlet_result_string(r);
                return;
            }
        }
        if (!ready && !failed) {
            failed = true;
            error = "READY timeout";
        }
    }

    std::pair<uint16_t, std::string> send_request(uint64_t req_id, const char* method,
                                                  const char* url, const std::string& body = {}) {
        bool body_sent = body.empty();
        if (body.empty()) {
            require(workerlet_worker_begin_bodyless_request(worker, req_id, method, url, nullptr,
                                                            0) == WORKERLET_OK,
                    "begin_bodyless_request failed");
        } else {
            require(workerlet_worker_begin_request(worker, req_id, method, url, nullptr, 0) ==
                        WORKERLET_OK,
                    "begin_request failed");
        }

        uint16_t status = 0;
        std::string resp_body;
        bool done = false;
        for (int i = 0; i < 600 && !done; ++i) {
            workerlet_result f = workerlet_worker_flush(worker);
            require(f == WORKERLET_OK || f == WORKERLET_WOULD_BLOCK, "flush failed");
            workerlet_event ev{};
            ev.struct_size = sizeof(ev);
            workerlet_result r = workerlet_worker_next_event(worker, &ev);
            if (r == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_LOG && ev.payload.data && ev.payload.size) {
                    std::fprintf(stderr, "[worker log] %.*s\n", static_cast<int>(ev.payload.size),
                                 reinterpret_cast<const char*>(ev.payload.data));
                }
                if (ev.type == WORKERLET_EVENT_REQUEST_TIMEOUT) {
                    fail("request " + std::to_string(req_id) + " timed out in worker");
                }
                if (ev.request_id == req_id) {
                    if (ev.type == WORKERLET_EVENT_REQUEST_CREDIT && !body_sent &&
                        ev.credit >= body.size()) {
                        require(workerlet_worker_write_request(
                                    worker, req_id, reinterpret_cast<const uint8_t*>(body.data()),
                                    body.size()) == WORKERLET_OK,
                                "write_request failed");
                        require(workerlet_worker_end_request(worker, req_id) == WORKERLET_OK,
                                "end_request failed");
                        body_sent = true;
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_HEAD) {
                        status = static_cast<uint16_t>(ev.status);
                        require(workerlet_worker_grant_response_credit(
                                    worker, req_id, 256u * 1024u) == WORKERLET_OK,
                                "grant_response_credit failed");
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_BODY && ev.payload.data &&
                               ev.payload.size) {
                        resp_body.append(reinterpret_cast<const char*>(ev.payload.data),
                                         ev.payload.size);
                    } else if (ev.type == WORKERLET_EVENT_RESPONSE_END) {
                        done = true;
                    } else if (ev.type == WORKERLET_EVENT_ERROR) {
                        std::string msg =
                            (ev.payload.data && ev.payload.size)
                                ? std::string(reinterpret_cast<const char*>(ev.payload.data),
                                              ev.payload.size)
                                : "request error";
                        fail("request " + std::to_string(req_id) + " failed: " + msg);
                    }
                } else if (ev.type == WORKERLET_EVENT_EXIT) {
                    fail("worker exited unexpectedly during request");
                }
            } else if (r == WORKERLET_WOULD_BLOCK) {
                workerlet_pollfd pfd{};
                pfd.fd = workerlet_worker_fd(worker);
                pfd.events = POLLIN;
                workerlet::win32::workerlet_poll(&pfd, 1, 25);
            } else {
                fail(std::string("next_event failed: ") + workerlet_result_string(r));
            }
        }
        require(done, "request timed out");
        return {status, resp_body};
    }
};

void spawn_worker(const char* worker_path, const std::string& bundle, uint32_t compat_caps,
                  bool strict_sandbox, const std::vector<std::pair<std::string, std::string>>& env,
                  WorkerSession* out) {
    workerlet_worker_config cfg{};
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.strict_sandbox = strict_sandbox ? 1 : 0;
    cfg.request_timeout_ms = 10000;

    workerlet_capability_policy cap{};
    workerlet_capability_policy_init(&cap);
    std::vector<workerlet_env_entry> env_entries;
    std::vector<workerlet_permission_rule> rules;
    if (!env.empty()) {
        env_entries.reserve(env.size());
        rules.reserve(env.size());
        uint32_t rid = 1;
        for (const auto& kv : env) {
            workerlet_env_entry e{};
            workerlet_env_entry_init(&e);
            e.name = kv.first.c_str();
            e.value = kv.second.c_str();
            env_entries.push_back(e);

            workerlet_permission_rule r{};
            workerlet_permission_rule_init(&r);
            r.action = WORKERLET_PERMISSION_ALLOW;
            r.permission = WORKERLET_PERMISSION_ENV;
            r.resource = kv.first.c_str();
            r.rule_id = rid++;
            rules.push_back(r);
        }
        cap.env_entries = env_entries.data();
        cap.env_entry_count = static_cast<uint32_t>(env_entries.size());
        cap.rules = rules.data();
        cap.rule_count = static_cast<uint32_t>(rules.size());
        cfg.capability_policy = &cap;
    }

    workerlet_protocol_options opts{};
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities = compat_caps;
    workerlet_result spawn_rc = WORKERLET_OK;
    if ((compat_caps & WORKERLET_PROTOCOL_CAP_MODULE_WORKER) != 0) {
        workerlet_module_worker_options mw{};
        mw.struct_size = sizeof(mw);
        mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
        mw.tail_timeout_ms = 2000;
        mw.max_active_tails = 8;
        opts.module_worker = &mw;
        spawn_rc = workerlet_worker_spawn_ex(&cfg, &opts, &out->worker);
    } else {
        spawn_rc = workerlet_worker_spawn_ex(&cfg, &opts, &out->worker);
    }
    require(spawn_rc == WORKERLET_OK,
            std::string("spawn_ex failed: ") + workerlet_result_string(spawn_rc));

    require(workerlet_worker_load_bundle_named(out->worker,
                                               reinterpret_cast<const uint8_t*>(bundle.data()),
                                               bundle.size(), "index.js") == WORKERLET_OK,
            "load_bundle failed");
    out->pump_until_ready();
}

void test_config_and_protocol_gating(const char* worker_path) {
    // 1. descriptor_version == 1 must reject NODEJS_COMPAT and SERVICE_WORKER.
    workerlet_worker_config cfg{};
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    workerlet_protocol_options v1{};
    require(workerlet_protocol_options_init(&v1, sizeof(v1)) == WORKERLET_OK, "init v1");
    v1.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION;
    v1.capabilities = WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT;
    workerlet_worker* bad = nullptr;
    require(workerlet_worker_spawn_ex(&cfg, &v1, &bad) == WORKERLET_INVALID_ARGUMENT,
            "descriptor v1 must reject NODEJS_COMPAT");
    v1.capabilities = WORKERLET_PROTOCOL_CAP_SERVICE_WORKER;
    require(workerlet_worker_spawn_ex(&cfg, &v1, &bad) == WORKERLET_INVALID_ARGUMENT,
            "descriptor v1 must reject SERVICE_WORKER");

    // 1b. F1: SERVICE_WORKER without MODULE_WORKER must be rejected at C ABI.
    workerlet_protocol_options v2_sw_only{};
    require(workerlet_protocol_options_init(&v2_sw_only, sizeof(v2_sw_only)) == WORKERLET_OK,
            "init v2_sw_only");
    v2_sw_only.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    v2_sw_only.capabilities = WORKERLET_PROTOCOL_CAP_SERVICE_WORKER;
    require(workerlet_worker_spawn_ex(&cfg, &v2_sw_only, &bad) == WORKERLET_INVALID_ARGUMENT,
            "SERVICE_WORKER without MODULE_WORKER must be rejected");

    // 2. workerlet/app-v3 accepts compatibility.{date,flags}; app-v2 rejects it.
    const std::string v3_ok = R"({
        "apiVersion": "workerlet/app-v3",
        "compatibility": {
            "date": "2026-08-20",
            "flags": ["nodejs_compat", "service_worker_syntax"]
        }
    })";
    require(
        workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kApplication, v3_ok)
            .ok,
        "app-v3 compatibility must validate");

    const std::string v2_bad = R"({
        "apiVersion": "workerlet/app-v2",
        "compatibility": { "flags": ["nodejs_compat"] }
    })";
    require(!workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kApplication,
                                                   v2_bad)
                 .ok,
            "app-v2 must reject compatibility");

    const std::string future_date = R"({
        "apiVersion": "workerlet/app-v3",
        "compatibility": { "date": "2099-01-01" }
    })";
    require(!workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kApplication,
                                                   future_date)
                 .ok,
            "future compatibility.date must be rejected");

    const std::string dup_flag = R"({
        "apiVersion": "workerlet/app-v3",
        "compatibility": { "flags": ["nodejs_compat", "nodejs_compat"] }
    })";
    require(!workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kApplication,
                                                   dup_flag)
                 .ok,
            "duplicate compatibility.flags must be rejected");

    // 3. Policy compiler digest changes when compatibility.flags toggles & respects allowedFlags.
    workerlet::host::AppRequest app_off;
    app_off.module_worker = true;
    workerlet::host::AppRequest app_on = app_off;
    app_on.compatibility_date = "2026-08-20";
    app_on.compatibility_flags = {"nodejs_compat"};

    workerlet::host::HostPolicy host_policy;
    host_policy.max_workers = 4;
    const auto res_off = workerlet::host::compile_policy(host_policy, app_off, {});
    const auto res_on = workerlet::host::compile_policy(host_policy, app_on, {});
    require(res_off.ok && res_on.ok, "compile_policy failed");
    require(!res_off.effective.nodejs_compat && res_on.effective.nodejs_compat,
            "effective.nodejs_compat mismatch");
    require(res_off.effective.effective_digest != res_on.effective.effective_digest,
            "toggling nodejs_compat must change effective_digest");
    require(res_off.effective.app_config_digest != res_on.effective.app_config_digest,
            "toggling nodejs_compat must change app_config_digest");

    host_policy.has_allowed_compatibility_flags = true;
    host_policy.allowed_compatibility_flags = {"service_worker_syntax"};
    const auto res_denied = workerlet::host::compile_policy(host_policy, app_on, {});
    require(!res_denied.ok, "Host maximums.compatibility.allowedFlags must deny nodejs_compat");

    // 3b. F1: Policy compiler rejects service_worker_syntax when module_worker is false (app-v2).
    workerlet::host::AppRequest app_v2_sw;
    app_v2_sw.module_worker = false;
    app_v2_sw.compatibility_flags = {"service_worker_syntax"};
    const auto res_sw_v2 = workerlet::host::compile_policy(host_policy, app_v2_sw, {});
    require(!res_sw_v2.ok && res_sw_v2.error.find("workerlet/app-v3") != std::string::npos,
            "service_worker_syntax without module_worker must fail closed: " + res_sw_v2.error);

    // 3c. F1 Host CLI path: LocalDevHost rejects workerlet/app-v2 + --compat-flag service_worker_syntax.
    workerlet::host::LocalDevHostOptions local_opts;
    local_opts.worker_path = worker_path;
    local_opts.listen = "127.0.0.1:0";
    local_opts.workers_override = 1;
    local_opts.workerlet_json_text = R"({"apiVersion":"workerlet/app-v2"})";
    local_opts.compat_flags = {"service_worker_syntax"};
    workerlet::host::LocalDevHost local_host(local_opts);
    std::string local_err;
    const std::string sw_stub =
        "addEventListener('fetch', (e) => e.respondWith(new Response('ok')));";
    const std::vector<std::uint8_t> sw_bytes(sw_stub.begin(), sw_stub.end());
    require(!local_host.start(sw_bytes, &local_err) &&
                local_err.find("workerlet/app-v3") != std::string::npos,
            "LocalDevHost must reject app-v2 + service_worker_syntax: " + local_err);
}

void test_default_pure_web_purity(const char* worker_path) {
    const std::string bundle = R"JS(
        export default {
            async fetch() {
                const ok =
                    typeof globalThis.Buffer === 'undefined' &&
                    typeof globalThis.process === 'undefined' &&
                    typeof globalThis.global === 'undefined' &&
                    typeof globalThis.setImmediate === 'undefined';
                return new Response(ok ? 'PURE_OK' : 'POLLUTED', { status: 200 });
            }
        };
    )JS";
    WorkerSession sess;
    spawn_worker(worker_path, bundle, 0, false, {}, &sess);
    require(sess.ready, "pure web worker failed READY: " + sess.error);
    require((sess.effective_caps & WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT) == 0,
            "pure web worker unexpectedly announced NODEJS_COMPAT");
    auto [status, body] = sess.send_request(1, "GET", "http://local/");
    require(status == 200 && body == "PURE_OK", "pure web globals polluted: " + body);

    // Without nodejs_compat, importing node:crypto must fail closed.
    WorkerSession denied;
    spawn_worker(
        worker_path,
        "import crypto from 'node:crypto'; export default { fetch() { return new Response('x'); } };",
        0, false, {}, &denied);
    require(denied.failed, "node:crypto must fail without nodejs_compat");
}

void test_globals_core_als_crypto_zlib_stream(const char* worker_path) {
    const std::string bundle = R"JS(
        import cryptoA, { createHash, createHmac, randomBytes, randomInt, timingSafeEqual,
                          pbkdf2Sync, scryptSync, hkdfSync, createCipheriv, createDecipheriv,
                          createSecretKey, hash as oneShotHash, generateKeyPairSync } from 'node:crypto';
        import cryptoBare from 'crypto';
        import path, { join, resolve, extname, posix, win32 } from 'path';
        import { EventEmitter } from 'node:events';
        import util, { inspect, format, promisify, isDeepStrictEqual } from 'util';
        import utilTypes from 'node:util/types';
        import { fileURLToPath, pathToFileURL, parse as urlParse } from 'node:url';
        import qs from 'node:querystring';
        import assert from 'node:assert/strict';
        import { StringDecoder } from 'node:string_decoder';
        import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
        import dc from 'node:diagnostics_channel';
        import { isIP, isIPv4, isIPv6, connect as netConnect } from 'node:net';
        import mod from 'node:module';
        import os from 'node:os';
        import tty from 'node:tty';
        import zlib from 'node:zlib';
        import stream, { Readable, Writable, Duplex, Transform, PassThrough } from 'node:stream';
        import { pipeline as pipelinePromise } from 'node:stream/promises';
        import { text as consumeText } from 'node:stream/consumers';

        // ALS-ISO-01: top-level enterWith must throw TypeError.
        const als = new AsyncLocalStorage();
        let topLevelEnterThrew = false;
        try {
            als.enterWith({ bad: true });
        } catch (e) {
            topLevelEnterThrew = e instanceof TypeError;
        }
        assert.equal(topLevelEnterThrew, true);

        // ENV-ISO-01: top-level process.env write must throw TypeError.
        let topLevelEnvWriteThrew = false;
        try {
            process.env.MUTATE_TOP = 'nope';
        } catch (e) {
            topLevelEnvWriteThrew = e instanceof TypeError;
        }
        assert.equal(topLevelEnvWriteThrew, true);

        export default {
            async fetch(request) {
                const u = new URL(request.url);

                if (u.pathname === '/env-iso') {
                    const reqTag = u.searchParams.get('tag');
                    const hadPrev = 'REQ_LOCAL_SECRET' in process.env;
                    const baseVal = process.env.BASE_TOKEN;
                    process.env.REQ_LOCAL_SECRET = reqTag;
                    const afterSet = process.env.REQ_LOCAL_SECRET;
                    return new Response(JSON.stringify({ hadPrev, baseVal, afterSet }));
                }

                if (u.pathname === '/als') {
                    const id = u.searchParams.get('id');
                    const payload = await als.run({ reqId: id }, async () => {
                        const beforeBody = als.getStore().reqId;
                        const txt = await request.text(); // passive stream observation!
                        const afterBody = als.getStore().reqId;
                        await new Promise((r) => setTimeout(r, 5));
                        const afterTimer = als.getStore().reqId;
                        const afterTick = await new Promise((r) => process.nextTick(() => r(als.getStore().reqId)));
                        const afterImm = await new Promise((r) => setImmediate(() => r(als.getStore().reqId)));
                        const inExit = als.exit(() => als.getStore());
                        return { beforeBody, txt, afterBody, afterTimer, afterTick, afterImm, inExit };
                    });
                    assert.equal(als.getStore(), undefined);
                    return new Response(JSON.stringify(payload));
                }

                if (u.pathname === '/async-crypto-ctx') {
                    const tag = u.searchParams.get('tag');
                    const out = await als.run({ req: tag }, async () => {
                        process.env.REQ_KDF_MARKER = tag;
                        const timerRes = await new Promise((resolve) =>
                            setTimeout(() => resolve({
                                env: process.env.REQ_KDF_MARKER,
                                als: als.getStore()?.req,
                            }), 5),
                        );
                        const pbkdf2Res = await new Promise((resolve, reject) =>
                            cryptoA.pbkdf2('pw', 'salt', 100, 16, 'sha256', (err, key) => {
                                if (err) return reject(err);
                                resolve({
                                    len: key.length,
                                    env: process.env.REQ_KDF_MARKER,
                                    als: als.getStore()?.req,
                                });
                            }),
                        );
                        const scryptRes = await new Promise((resolve, reject) =>
                            cryptoA.scrypt('pw', 'salt', 16, { N: 1024, r: 8, p: 1 }, (err, key) => {
                                if (err) return reject(err);
                                resolve({
                                    len: key.length,
                                    env: process.env.REQ_KDF_MARKER,
                                    als: als.getStore()?.req,
                                });
                            }),
                        );
                        const hkdfRes = await new Promise((resolve, reject) =>
                            cryptoA.hkdf('sha256', 'ikm', 'salt', 'info', 16, (err, key) => {
                                if (err) return reject(err);
                                resolve({
                                    len: key.byteLength,
                                    env: process.env.REQ_KDF_MARKER,
                                    als: als.getStore()?.req,
                                });
                            }),
                        );
                        return {
                            timer: timerRes,
                            pbkdf2: pbkdf2Res,
                            scrypt: scryptRes,
                            hkdf: hkdfRes,
                            afterAllEnv: process.env.REQ_KDF_MARKER,
                            afterAllAls: als.getStore()?.req,
                        };
                    });
                    return new Response(JSON.stringify(out));
                }

                if (u.pathname === '/suite') {
                    // 1. Singleton identity, F6 getBuiltinModule export shapes & fail-closed probes
                    assert.equal(cryptoA.createHash, cryptoBare.createHash);
                    assert.equal(process.getBuiltinModule('crypto').createHash, createHash);
                    assert.equal(process.getBuiltinModule('fs'), undefined);
                    assert.equal(typeof process.getBuiltinModule('events'), 'function');
                    assert.equal(typeof process.getBuiltinModule('node:events'), 'function');
                    const EvCtor = process.getBuiltinModule('events');
                    assert.equal(new EvCtor() instanceof EventEmitter, true);
                    assert.equal(typeof process.getBuiltinModule('assert'), 'function');
                    process.getBuiltinModule('assert')(true);
                    assert.equal(typeof process.getBuiltinModule('assert/strict'), 'function');
                    assert.equal(typeof process.getBuiltinModule('node:assert/strict'), 'function');
                    assert.equal(typeof process.getBuiltinModule('module'), 'function');
                    assert.equal(typeof process.getBuiltinModule('module').createRequire, 'function');
                    assert.equal(typeof process.getBuiltinModule('stream'), 'function');
                    assert.equal(process.getBuiltinModule('stream').Readable, Readable);
                    assert.equal(process.getBuiltinModule('process'), process);
                    assert.equal(process.getBuiltinModule('node:process'), process);
                    assert.equal(mod.isBuiltin('fs'), true);
                    assert.equal(mod.isBuiltin('node:crypto'), true);
                    const req = mod.createRequire('/');
                    assert.equal(req('path').join, join);
                    assert.equal(typeof req('events'), 'function');
                    assert.equal(typeof req('stream'), 'function');
                    assert.equal(typeof req('module'), 'function');
                    assert.equal(req('process'), process);
                    assert.throws(() => req('fs'), { code: 'ERR_UNSUPPORTED_NODE_MODULE' });

                    // 2. BUF-ISO-01: allocUnsafe zero-filled + independent backing buffers
                    const b1 = Buffer.allocUnsafe(64);
                    const b2 = Buffer.allocUnsafeSlow(64);
                    assert.notEqual(b1.buffer, b2.buffer);
                    assert.equal(b1.byteOffset, 0);
                    for (let i = 0; i < 64; i++) assert.equal(b1[i], 0);
                    assert.equal(Buffer.from('hello world', 'utf8').toString('base64url'), 'aGVsbG8gd29ybGQ');
                    assert.equal(Buffer.from('aGVsbG8gd29ybGQ', 'base64url').toString('utf8'), 'hello world');
                    assert.equal(Buffer.from('deadbeef', 'hex').readUInt32BE(0), 0xdeadbeef);

                    // 3. PATH-ISO-01 + core modules
                    assert.equal(process.cwd(), '/');
                    assert.equal(path.sep, '/');
                    assert.equal(join('/a/b', '../c/file.txt'), '/a/c/file.txt');
                    assert.equal(extname('archive.tar.gz'), '.gz');
                    assert.equal(win32.join('C:\\foo', 'bar'), 'C:\\foo\\bar');
                    assert.equal(utilTypes.isUint8Array(new Uint8Array(2)), true);
                    assert.equal(utilTypes.isDate(new Date()), true);
                    assert.equal(isDeepStrictEqual({ a: [1, 2] }, { a: [1, 2] }), true);
                    assert.equal(format('hi %s %d', 'workerlet', 7), 'hi workerlet 7');
                    assert.equal(qs.stringify({ a: '1', b: 'x y' }), 'a=1&b=x%20y');
                    assert.equal(fileURLToPath('file:///tmp/demo.txt'), '/tmp/demo.txt');
                    assert.equal(isIP('127.0.0.1'), 4);
                    assert.equal(isIP('::1'), 6);
                    assert.equal(isIP('not-an-ip'), 0);
                    assert.throws(() => netConnect(), { code: 'ERR_METHOD_NOT_IMPLEMENTED' });
                    assert.equal(os.platform(), 'linux');
                    assert.equal(tty.isatty(1), false);
                    const sd = new StringDecoder('utf8');
                    const euro = Buffer.from('€');
                    assert.equal(sd.write(euro.subarray(0, 2)) + sd.end(euro.subarray(2)), '€');

                    // 4. diagnostics_channel
                    const tc = dc.tracingChannel('test.op');
                    const traceEvents = [];
                    tc.subscribe({
                        start(ctx) { traceEvents.push('start:' + ctx.op); },
                        end(ctx) { traceEvents.push('end:' + ctx.result); },
                    });
                    const res = tc.traceSync(() => 42, { op: 'calc' });
                    assert.equal(res, 42);
                    assert.deepEqual(traceEvents, ['start:calc', 'end:42']);

                    // 5. OpenSSL node:crypto (in strict sandbox!)
                    assert.equal(
                        createHash('sha256').update('hello').digest('hex'),
                        '2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824',
                    );
                    assert.equal(
                        oneShotHash('sha256', 'hello', 'hex'),
                        '2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824',
                    );
                    const mac = createHmac('sha256', createSecretKey(Buffer.from('secret')))
                        .update('payload')
                        .digest('hex');
                    assert.equal(mac.length, 64);
                    const rbytes = randomBytes(32);
                    assert.equal(rbytes.length, 32);
                    const ri = randomInt(10, 20);
                    assert.equal(ri >= 10 && ri < 20, true);
                    assert.equal(timingSafeEqual(Buffer.from('abcd'), Buffer.from('abcd')), true);
                    assert.equal(timingSafeEqual(Buffer.from('abcd'), Buffer.from('abce')), false);
                    assert.equal(pbkdf2Sync('pass', 'salt', 1000, 32, 'sha256').length, 32);
                    assert.equal(scryptSync('pass', 'salt', 32, { N: 1024, r: 8, p: 1 }).length, 32);
                    assert.equal(hkdfSync('sha256', 'ikm', 'salt', 'info', 32).byteLength, 32);
                    // Async libuv threadpool KDF round-trip (pbkdf2 + scrypt + hkdf)
                    const asyncPbkdf2 = await new Promise((res, rej) =>
                        cryptoA.pbkdf2('pass', 'salt', 1000, 32, 'sha256', (e, k) => (e ? rej(e) : res(k))),
                    );
                    assert.equal(asyncPbkdf2.equals(pbkdf2Sync('pass', 'salt', 1000, 32, 'sha256')), true);
                    const asyncScrypt = await new Promise((res, rej) =>
                        cryptoA.scrypt('pass', 'salt', 32, { N: 1024, r: 8, p: 1 }, (e, k) => (e ? rej(e) : res(k))),
                    );
                    assert.equal(asyncScrypt.equals(scryptSync('pass', 'salt', 32, { N: 1024, r: 8, p: 1 })), true);
                    const asyncHkdf = await new Promise((res, rej) =>
                        cryptoA.hkdf('sha256', 'ikm', 'salt', 'info', 32, (e, k) => (e ? rej(e) : res(k))),
                    );
                    assert.equal(Buffer.from(asyncHkdf).equals(Buffer.from(hkdfSync('sha256', 'ikm', 'salt', 'info', 32))), true);
                    // Ed25519 sign/verify with PEM KeyObjects
                    const edPrivPem =
                        '-----BEGIN PRIVATE KEY-----\n' +
                        'MC4CAQAwBQYDK2VwBCIEIJ+DYvh6SEqVTm50DFtMDoQikTmiCqirVv9mWG9qfSnF\n' +
                        '-----END PRIVATE KEY-----\n';
                    const edPubPem =
                        '-----BEGIN PUBLIC KEY-----\n' +
                        'MCowBQYDK2VwAyEAJrQLj5P/89iXES9+vFgrIy29clF9CC/oPPsw3c5D0bs=\n' +
                        '-----END PUBLIC KEY-----\n';
                    const edPriv = cryptoA.createPrivateKey(edPrivPem);
                    const edPub = cryptoA.createPublicKey(edPubPem);
                    const edPubDerived = cryptoA.createPublicKey(edPriv);
                    const edSig = cryptoA.sign(null, Buffer.from('workerlet-ed25519'), edPriv);
                    assert.equal(edSig.length, 64);
                    assert.equal(cryptoA.verify(null, Buffer.from('workerlet-ed25519'), edPub, edSig), true);
                    assert.equal(cryptoA.verify(null, Buffer.from('workerlet-ed25519'), edPubDerived, edSig), true);
                    assert.equal(cryptoA.verify(null, Buffer.from('tampered'), edPub, edSig), false);
                    // AES-256-GCM round-trip + tamper detection
                    const aesKey = randomBytes(32);
                    const aesIv = randomBytes(12);
                    const cipher = createCipheriv('aes-256-gcm', aesKey, aesIv);
                    cipher.setAAD(Buffer.from('aad'));
                    const ct = Buffer.concat([cipher.update('secret message', 'utf8'), cipher.final()]);
                    const tag = cipher.getAuthTag();
                    const decipher = createDecipheriv('aes-256-gcm', aesKey, aesIv);
                    decipher.setAAD(Buffer.from('aad'));
                    decipher.setAuthTag(tag);
                    const pt = Buffer.concat([decipher.update(ct), decipher.final()]).toString('utf8');
                    assert.equal(pt, 'secret message');
                    assert.throws(() => generateKeyPairSync('rsa'), { code: 'ERR_UNSUPPORTED_OPERATION' });
                    assert.equal(typeof cryptoA.X509Certificate, 'function');
                    assert.throws(() => new cryptoA.X509Certificate(Buffer.alloc(1)), {
                        code: 'ERR_UNSUPPORTED_OPERATION',
                    });

                    // 6. Hardened miniz node:zlib + multi-member gzip (F3) + zip bomb cutoff (ZLIB-QUOTA-01)
                    const gz = zlib.gzipSync('workerlet-zlib-roundtrip');
                    assert.equal(zlib.gunzipSync(gz).toString('utf8'), 'workerlet-zlib-roundtrip');
                    assert.equal(zlib.unzipSync(gz).toString('utf8'), 'workerlet-zlib-roundtrip');
                    const gzA = zlib.gzipSync('member-alpha|');
                    const gzB = zlib.gzipSync('member-beta');
                    const gzAA = Buffer.concat([gzA, gzA]);
                    const gzAB = Buffer.concat([gzA, gzB]);
                    assert.equal(zlib.gunzipSync(gzAA).toString('utf8'), 'member-alpha|member-alpha|');
                    assert.equal(zlib.unzipSync(gzAA).toString('utf8'), 'member-alpha|member-alpha|');
                    assert.equal(zlib.gunzipSync(gzAB).toString('utf8'), 'member-alpha|member-beta');
                    assert.equal(zlib.unzipSync(gzAB).toString('utf8'), 'member-alpha|member-beta');
                    const gzMultiBomb = Buffer.concat([
                        zlib.gzipSync(Buffer.alloc(3000, 0x41)),
                        zlib.gzipSync(Buffer.alloc(3000, 0x42)),
                    ]);
                    assert.throws(() => zlib.gunzipSync(gzMultiBomb, { maxOutputLength: 4096 }), {
                        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
                    });
                    const gzBadTail = Buffer.from(gzAB);
                    gzBadTail[gzBadTail.length - 1] ^= 0xff;
                    assert.throws(() => zlib.gunzipSync(gzBadTail), { code: 'Z_DATA_ERROR' });
                    const df = zlib.deflateSync('workerlet-deflate');
                    assert.equal(zlib.unzipSync(df).toString('utf8'), 'workerlet-deflate');
                    assert.equal(zlib.crc32('hello'), 907060870);
                    // Zip bomb: 1 MiB of zeros compresses to ~1 KiB; maxOutputLength 4096 must reject in C loop.
                    const bomb = zlib.gzipSync(Buffer.alloc(1024 * 1024));
                    assert.throws(() => zlib.gunzipSync(bomb, { maxOutputLength: 4096 }), {
                        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
                    });
                    assert.throws(() => zlib.brotliCompressSync('x'), { code: 'ERR_ZLIB_UNSUPPORTED' });

                    // 7. Lazy node:stream + F2 async Writable ordering/backpressure + crypto lazy stream
                    const src = Readable.from(['hello ', 'stream!'], { objectMode: false });
                    const upper = new Transform({
                        transform(chunk, _enc, cb) {
                            cb(null, Buffer.from(chunk.toString('utf8').toUpperCase()));
                        },
                    });
                    const chunks = [];
                    const sink = new Writable({
                        write(chunk, _enc, cb) {
                            chunks.push(chunk);
                            cb();
                        },
                    });
                    await pipelinePromise(src, upper, sink);
                    assert.equal(Buffer.concat(chunks).toString('utf8'), 'HELLO STREAM!');

                    // F2a: Serialized async Writable ordering + final + finish deferral
                    const eventsLog = [];
                    const orderedSink = new Writable({
                        highWaterMark: 1,
                        write(chunk, _enc, cb) {
                            const s = chunk.toString('utf8');
                            eventsLog.push('start:' + s);
                            setTimeout(() => {
                                eventsLog.push('done:' + s);
                                cb();
                            }, 12);
                        },
                        final(cb) {
                            eventsLog.push('final');
                            cb();
                        },
                    });
                    let finishCount = 0;
                    const finishPromise = new Promise((resolve) =>
                        orderedSink.once('finish', () => {
                            finishCount += 1;
                            eventsLog.push('finish');
                            resolve();
                        }),
                    );
                    assert.equal(orderedSink.write('a'), false);
                    assert.equal(orderedSink.write('b'), false);
                    orderedSink.end();
                    assert.equal(finishCount, 0);
                    await finishPromise;
                    assert.deepEqual(eventsLog, [
                        'start:a',
                        'done:a',
                        'start:b',
                        'done:b',
                        'final',
                        'finish',
                    ]);

                    // F2b: highWaterMark backpressure + drain event
                    let drainFired = false;
                    const bpSink = new Writable({
                        highWaterMark: 1,
                        write(_chunk, _enc, cb) {
                            setTimeout(cb, 10);
                        },
                    });
                    assert.equal(bpSink.write('x'), false);
                    await new Promise((resolve) => {
                        bpSink.once('drain', () => {
                            drainFired = true;
                            resolve();
                        });
                    });
                    assert.equal(drainFired, true);
                    await new Promise((resolve) => bpSink.end(resolve));

                    // F2c: pipeline waits for async Writable completion before resolving
                    const pipeOut = [];
                    const slowPipeSink = new Writable({
                        highWaterMark: 1,
                        write(chunk, _enc, cb) {
                            setTimeout(() => {
                                pipeOut.push(chunk.toString('utf8'));
                                cb();
                            }, 10);
                        },
                    });
                    await pipelinePromise(
                        Readable.from(['a', 'b'], { objectMode: false }),
                        slowPipeSink,
                    );
                    assert.deepEqual(pipeOut, ['a', 'b']);

                    // R1: Failed write settles queued write + end callbacks, clears length, destroys,
                    // emits error -> close, and never emits finish.
                    const failLog = [];
                    let triggerFail = null;
                    const failSink = new Writable({
                        write(_chunk, _enc, done) {
                            triggerFail = () => done(new Error('write failed'));
                        },
                    });
                    failSink.on('error', () => failLog.push('error'));
                    failSink.on('close', () => failLog.push('close'));
                    failSink.on('finish', () => failLog.push('finish'));
                    failSink.write('a', (err) => failLog.push('a:' + !!err));
                    failSink.write('b', (err) => failLog.push('b:' + !!err));
                    failSink.end((err) => failLog.push('end:' + !!err));
                    assert.equal(typeof triggerFail, 'function');
                    triggerFail();
                    assert.deepEqual(failLog, ['a:true', 'b:true', 'end:true', 'error', 'close']);
                    assert.equal(failSink.destroyed, true);
                    assert.equal(failSink.writableLength, 0);

                    // R2: highWaterMark 0 and 1 both emit drain before write callback and clear needDrain.
                    for (const hwm of [0, 1]) {
                        const drainLog = [];
                        let finishAsyncWrite = null;
                        const hwmSink = new Writable({
                            highWaterMark: hwm,
                            write(_chunk, _enc, done) {
                                finishAsyncWrite = done;
                            },
                        });
                        hwmSink.on('drain', () => drainLog.push('drain'));
                        const accepted = hwmSink.write('a', () => drainLog.push('callback'));
                        assert.equal(accepted, false);
                        assert.equal(hwmSink.writableNeedDrain, true);
                        assert.equal(typeof finishAsyncWrite, 'function');
                        finishAsyncWrite();
                        assert.deepEqual(drainLog, ['drain', 'callback']);
                        assert.equal(hwmSink.writableLength, 0);
                        assert.equal(hwmSink.writableNeedDrain, false);
                        await new Promise((resolve) => hwmSink.end(resolve));
                    }

                    // R3: Synchronous sink defers public write/end callbacks and finish so a listener
                    // installed immediately after end() receives finish in Node.js order.
                    const syncLog = [];
                    const syncSink = new Writable({
                        write(_chunk, _enc, done) {
                            done();
                        },
                    });
                    syncSink.write('a', () => syncLog.push('callback'));
                    syncLog.push('write-return');
                    syncSink.end(() => syncLog.push('end-callback'));
                    syncLog.push('end-return');
                    const syncFinishPromise = new Promise((resolve) =>
                        syncSink.once('finish', () => {
                            syncLog.push('finish');
                            resolve();
                        }),
                    );
                    await syncFinishPromise;
                    assert.deepEqual(syncLog, [
                        'write-return',
                        'end-return',
                        'callback',
                        'end-callback',
                        'finish',
                    ]);
                    assert.equal(syncSink.writableFinished, true);

                    // R1+R3 combo (Writable & Duplex): earlier sync write 'a' preserves its ok
                    // callback ahead of same-turn failure on 'b' or explicit destroy(error), with
                    // no public callback before return and no finish event.
                    for (const SinkCtor of [Writable, Duplex]) {
                        // Variant 1: sync 'a' succeeds, sync 'b' fails in the same turn.
                        const failCombo = [];
                        const failErr = new Error('write failed');
                        const comboFailSink = new SinkCtor({
                            read() {},
                            write(chunk, _enc, done) {
                                done(chunk.toString('utf8') === 'a' ? null : failErr);
                            },
                        });
                        for (const evName of ['error', 'close', 'finish']) {
                            comboFailSink.on(evName, () => failCombo.push(evName));
                        }
                        const failClosed = new Promise((resolve) =>
                            comboFailSink.once('close', resolve),
                        );
                        comboFailSink.write('a', (err) =>
                            failCombo.push('a:' + (err ? 'fail' : 'ok')),
                        );
                        comboFailSink.write('b', (err) =>
                            failCombo.push('b:' + (err ? 'fail' : 'ok')),
                        );
                        assert.deepEqual(failCombo, []);
                        failCombo.push('return');
                        await failClosed;
                        assert.deepEqual(failCombo, ['return', 'a:ok', 'b:fail', 'error', 'close']);

                        // Variant 2: sync 'a' succeeds, explicit destroy(error) in the same turn.
                        const destroyCombo = [];
                        const comboDestroySink = new SinkCtor({
                            read() {},
                            write(_chunk, _enc, done) {
                                done();
                            },
                        });
                        for (const evName of ['error', 'close', 'finish']) {
                            comboDestroySink.on(evName, () => destroyCombo.push(evName));
                        }
                        const destroyClosed = new Promise((resolve) =>
                            comboDestroySink.once('close', resolve),
                        );
                        comboDestroySink.write('a', (err) =>
                            destroyCombo.push('a:' + (err ? 'fail' : 'ok')),
                        );
                        comboDestroySink.destroy(failErr);
                        assert.deepEqual(destroyCombo, []);
                        destroyCombo.push('return');
                        await destroyClosed;
                        assert.deepEqual(destroyCombo, ['return', 'a:ok', 'error', 'close']);
                    }

                    const webRead = Readable.toWeb(Readable.from(['web-bridge'], { objectMode: false }));
                    const roundWeb = await consumeText(Readable.fromWeb(webRead));
                    assert.equal(roundWeb, 'web-bridge');

                    // Lazy stream attachment on Hash
                    const hStream = createHash('sha256');
                    hStream.write('hello');
                    hStream.end();
                    assert.equal(
                        hStream.read().toString('hex'),
                        '2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824',
                    );

                    // 8. PROTO-ISO-01: prototype pollution resistance
                    const origToLower = String.prototype.toLowerCase;
                    const origPush = Array.prototype.push;
                    Object.prototype.pollutedProp = 'EVIL';
                    String.prototype.toLowerCase = () => 'BROKEN';
                    Array.prototype.push = () => { throw new Error('POISONED'); };
                    try {
                        assert.equal(Buffer.from('abc', 'UTF8').toString('HEX'), '616263');
                        assert.equal(join('/x', 'y'), '/x/y');
                        assert.equal(process.env.pollutedProp, undefined);
                        assert.equal(
                            createHash('SHA256').update('hello').digest('hex'),
                            '2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824',
                        );
                    } finally {
                        delete Object.prototype.pollutedProp;
                        String.prototype.toLowerCase = origToLower;
                        Array.prototype.push = origPush;
                    }

                    return new Response('SUITE_ALL_PASS', { status: 200 });
                }

                return new Response('not found', { status: 404 });
            }
        };
    )JS";

    WorkerSession sess;
    // Exercise under strict Linux sandbox (Landlock + seccomp) when on Linux!
#if defined(__linux__)
    const bool strict = true;
#else
    const bool strict = false;
#endif
    spawn_worker(worker_path, bundle, WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT, strict,
                 {{"BASE_TOKEN", "authorized-value"}}, &sess);
    require(sess.ready, "nodejs_compat worker failed READY: " + sess.error);
    require((sess.effective_caps & WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT) != 0,
            "worker did not confirm NODEJS_COMPAT");

    // Verify full suite.
    auto [st_suite, body_suite] = sess.send_request(1, "GET", "http://local/suite");
    require(st_suite == 200 && body_suite == "SUITE_ALL_PASS",
            "suite failed: status=" + std::to_string(st_suite) + " body=" + body_suite);

    // Verify ENV-ISO-01 across two consecutive requests.
    auto [st_e1, b_e1] = sess.send_request(2, "GET", "http://local/env-iso?tag=req1");
    require(st_e1 == 200 &&
                b_e1 == R"({"hadPrev":false,"baseVal":"authorized-value","afterSet":"req1"})",
            "env-iso req1 mismatch: " + b_e1);
    auto [st_e2, b_e2] = sess.send_request(3, "GET", "http://local/env-iso?tag=req2");
    require(st_e2 == 200 &&
                b_e2 == R"({"hadPrev":false,"baseVal":"authorized-value","afterSet":"req2"})",
            "env-iso req2 leaked prior request mutation: " + b_e2);

    // Verify ALS-ISO-01 across passive stream await + timers + nextTick + setImmediate.
    auto [st_a1, b_a1] = sess.send_request(4, "POST", "http://local/als?id=alpha", "body-alpha");
    require(
        st_a1 == 200 &&
            b_a1 ==
                R"({"beforeBody":"alpha","txt":"body-alpha","afterBody":"alpha","afterTimer":"alpha","afterTick":"alpha","afterImm":"alpha"})",
        "ALS propagation mismatch: " + b_a1);

    // Verify F4: async crypto KDF callbacks preserve BOTH RequestToken (process.env) and ALS.
    auto [st_c1, b_c1] = sess.send_request(5, "GET", "http://local/async-crypto-ctx?tag=req-alpha");
    require(
        st_c1 == 200 &&
            b_c1 ==
                R"({"timer":{"env":"req-alpha","als":"req-alpha"},"pbkdf2":{"len":16,"env":"req-alpha","als":"req-alpha"},"scrypt":{"len":16,"env":"req-alpha","als":"req-alpha"},"hkdf":{"len":16,"env":"req-alpha","als":"req-alpha"},"afterAllEnv":"req-alpha","afterAllAls":"req-alpha"})",
        "async crypto ctx req1 mismatch: " + b_c1);
    auto [st_c2, b_c2] = sess.send_request(6, "GET", "http://local/async-crypto-ctx?tag=req-beta");
    require(
        st_c2 == 200 &&
            b_c2 ==
                R"({"timer":{"env":"req-beta","als":"req-beta"},"pbkdf2":{"len":16,"env":"req-beta","als":"req-beta"},"scrypt":{"len":16,"env":"req-beta","als":"req-beta"},"hkdf":{"len":16,"env":"req-beta","als":"req-beta"},"afterAllEnv":"req-beta","afterAllAls":"req-beta"})",
        "async crypto ctx req2 mismatch: " + b_c2);
}

void test_service_worker_syntax(const char* worker_path) {
    const std::string bundle = R"JS(
        let tailDoneCount = 0;
        let customSeen = 0;
        addEventListener('custom-ping', () => {
            customSeen += 1;
        });

        let dispatchOrder = [];
        function listenerB() {
            dispatchOrder.push('B');
        }
        addEventListener(
            'fetch',
            function listenerA(event) {
                const u = new URL(event.request.url);
                if (u.pathname !== '/dom') return;
                dispatchOrder.push('A');
                if (this !== globalThis) throw new Error('this !== globalThis');
                removeEventListener('fetch', listenerB);
            },
            { once: true },
        );
        addEventListener('fetch', listenerB);
        addEventListener('fetch', function listenerC(event) {
            const u = new URL(event.request.url);
            if (u.pathname === '/dom') {
                dispatchOrder.push('C');
                dispatchEvent(new Event('custom-ping'));
                const res = {
                    order: dispatchOrder.join(''),
                    customSeen,
                    thisOk: this === globalThis,
                    targetOk: event.target === globalThis,
                    currentTargetOk: event.currentTarget === globalThis,
                    phase: event.eventPhase,
                    isEvent: event instanceof Event,
                };
                dispatchOrder = [];
                event.respondWith(new Response(JSON.stringify(res), { status: 200 }));
                return;
            }
            if (u.pathname === '/wait-until') {
                const before = tailDoneCount;
                event.waitUntil(
                    new Promise((resolve) =>
                        setTimeout(() => {
                            tailDoneCount += 1;
                            resolve();
                        }, 30),
                    ),
                );
                event.respondWith(new Response(String(before), { status: 200 }));
                return;
            }
            if (u.pathname === '/ok') {
                // Verify user-constructed FetchEvent throws InvalidStateError.
                const synthetic = new FetchEvent('fetch', { request: event.request });
                let synthErr = '';
                try {
                    synthetic.respondWith(new Response('nope'));
                } catch (e) {
                    synthErr = e.name;
                }
                let passErr = '';
                try {
                    event.passThroughOnException();
                } catch (e) {
                    passErr = e.code;
                }
                event.respondWith(
                    new Response(JSON.stringify({ synthErr, passErr }), { status: 200 }),
                );
                // Duplicate respondWith must throw InvalidStateError.
                let dupErr = '';
                try {
                    event.respondWith(new Response('dup'));
                } catch (e) {
                    dupErr = e.name;
                }
                if (dupErr !== 'InvalidStateError') {
                    throw new Error('duplicate respondWith did not throw InvalidStateError: ' + dupErr);
                }
                return;
            }
            event.respondWith(new Response('sw-default', { status: 200 }));
        });
    )JS";

    WorkerSession sess;
    spawn_worker(worker_path, bundle,
                 WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_SERVICE_WORKER,
                 false, {}, &sess);
    require(sess.ready, "service_worker_syntax worker failed READY: " + sess.error);
    require((sess.effective_caps & WORKERLET_PROTOCOL_CAP_SERVICE_WORKER) != 0,
            "worker did not confirm SERVICE_WORKER");
    require((sess.effective_caps & WORKERLET_PROTOCOL_CAP_MODULE_WORKER) != 0,
            "worker did not confirm MODULE_WORKER");

    // F5: DOM EventTarget semantics (custom events, { once: true }, removal during dispatch,
    // this/target/currentTarget/eventPhase). Run /dom first so { once: true } listenerA fires on
    // req1, removes listenerB mid-dispatch, and is absent on req2.
    auto [st_d1, b_d1] = sess.send_request(1, "GET", "http://local/dom");
    require(
        st_d1 == 200 &&
            b_d1 ==
                R"({"order":"AC","customSeen":1,"thisOk":true,"targetOk":true,"currentTargetOk":true,"phase":2,"isEvent":true})",
        "F5 dom req1 mismatch: " + b_d1);
    auto [st_d2, b_d2] = sess.send_request(2, "GET", "http://local/dom");
    require(
        st_d2 == 200 &&
            b_d2 ==
                R"({"order":"C","customSeen":2,"thisOk":true,"targetOk":true,"currentTargetOk":true,"phase":2,"isEvent":true})",
        "F5 dom req2 mismatch: " + b_d2);

    auto [st, body] = sess.send_request(3, "GET", "http://local/ok");
    require(st == 200 &&
                body == R"({"synthErr":"InvalidStateError","passErr":"ERR_UNSUPPORTED_OPERATION"})",
            "service_worker_syntax response mismatch: " + body);

    // F1: Delayed waitUntil() completes cleanly without poisoning the worker on subsequent
    // requests.
    auto [st_w1, b_w1] = sess.send_request(4, "GET", "http://local/wait-until");
    require(st_w1 == 200 && b_w1 == "0", "F1 waitUntil req1 mismatch: " + b_w1);
    // Allow background waitUntil timer (30ms) to complete before sending req2.
    workerlet_pollfd pfd{};
    pfd.fd = workerlet_worker_fd(sess.worker);
    pfd.events = POLLIN;
    workerlet::win32::workerlet_poll(&pfd, 1, 90);
    auto [st_w2, b_w2] = sess.send_request(5, "GET", "http://local/wait-until");
    require(st_w2 == 200 && b_w2 == "1", "F1 waitUntil req2 mismatch: " + b_w2);
}

void test_service_worker_respond_stops_propagation(const char* worker_path) {
    // R4: Service Workers §4.6.7 step 5 — once respondWith() claims the FetchEvent,
    // subsequent fetch listeners on the same dispatch MUST NOT run.
    const std::string bundle = R"JS(
        let calls = [];
        addEventListener('fetch', (event) => {
            calls = ['first'];
            event.respondWith(Promise.resolve().then(() => new Response(calls.join(','))));
        });
        addEventListener('fetch', () => {
            calls.push('second');
        });
    )JS";

    WorkerSession sess;
    spawn_worker(worker_path, bundle,
                 WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_SERVICE_WORKER,
                 false, {}, &sess);
    require(sess.ready, "R4 sw worker failed READY: " + sess.error);
    auto [st1, b1] = sess.send_request(1, "GET", "http://local/");
    require(st1 == 200 && b1 == "first", "R4 req1 mismatch: " + b1);
    auto [st2, b2] = sess.send_request(2, "GET", "http://local/");
    require(st2 == 200 && b2 == "first", "R4 req2 mismatch: " + b2);
}

void test_host_policy_and_app_v2_isolation(const char* worker_path) {
    // NC-P1-4.1: compile_secret_snapshot allows permissions.env on workerlet/app-v3
    // (module_worker == true) without requiring "workerlet:env" in permissions.modules,
    // while still enforcing Host environment allowlists and rejecting app-v2 without workerlet:env.
    {
        const std::string_view host_names[] = {"API_KEY"};
        const workerlet::host::EnvironmentRequest env_reqs[] = {
            {"API_KEY", std::optional<std::string_view>("secret-v3"), std::nullopt},
        };
        workerlet::host::SecretSnapshotCompileInput v3_in;
        v3_in.application_id = "app-v3-env";
        v3_in.host_allows_env_module = false;
        v3_in.app_requests_env_module = false;
        v3_in.module_worker = true;
        v3_in.host_environment_names = host_names;
        v3_in.requests = env_reqs;
        const auto v3_res = workerlet::host::compile_secret_snapshot(v3_in);
        require(v3_res.ok && v3_res.snapshot.entries().size() == 1 &&
                    v3_res.snapshot.entries()[0].name == "API_KEY",
                "NC-P1-4.1: app-v3 secret snapshot must succeed without workerlet:env: " +
                    v3_res.error.message);

        // Frozen app-v2 without workerlet:env still fails closed.
        workerlet::host::SecretSnapshotCompileInput v2_in = v3_in;
        v2_in.module_worker = false;
        const auto v2_res = workerlet::host::compile_secret_snapshot(v2_in);
        require(!v2_res.ok &&
                    v2_res.error.code == workerlet::host::SecretSnapshotErrorCode::kModuleDenied,
                "NC-P1-4.1: app-v2 without workerlet:env must still fail closed");
    }

    // NC-P1-4.2: Frozen workerlet/app-v2 must NEVER inherit Host defaults.compatibility.*
    // and must reject explicit compatibility flags; app-v3 with "flags": [] opts out.
    {
        workerlet::host::HostPolicy host;
        host.max_workers = 4;
        host.default_compatibility_date = "2026-12-01";
        host.default_compatibility_flags = {"nodejs_compat", "service_worker_syntax"};

        workerlet::host::AppRequest app_v2;
        app_v2.module_worker = false;
        const auto res_v2 = workerlet::host::compile_policy(host, app_v2, {});
        require(res_v2.ok, "NC-P1-4.2: app-v2 must compile despite Host defaults.compatibility: " +
                               res_v2.error);
        require(!res_v2.effective.nodejs_compat && !res_v2.effective.service_worker_syntax &&
                    res_v2.effective.compatibility_date.empty() &&
                    res_v2.effective.compatibility_flags.empty(),
                "NC-P1-4.2: app-v2 must not inherit Host defaults.compatibility.*");

        workerlet::host::AppRequest app_v2_explicit;
        app_v2_explicit.module_worker = false;
        app_v2_explicit.compatibility_flags = {"nodejs_compat"};
        const auto res_v2_explicit = workerlet::host::compile_policy(host, app_v2_explicit, {});
        require(!res_v2_explicit.ok, "NC-P1-4.2: app-v2 must reject explicit nodejs_compat");

        // NC-P2-3.2 & RA-P3-1: app-v3 with explicit empty "flags": [] opts out of Host defaults
        // and produces a distinct app_config_digest from omitted compatibility.flags.
        workerlet::host::AppRequest app_v3_inherit;
        app_v3_inherit.module_worker = true;
        app_v3_inherit.has_compatibility_flags = false;
        const auto res_inherit = workerlet::host::compile_policy(host, app_v3_inherit, {});
        require(res_inherit.ok && res_inherit.effective.nodejs_compat,
                "RA-P3-1: app-v3 omitted flags must inherit Host defaults");

        workerlet::host::AppRequest app_v3_optout;
        app_v3_optout.module_worker = true;
        app_v3_optout.has_compatibility_flags = true;
        app_v3_optout.compatibility_flags = {};
        const auto res_optout = workerlet::host::compile_policy(host, app_v3_optout, {});
        require(res_optout.ok && !res_optout.effective.nodejs_compat &&
                    !res_optout.effective.service_worker_syntax &&
                    res_optout.effective.compatibility_flags.empty(),
                "NC-P2-3.2: app-v3 explicit flags:[] must opt out of Host defaults");
        require(res_optout.effective.app_config_digest != res_inherit.effective.app_config_digest,
                "RA-P3-1: app-v3 explicit flags:[] must have a distinct app_config_digest");

        // NC-P2-3.3: compatibility.date up to 2030-12-31 is accepted.
        const std::string date_2028 = R"({
            "apiVersion": "workerlet/app-v3",
            "compatibility": { "date": "2028-06-15", "flags": [] }
        })";
        require(workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kApplication,
                                                      date_2028)
                    .ok,
                "NC-P2-3.3: 2028-06-15 compatibility.date must be accepted");
    }

    // NC-P1-4.2: LocalDevHost rejects workerlet/app-v2 + --compat-flag nodejs_compat.
    {
        workerlet::host::LocalDevHostOptions local_opts;
        local_opts.worker_path = worker_path;
        local_opts.listen = "127.0.0.1:0";
        local_opts.workers_override = 1;
        local_opts.workerlet_json_text = R"({"apiVersion":"workerlet/app-v2"})";
        local_opts.compat_flags = {"nodejs_compat"};
        workerlet::host::LocalDevHost local_host(local_opts);
        std::string local_err;
        const std::string stub = "export default { fetch() { return new Response('ok'); } };";
        const std::vector<std::uint8_t> stub_bytes(stub.begin(), stub.end());
        require(!local_host.start(stub_bytes, &local_err) &&
                    local_err.find("workerlet/app-v3") != std::string::npos,
                "NC-P1-4.2: LocalDevHost must reject app-v2 + --compat-flag nodejs_compat: " +
                    local_err);
    }
}

void test_async_kdf_teardown_safety(const char* worker_path) {
    // NC-P0-2: Teardown with in-flight async pbkdf2 / scrypt work MUST NOT trigger
    // heap-use-after-free under ASan or TOKEN LEAK on clean exit.
    const std::string bundle = R"JS(
        import crypto from 'node:crypto';
        export default {
            async fetch(req) {
                const url = new URL(req.url);
                if (url.pathname === '/inflight') {
                    // Launch multiple heavy async KDF jobs and immediately return 200
                    // so the host tears down the worker while jobs are queued/running.
                    for (let i = 0; i < 4; ++i) {
                        crypto.pbkdf2('pass', 'salt', 120000, 32, 'sha256', () => {});
                    }
                    return new Response('launched');
                }
                return new Response('ok');
            }
        };
    )JS";

    WorkerSession sess;
    spawn_worker(worker_path, bundle,
                 WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT, false,
                 {}, &sess);
    require(sess.ready, "NC-P0-2 worker failed READY: " + sess.error);
    auto [st, body] = sess.send_request(1, "GET", "http://local/inflight");
    require(st == 200 && body == "launched", "NC-P0-2 launch response mismatch: " + body);
    // Destroy immediately while async pbkdf2 jobs are still in libuv's threadpool.
    workerlet_worker_shutdown(sess.worker);
    workerlet_worker_flush(sess.worker);
    workerlet_worker_destroy(sess.worker);
    sess.worker = nullptr;
}

void test_audit_security_and_conformance_contracts(const char* worker_path) {
    const std::string bundle = R"JS(
        import assert from 'node:assert/strict';
        import { AsyncLocalStorage } from 'node:async_hooks';
        import { Buffer } from 'node:buffer';
        import consoleMod from 'node:console';
        import crypto from 'node:crypto';
        import dc from 'node:diagnostics_channel';
        import events, { EventEmitter } from 'node:events';
        import moduleMod from 'node:module';
        import net from 'node:net';
        import path from 'node:path';
        import { Readable, Writable, Duplex, Transform, finished, pipeline } from 'node:stream';
        import streamPromises from 'node:stream/promises';
        import { StringDecoder } from 'node:string_decoder';
        import timersPromises from 'node:timers/promises';
        import urlMod from 'node:url';
        import qs from 'node:querystring';
        import util from 'node:util';
        import zlib from 'node:zlib';

        const als = new AsyncLocalStorage();

        export default {
            async fetch(req) {
                const u = new URL(req.url);
                const p = u.pathname;

                if (p === '/crypto') {
                    // NC-P1-1.1: AES-GCM 1-byte auth-tag forgery MUST fail; valid 16B tag passes.
                    const key = crypto.randomBytes(32);
                    const iv = crypto.randomBytes(12);
                    const cipher = crypto.createCipheriv('aes-256-gcm', key, iv);
                    const ct = Buffer.concat([cipher.update('top-secret'), cipher.final()]);
                    const tag = cipher.getAuthTag();
                    assert.strictEqual(tag.length, 16);

                    const decShort = crypto.createDecipheriv('aes-256-gcm', key, iv);
                    assert.throws(() => decShort.setAuthTag(Buffer.alloc(1)));
                    const decExplicit = crypto.createDecipheriv('aes-256-gcm', key, iv, { authTagLength: 16 });
                    assert.throws(() => decExplicit.setAuthTag(tag.subarray(0, 12)));
                    const decBad = crypto.createDecipheriv('aes-256-gcm', key, iv);
                    decBad.setAuthTag(Buffer.alloc(16, 0xff));
                    decBad.update(ct);
                    assert.throws(() => decBad.final());

                    // ChaCha20-Poly1305 strict 12B IV + 16B tag
                    const cc = crypto.createCipheriv('chacha20-poly1305', key, iv, { authTagLength: 16 });
                    cc.setAAD(Buffer.from('aad'));
                    const cct = Buffer.concat([cc.update('chacha-msg'), cc.final()]);
                    const ctag = cc.getAuthTag();
                    const dc2 = crypto.createDecipheriv('chacha20-poly1305', key, iv, { authTagLength: 16 });
                    dc2.setAAD(Buffer.from('aad'));
                    dc2.setAuthTag(ctag);
                    const cpt = Buffer.concat([dc2.update(cct), dc2.final()]).toString('utf8');
                    assert.strictEqual(cpt, 'chacha-msg');
                    assert.throws(() => crypto.createCipheriv('chacha20-poly1305', key, Buffer.alloc(8)));

                    // NC-P1-1.2 & 1.5: Ed25519 JWK import, createPublicKey strips private, createPrivateKey rejects public
                    const edPrivJwk = {
                        kty: 'OKP', crv: 'Ed25519',
                        d: 'nWGxne_9WmC6hEr0kuwsxERJxWl7MmkZcDusAxyuf2A',
                        x: '11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo'
                    };
                    const privKey = crypto.createPrivateKey({ key: edPrivJwk, format: 'jwk' });
                    assert.strictEqual(privKey.type, 'private');
                    const pubKey = crypto.createPublicKey(privKey);
                    assert.strictEqual(pubKey.type, 'public');
                    const sig = crypto.sign(null, Buffer.from('hello'), privKey);
                    assert.strictEqual(crypto.verify(null, Buffer.from('hello'), pubKey, sig), true);
                    assert.throws(() => crypto.sign(null, Buffer.from('hello'), pubKey));
                    assert.throws(() => crypto.createPrivateKey(pubKey));

                    // NC-P1-1.3: randomFillSync rejects NaN / negative
                    const rb = Buffer.alloc(8);
                    assert.throws(() => crypto.randomFillSync(rb, 0, NaN));
                    assert.throws(() => crypto.randomFillSync(rb, -1, 4));

                    // NC-P1-1.4: RFC 7914 scrypt vector + quota check
                    const derived = crypto.scryptSync('password', 'NaCl', 64, { N: 1024, r: 8, p: 16 });
                    assert.strictEqual(
                        derived.toString('hex'),
                        'fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b373162' +
                        '2eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640'
                    );
                    assert.throws(() => crypto.scryptSync('p', 's', 32, { N: 1024, r: 8, p: 999999 }));

                    // NC-P1-5: Streaming Decipheriv GCM auth failure emits 'error' in pipeline
                    const badDec = crypto.createDecipheriv('aes-256-gcm', key, iv);
                    badDec.setAuthTag(Buffer.alloc(16, 0xaa));
                    const src = Readable.from([ct], { objectMode: false });
                    const dst = new Writable({ write(_c, _e, cb) { cb(); } });
                    let pipeFailed = false;
                    try {
                        await streamPromises.pipeline(src, badDec, dst);
                    } catch {
                        pipeFailed = true;
                    }
                    assert.strictEqual(pipeFailed, true);

                    return new Response('crypto-ok');
                }

                if (p === '/isolation-throw') {
                    // NC-P1-2: Throwing inside nextTick and async KDF callback must NOT kill worker
                    process.nextTick(() => { throw new Error('tick-boom'); });
                    crypto.pbkdf2('p', 's', 1000, 16, 'sha256', () => { throw new Error('kdf-boom'); });
                    await new Promise((r) => setTimeout(r, 20));
                    return new Response('survived-throws');
                }

                if (p === '/isolation-check') {
                    // NC-P1-2: NUL-safe process.env key + ALS disable scoping + MessageChannel ALS
                    assert.strictEqual(process.env.BASE_TOKEN, 'alpha');
                    assert.strictEqual(process.env['BASE_TOKEN\0evil'], undefined);
                    let disabledInner;
                    let outerAfter;
                    als.run('outer', () => {
                        als.disable();
                        disabledInner = als.getStore();
                    });
                    als.run('concurrent-ok', () => {
                        outerAfter = als.getStore();
                    });
                    assert.strictEqual(disabledInner, undefined);
                    assert.strictEqual(outerAfter, 'concurrent-ok');

                    // MessageChannel concurrent senders preserve distinct ALS stores
                    const mc = new MessageChannel();
                    const seen = [];
                    const done = new Promise((resolve) => {
                        mc.port2.onmessage = (ev) => {
                            seen.push(ev.data + ':' + als.getStore());
                            if (seen.length === 2) resolve();
                        };
                    });
                    als.run('reqA', () => mc.port1.postMessage('mA'));
                    als.run('reqB', () => mc.port1.postMessage('mB'));
                    await done;
                    assert.deepStrictEqual(seen, ['mA:reqA', 'mB:reqB']);
                    return new Response('isolation-ok');
                }

                if (p === '/proto') {
                    // NC-P1-3: PROTO-ISO-01 hardening
                    const savedU8 = globalThis.Uint8Array;
                    const savedArrIter = Array.prototype[Symbol.iterator];
                    try {
                        delete globalThis.Uint8Array;
                        const gz = zlib.gzipSync('hello-proto');
                        assert.strictEqual(zlib.gunzipSync(gz).toString('utf8'), 'hello-proto');

                        Array.prototype[Symbol.iterator] = () => { throw new Error('polluted'); };
                        let nestedVal;
                        als.run('outer', () => {
                            const als2 = new AsyncLocalStorage();
                            als2.run('inner', () => { nestedVal = als.getStore() + ':' + als2.getStore(); });
                        });
                        assert.strictEqual(nestedVal, 'outer:inner');

                        Object.prototype.signal = {};
                        Object.prototype.encoding = 'evil';
                        const r = new Readable({ read() { this.push(null); } });
                        const w = new Writable({ write(_c, _e, cb) { cb(); } });
                        const t = new Transform();
                        assert.ok(r && w && t);
                    } finally {
                        delete Object.prototype.signal;
                        delete Object.prototype.encoding;
                        Array.prototype[Symbol.iterator] = savedArrIter;
                        globalThis.Uint8Array = savedU8;
                    }
                    return new Response('proto-ok');
                }

                if (p === '/stream') {
                    // NC-P1-5.1: finished() & pipeline() premature close + signal option
                    const rPrem = new Readable({ read() {} });
                    const finP = streamPromises.finished(rPrem);
                    rPrem.destroy();
                    let finCode = '';
                    try { await finP; } catch (e) { finCode = e.code; }
                    assert.strictEqual(finCode, 'ERR_STREAM_PREMATURE_CLOSE');

                    const srcPrem = new Readable({ read() {} });
                    const dstPrem = new Writable({ write(_c, _e, cb) { cb(); } });
                    const pipeP = streamPromises.pipeline(srcPrem, dstPrem);
                    srcPrem.destroy();
                    let pipeCode = '';
                    try { await pipeP; } catch (e) { pipeCode = e.code; }
                    assert.strictEqual(pipeCode, 'ERR_STREAM_PREMATURE_CLOSE');
                    assert.strictEqual(dstPrem.destroyed, true);

                    const sigPipe = streamPromises.pipeline(
                        new Readable({ read() {} }),
                        new Writable({ write(_c, _e, cb) { cb(); } }),
                        { signal: AbortSignal.abort() },
                    );
                    let abortCode = '';
                    try { await sigPipe; } catch (e) { abortCode = e.code || e.name; }
                    assert.ok(abortCode.length > 0);

                    // NC-P1-5.2: Transform backpressure
                    const tx = new Transform({ readableHighWaterMark: 8, writableHighWaterMark: 8 });
                    tx.write(Buffer.alloc(16, 65));
                    const secondRet = tx.write(Buffer.alloc(16, 66));
                    assert.strictEqual(secondRet, false);
                    assert.strictEqual(tx.read(8).length, 8);

                    // NC-P1-5.3: Aborted signal in Duplex/Transform ctor & allowHalfOpen
                    const dAborted = new Duplex({ signal: AbortSignal.abort(), read() {}, write(_c, _e, cb) { cb(); } });
                    dAborted.on('error', () => {});
                    assert.strictEqual(dAborted.destroyed, true);

                    const dHalf = new Duplex({ read() { this.push(null); }, write(_c, _e, cb) { cb(); } });
                    const readEnd = new Promise((r) => dHalf.once('end', r));
                    dHalf.resume();
                    await readEnd;
                    assert.strictEqual(dHalf.writable, true);
                    assert.strictEqual(dHalf.destroyed, false);

                    // NC-P1-5.4: cork/uncork, sync write ret=true, end('bad', cb) ordering, UTF-8 setEncoding
                    let drainCount = 0;
                    const wSync = new Writable({ highWaterMark: 16, write(_c, _e, cb) { cb(); } });
                    wSync.on('drain', () => drainCount++);
                    assert.strictEqual(wSync.write('hello'), true);
                    wSync.cork();
                    assert.strictEqual(wSync.writableCorked, 1);
                    wSync.uncork();
                    assert.strictEqual(wSync.writableCorked, 0);
                    await new Promise((r) => process.nextTick(r));
                    assert.strictEqual(drainCount, 0);

                    const order = [];
                    const wBad = new Writable({ write(_c, _e, cb) { cb(new Error('bad')); } });
                    wBad.on('error', () => order.push('error'));
                    wBad.on('close', () => order.push('close'));
                    wBad.end('x', (err) => order.push('end:' + (err ? err.message : 'ok')));
                    await new Promise((r) => setTimeout(r, 10));
                    assert.deepStrictEqual(order, ['end:bad', 'error', 'close']);

                    const rUtf8 = new Readable({ highWaterMark: 0, read() {} });
                    assert.strictEqual(rUtf8.readableHighWaterMark, 0);
                    rUtf8.setEncoding('utf8');
                    rUtf8.push(Buffer.from([0xe2, 0x82]));
                    rUtf8.push(Buffer.from([0xac]));
                    rUtf8.push(null);
                    let decoded = '';
                    for await (const chunk of rUtf8) decoded += chunk;
                    assert.strictEqual(decoded, '€');

                    return new Response('stream-ok');
                }

                if (p === '/conformance') {
                    // NC-P1-6.1: Buffer
                    assert.strictEqual(Buffer.from('secret').equals(new DataView(new ArrayBuffer(0))), false);
                    assert.strictEqual(Buffer.concat([new DataView(Uint8Array.from([65, 66]).buffer)]).toString(), 'AB');
                    assert.strictEqual(Buffer.from(new Uint16Array([1, 258])).toString('hex'), '0102');
                    const small = Buffer.alloc(2);
                    assert.strictEqual(small.write('€', 'utf8'), 0);
                    assert.throws(() => small.writeUInt8(256, 0));
                    assert.throws(() => small.readUIntBE(0, -2));
                    assert.throws(() => Buffer.from(new ArrayBuffer(4), 0, NaN));
                    assert.strictEqual(Buffer.from('hello').toString('utf8', 0, Infinity), 'hello');

                    // NC-P1-6.2: util
                    assert.strictEqual(util.isDeepStrictEqual(Uint8Array.from([1]).buffer, Uint8Array.from([2]).buffer), false);
                    assert.strictEqual(util.isDeepStrictEqual(new Error('a'), new Error('b')), false);
                    assert.strictEqual(util.isDeepStrictEqual(new Number(1), new Number(2)), false);
                    assert.strictEqual(util.isDeepStrictEqual(new Map([['k', 1]]), Object.create(Map.prototype)), false);
                    assert.strictEqual(util.isDeepStrictEqual(new DataView(Uint8Array.from([1, 2]).buffer), new DataView(Uint8Array.from([1, 3]).buffer)), false);
                    assert.strictEqual(util.inspect(new Date(NaN)), 'Invalid Date');
                    assert.strictEqual(await util.promisify(setTimeout)(1, 'ok'), 'ok');
                    const multi = util.promisify((cb) => cb(null, 'first', 'second'));
                    assert.strictEqual(await multi(), 'first');

                    // NC-P1-6.3 & NC-P2-5: url & qs
                    assert.throws(() => urlMod.fileURLToPath('file:///tmp/a%2fb'), { code: 'ERR_INVALID_FILE_URL_PATH' });
                    assert.strictEqual(urlMod.fileURLToPath(urlMod.pathToFileURL('/tmp/a%20b')), '/tmp/a%20b');
                    assert.strictEqual(urlMod.domainToUnicode('xn--bcher-kva.example'), 'bücher.example');
                    assert.deepStrictEqual(Object.keys(qs.parse('a=1&b=2&c=3', '&', '=', { maxKeys: 2 })), ['a', 'b']);

                    // NC-P1-6.4: events.on(EventTarget) & process.once+off
                    const et = new EventTarget();
                    const it = events.on(et, 'ping');
                    const pNext = it.next();
                    et.dispatchEvent(new Event('ping'));
                    const evRes = await pNext;
                    assert.strictEqual(evRes.done, false);
                    assert.strictEqual(evRes.value[0].type, 'ping');
                    const pendingNext = it.next();
                    await it.return();
                    assert.strictEqual((await pendingNext).done, true);

                    const fn = () => {};
                    process.once('auditEv', fn);
                    process.off('auditEv', fn);
                    assert.strictEqual(process.listenerCount('auditEv'), 0);

                    // NC-P2-4: zlib
                    assert.strictEqual(zlib.createGzip() instanceof zlib.Gzip, true);
                    assert.strictEqual(zlib.inflateSync(Buffer.alloc(0)).length, 0);
                    assert.throws(() => zlib.gunzipSync(zlib.gzipSync('hello'), { maxOutputLength: 0 }));
                    assert.throws(() => zlib.deflateSync('hi', { dictionary: Buffer.from('d') }), { code: 'ERR_ZLIB_UNSUPPORTED' });

                    // NC-P2-5 & NC-P3-3: path.win32 UNC, assert.throws ES6 class, StringDecoder utf16le, net, console, createRequire, scheduler
                    assert.strictEqual(path.win32.dirname('\\\\server\\share\\file.txt'), '\\\\server\\share\\');
                    assert.strictEqual(path.win32.basename('\\\\server\\share'), '');
                    class CustomErr extends Error {}
                    assert.throws(() => assert.throws(() => { throw new TypeError('x'); }, CustomErr), assert.AssertionError);
                    const sd = new StringDecoder('utf16le');
                    const part1 = sd.write(Buffer.from([0x3d, 0xd8]));
                    const part2 = sd.write(Buffer.from([0x00, 0xde]));
                    assert.strictEqual(part1 + part2 + sd.end(), '😀');
                    assert.strictEqual(net.isIPv6('::1%'), false);
                    assert.strictEqual(typeof consoleMod.Console, 'function');
                    const reqFn = moduleMod.createRequire('/');
                    assert.throws(() => reqFn.resolve('fs'), { code: 'ERR_UNSUPPORTED_NODE_MODULE' });
                    await timersPromises.scheduler.wait(1);

                    // TracingChannel.traceCallback preserves callback `this`
                    const tc = dc.tracingChannel('audit-tc');
                    let seenThis;
                    tc.subscribe({ asyncStart() {} });
                    const ctxObj = { tag: 'cb-this' };
                    tc.traceCallback(function invoke(cb) { cb.call(ctxObj, null, 42); }, -1, {}, null, function onDone() { seenThis = this; });
                    assert.strictEqual(seenThis, ctxObj);

                    // RA-P0-1, RA-P1-2, RA-P1-3, RA-P2-2: RSA-PSS length guard, padding/saltLength,
                    // KeyObject.export(options.type), JWK consistency, strict Ed25519 PKCS#8, Hash outputLength
                    const rsaPrivJwk = {
                        kty: 'RSA',
                        n: 'laMZIcSDpldQ273hIvAHBrK0gbs5TNu4wC2y1mxCMz6MVCchoUY4FbvhTxM8XU4OIkXzrbTdYmJIaVBoNwIbOp3aBYMg4UbFUUUNSokfbmhx-81mPo0p_rUxRmMbybYArjlXk-q_0bUtcKIs1rE1PV-C0iYrQtEQaXt_3kOQCX1RtQBngSXRo77Gcxh6x7GgBNZQtPPDCNp7wd0DJiNN8jYBXZhCkryM5MEI72iO2W8Kfd_zgeRDfcNgUyypP3ST17xOzdOsc14H8TxCnwTFf9w2OPVaUDqGWzfLgwbNtFAcWVP2xjQ0FUrHagpLdBjg3k7hNtami8Y4ajnGYcAgDQ',
                        e: 'AQAB',
                        d: 'IeoIyKf25Iz2pQ8Yhygal5CKK7sIxhwod9oDpeh8aovbFzmVPC2jiX1_F8J21Hjb6DWtgGm1IVbALapNLGZ8UGE1aDlritNU5lH9rK5-YrImX1kSusuYwINFizvsMN_gsJwLdtlmJzvmdBg1jGU2eVX72vBOrsKecyHL_c6XRyb4xeHA3a1hBSTma4du_4Q4BCXMgvlDSyY9zglidpB1jFUxpKOn7ivHAR4cHZT0zxOFOvqeePekNf1UJ9iRi-4JFGsV6bx8BNCaWUVbqowiQ269wMhfMia4seliZhsxa0Pnv7NDxP8Ju95C-MY5JPN8Epg9rQby6R7zXklhlRJO2w',
                        p: 'ywbVThygzxxL9napJyj-7HUVLaNYTKJg2F_GOQpTVhYMWi8M9zRH0fmW6jaKskEQsKvRHyJyotAhhxKf6rLwt9BdovvfsSEwIVhEKEGks7UZNbkXvXPd84bRtJQeWZB_DaS0IgulcBcZJcWW-X97UxEEtsFZs8uTZRKpaMUkWB8',
                        q: 'vK4bilN-7CqSCojZ1G9kkxoK6JyRfMmRMMzUqKgJonJr_a_no2iGuHBG7J3gGqhonh09VJdRV-sgQZb87_hjMvIXIbF-Ig9kP55TXzqSmN7DSq_lv35-HZGweqV-dUCVuclz3XH1ZWIP58D0K5z_xpcAsDt7RwvCV2-B9aAOslM',
                        dp: 'gWlTobyhzCJvUSSF4c5B4BsparPJ3t9J9-HkigtI34CiUwHWs-QBO5hqV9R4R_MtXk_Gtp_QjnM4S87VXFa_FYudg_wks9VBxp9qonZlM59l-FaJCVvHyCjRltcrGU__jITFxUXDKFWw0-DEwTg_Nc2NQaixMue6hhyFG6E972U',
                        dq: 'fbSF1rfgNNn76JbageUhHbxZDjbZ20izuc6N1Dv4B0myVxct_bmzIAh1yEk6uKgA427ZoJUb9bZKDEjbBcn31UZjUOhe_7Q_dv81zplIeB7Z_9WG_Pj6bxrUeDHwOZAo8NmdnyjAdKZLsHzmcHQuGJIcPE20yVW1SemZrRrRD88',
                        qi: 'B6mypO_KTng8cnUo91008VR3Mf30_0_6tsiojGR75MYR2ZW8uHLv2fz2Aw8pCCRQYamgQNX1Hs5b8XXfxd1uBSJQDSbCITG7J7knJ3WuK-w1mHnOecWRiEOLhRf3sMHH_J99EOFlA_EVD69f0bo1iwpwQN7cHG47zyKdK2rjYmg',
                    };
                    const rsaPriv = crypto.createPrivateKey({ key: rsaPrivJwk, format: 'jwk' });
                    const rsaPub = crypto.createPublicKey(rsaPriv);
                    const rsaMsg = Buffer.from('reaudit-rsa-pss');
                    // Default RSA_PSS_SALTLEN_MAX_SIGN (-2) -> 222 bytes for RSA-2048 + SHA-256
                    const pssSig = crypto.sign('sha256', rsaMsg, {
                        key: rsaPriv,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                    });
                    assert.strictEqual(pssSig.length, 256);
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, {
                        key: rsaPub,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                        saltLength: 222,
                    }, pssSig), true);
                    // RA-P0-1: 0-byte, 1-byte (ASan OOB guard), and trailing-byte signature must return false
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, {
                        key: rsaPub,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                    }, Buffer.alloc(0)), false);
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, {
                        key: rsaPub,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                    }, Buffer.alloc(1)), false);
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, {
                        key: rsaPub,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                    }, Buffer.concat([pssSig, Buffer.from('FORGED')])), false);
                    // RA-P1-3: Invalid padding and negative saltLength < -2 must throw
                    assert.throws(() => crypto.sign('sha256', rsaMsg, { key: rsaPriv, padding: 999 }));
                    assert.throws(() => crypto.verify('sha256', rsaMsg, { key: rsaPub, padding: 999 }, pssSig));
                    assert.throws(() => crypto.sign('sha256', rsaMsg, {
                        key: rsaPriv,
                        padding: crypto.constants.RSA_PKCS1_PSS_PADDING,
                        saltLength: -999,
                    }));

                    // RA-P1-2: KeyObject.export honors options.type
                    const rsaPkcs8Pem = rsaPriv.export({ type: 'pkcs8', format: 'pem' });
                    assert.ok(rsaPkcs8Pem.startsWith('-----BEGIN PRIVATE KEY-----'));
                    const rsaRoundTrip = crypto.createPrivateKey(rsaPkcs8Pem);
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, rsaPub, crypto.sign('sha256', rsaMsg, rsaRoundTrip)), true);
                    const rsaPkcs1PubPem = rsaPub.export({ type: 'pkcs1', format: 'pem' });
                    assert.ok(rsaPkcs1PubPem.startsWith('-----BEGIN RSA PUBLIC KEY-----'));
                    const ecPrivJwk = {
                        kty: 'EC',
                        crv: 'P-256',
                        x: 'waqX38qWD2JwT75XPwmFb7uAXag6We5r2XH6F0bgVz4',
                        y: 'mhSpqnoyQnKxXspyjcN92OrjFZkZC3Weh_XYFTCuhi0',
                        d: '4kdiVq3Voqgih6nSXyBMNEhniuRCsNcGaUbq9C-SnmY',
                    };
                    const ecPriv = crypto.createPrivateKey({ key: ecPrivJwk, format: 'jwk' });
                    const ecPub = crypto.createPublicKey(ecPriv);
                    const ecPkcs8Pem = ecPriv.export({ type: 'pkcs8', format: 'pem' });
                    assert.ok(ecPkcs8Pem.startsWith('-----BEGIN PRIVATE KEY-----'));
                    const ecRt = crypto.createPrivateKey(ecPkcs8Pem);
                    assert.strictEqual(crypto.verify('sha256', rsaMsg, ecPub, crypto.sign('sha256', rsaMsg, ecRt)), true);
                    const edPrivJwk2 = {
                        kty: 'OKP',
                        crv: 'Ed25519',
                        d: 'nWGxne_9WmC6hEr0kuwsxERJxWl7MmkZcDusAxyuf2A',
                        x: '11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo',
                    };
                    const edPriv2 = crypto.createPrivateKey({ key: edPrivJwk2, format: 'jwk' });
                    const edPub2 = crypto.createPublicKey(edPriv2);
                    assert.throws(() => edPub2.export({ type: 'pkcs1', format: 'pem' }), {
                        code: 'ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS',
                    });
                    // RA-P2-2: Mismatched Ed25519/EC JWK, trailing Ed25519 PKCS#8 byte, fixed-digest outputLength
                    const badEdJwk = Object.assign({}, edPriv2.export({ format: 'jwk' }), {
                        x: 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA',
                    });
                    assert.throws(() => crypto.createPrivateKey({ key: badEdJwk, format: 'jwk' }));
                    const badEcJwk = Object.assign({}, ecPriv.export({ format: 'jwk' }), {
                        d: 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA',
                    });
                    assert.throws(() => crypto.createPrivateKey({ key: badEcJwk, format: 'jwk' }));
                    const edPkcs8Der = edPriv2.export({ type: 'pkcs8', format: 'der' });
                    assert.throws(() => crypto.createPrivateKey({
                        key: Buffer.concat([edPkcs8Der, Buffer.from([0x00])]),
                        format: 'der',
                        type: 'pkcs8',
                    }));
                    assert.throws(() => crypto.createHash('sha256', { outputLength: 16 }));

                    // RA-P1-1: Detached Buffer/ArrayBuffer throws TypeError (not 0-byte hash/gzip)
                    const abDet = new ArrayBuffer(8);
                    const detachedBuf = Buffer.from(abDet);
                    structuredClone(abDet, { transfer: [abDet] });
                    assert.throws(() => crypto.createHash('sha256').update(detachedBuf), TypeError);
                    assert.throws(() => zlib.gzipSync(detachedBuf), TypeError);

                    // RA-P2-3: Zlib per-mode windowBits
                    const rawDef = zlib.deflateRawSync('hello-wb', { windowBits: -15 });
                    assert.strictEqual(zlib.inflateRawSync(rawDef, { windowBits: -15 }).toString(), 'hello-wb');
                    const gz31 = zlib.gzipSync('hello-wb', { windowBits: 31 });
                    assert.strictEqual(zlib.unzipSync(gz31, { windowBits: 47 }).toString(), 'hello-wb');
                    assert.throws(() => zlib.deflateSync('hi', { windowBits: 10 }), { code: 'ERR_ZLIB_UNSUPPORTED' });
                    assert.throws(() => zlib.deflateSync('hi', { windowBits: 99 }), { code: 'ERR_OUT_OF_RANGE' });

                    // RA-P1-6 & RA-P2-4: Buffer subarray ToIntegerOrInfinity, fill/copy Infinity & DataView
                    const hb = Buffer.from('hello');
                    assert.strictEqual(hb.subarray(NaN).toString(), 'hello');
                    assert.strictEqual(hb.subarray('-2').toString(), 'lo');
                    assert.strictEqual(hb.subarray(1.6, 3.2).toString(), 'el');
                    const dvTgt = new DataView(new ArrayBuffer(5));
                    assert.strictEqual(hb.copy(dvTgt, 0, 0, Infinity), 5);
                    assert.strictEqual(Buffer.from(dvTgt.buffer).toString(), 'hello');
                    const fillB = Buffer.alloc(4);
                    fillB.fill(65, 0, Infinity);
                    assert.strictEqual(fillB.toString(), 'AAAA');

                    // RA-P0-2: Writable cork/uncork and async+sync drain (no deadlock)
                    const corkW = new Writable({ highWaterMark: 4, write(_c, _e, cb) { cb(); } });
                    let corkDrained = false;
                    corkW.once('drain', () => { corkDrained = true; });
                    corkW.cork();
                    assert.strictEqual(corkW.write('123456'), false);
                    corkW.uncork();
                    await new Promise((r) => setTimeout(r, 10));
                    assert.strictEqual(corkDrained, true);
                    assert.strictEqual(corkW.writableNeedDrain, false);

                    let writeIdx = 0;
                    const mixedW = new Writable({
                        highWaterMark: 4,
                        write(_c, _e, cb) {
                            if (writeIdx++ === 0) setTimeout(cb, 5);
                            else cb();
                        },
                    });
                    let mixedDrained = false;
                    mixedW.once('drain', () => { mixedDrained = true; });
                    assert.strictEqual(mixedW.write('12345'), false);
                    assert.strictEqual(mixedW.write('ab'), false);
                    await new Promise((r) => setTimeout(r, 25));
                    assert.strictEqual(mixedDrained, true);
                    assert.strictEqual(mixedW.writableNeedDrain, false);

                    // RA-P1-4: Transform highWaterMark: 0 + push-and-cb backpressure
                    const pt0 = new Transform({ highWaterMark: 0 });
                    const pt0Chunks = [];
                    const pt0End = new Promise((r) => pt0.once('end', r));
                    pt0.on('data', (c) => pt0Chunks.push(c.toString()));
                    pt0.write('zero-hwm');
                    pt0.end();
                    await pt0End;
                    assert.deepStrictEqual(pt0Chunks, ['zero-hwm']);

                    const pushTx = new Transform({
                        readableHighWaterMark: 4,
                        writableHighWaterMark: 4,
                        transform(chunk, _enc, cb) {
                            this.push(chunk);
                            cb();
                        },
                    });
                    assert.strictEqual(pushTx.write(Buffer.alloc(8, 65)), false);
                    assert.strictEqual(pushTx.write(Buffer.alloc(8, 66)), false);
                    assert.strictEqual(pushTx.writableLength, 16);

                    // RA-P1-5: Unstarted MessagePort preserves sender's ALS snapshot across port.start()
                    // and maintains strict FIFO order with messages posted synchronously after start().
                    const mc2 = new MessageChannel();
                    als.run('reqA', () => mc2.port1.postMessage('mA'));
                    als.run('reqB', () => mc2.port1.postMessage('mB'));
                    const seenQueued = [];
                    const queuedDone = new Promise((resolve) => {
                        als.run('reqStarter', () => {
                            mc2.port2.onmessage = (ev) => {
                                seenQueued.push(ev.data + ':' + als.getStore());
                                if (seenQueued.length === 3) resolve();
                            };
                        });
                    });
                    als.run('reqC', () => mc2.port1.postMessage('mC'));
                    await queuedDone;
                    assert.deepStrictEqual(seenQueued, ['mA:reqA', 'mB:reqB', 'mC:reqC']);

                    // RA-P2-4: stream.finished on lazy crypto handle + H1 flowing non-retention + prototype pollution guards
                    const hashStream = crypto.createHash('sha256');
                    const hashFin = streamPromises.finished(hashStream);
                    let hashEmitted = 0;
                    hashStream.on('data', (chunk) => { hashEmitted += chunk.length; });
                    hashStream.end('abc');
                    await hashFin;
                    assert.strictEqual(hashEmitted, 32);
                    assert.strictEqual(hashStream.read(), null);

                    // H1: Cipheriv flowing mode does not retain emitted chunks in st.chunks
                    const h1Key = crypto.randomBytes(32);
                    const h1Iv = crypto.randomBytes(12);
                    const h1Cipher = crypto.createCipheriv('aes-256-gcm', h1Key, h1Iv);
                    let h1Emitted = 0;
                    h1Cipher.on('data', (chunk) => { h1Emitted += chunk.length; });
                    for (let i = 0; i < 4; ++i) {
                        h1Cipher.write(Buffer.alloc(16384, i));
                    }
                    h1Cipher.end();
                    assert.strictEqual(h1Emitted, 65536);
                    assert.strictEqual(h1Cipher.read(), null);

                    // H1: Paused writes drain in FIFO order when once('data') then on('data') attach
                    const h1Paused = crypto.createCipheriv('aes-256-gcm', h1Key, h1Iv);
                    h1Paused.write(Buffer.alloc(16384, 1));
                    h1Paused.write(Buffer.alloc(16384, 2));
                    let h1OnceBytes = 0;
                    h1Paused.once('data', (chunk) => { h1OnceBytes += chunk.length; });
                    assert.strictEqual(h1OnceBytes, 16384);
                    let h1DrainBytes = 0;
                    h1Paused.on('data', (chunk) => { h1DrainBytes += chunk.length; });
                    assert.strictEqual(h1DrainBytes, 16384);
                    assert.strictEqual(h1Paused.read(), null);

                    // H1: destroy() releases any buffered chunks
                    const h1Destroyed = crypto.createCipheriv('aes-256-gcm', h1Key, h1Iv);
                    h1Destroyed.write(Buffer.alloc(1024, 3));
                    h1Destroyed.destroy();
                    assert.strictEqual(h1Destroyed.read(), null);

                    const mapA = new Map([['a', 1]]);
                    const mapB = new Map([['a', 1]]);
                    const setA = new Set([1, 2]);
                    const setB = new Set([1, 2]);
                    const savedIter2 = Array.prototype[Symbol.iterator];
                    try {
                        Object.prototype.signal = AbortSignal.abort();
                        Array.prototype[Symbol.iterator] = () => { throw new Error('polluted'); };
                        await timersPromises.setTimeout(1);
                        const evOnceTarget = new EventEmitter();
                        const onceP = events.once(evOnceTarget, 'ok');
                        evOnceTarget.emit('ok', 7);
                        assert.deepStrictEqual(await onceP, [7]);
                        assert.strictEqual(util.isDeepStrictEqual(mapA, mapB), true);
                        assert.strictEqual(util.isDeepStrictEqual(setA, setB), true);
                        assert.ok(util.inspect(mapA).includes('a'));
                    } finally {
                        delete Object.prototype.signal;
                        Array.prototype[Symbol.iterator] = savedIter2;
                    }

                    return new Response('conformance-ok');
                }

                return new Response('not-found', { status: 404 });
            }
        };
    )JS";

    WorkerSession sess;
    spawn_worker(worker_path, bundle,
                 WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT, false,
                 {{"BASE_TOKEN", "alpha"}}, &sess);
    require(sess.ready, "audit conformance worker failed READY: " + sess.error);

    auto [s1, b1] = sess.send_request(1, "GET", "http://local/crypto");
    require(s1 == 200 && b1 == "crypto-ok",
            "crypto audit failed: status=" + std::to_string(s1) + " body=" + b1);
    auto [s2, b2] = sess.send_request(2, "GET", "http://local/isolation-throw");
    require(s2 == 200 && b2 == "survived-throws", "isolation-throw failed: " + b2);
    auto [s3, b3] = sess.send_request(3, "GET", "http://local/isolation-check");
    require(s3 == 200 && b3 == "isolation-ok", "isolation-check failed: " + b3);
    auto [s4, b4] = sess.send_request(4, "GET", "http://local/proto");
    require(s4 == 200 && b4 == "proto-ok", "proto audit failed: " + b4);
    auto [s5, b5] = sess.send_request(5, "GET", "http://local/stream");
    require(s5 == 200 && b5 == "stream-ok", "stream audit failed: " + b5);
    auto [s6, b6] = sess.send_request(6, "GET", "http://local/conformance");
    require(s6 == 200 && b6 == "conformance-ok", "conformance audit failed: " + b6);
}

void test_service_worker_is_trusted(const char* worker_path) {
    // NC-P2-2: Host-dispatched FetchEvent has isTrusted === true; user-constructed has false.
    const std::string bundle = R"JS(
        addEventListener('fetch', (event) => {
            const userEv = new FetchEvent('fetch', { request: event.request });
            event.respondWith(new Response(String(event.isTrusted) + ':' + String(userEv.isTrusted)));
        });
    )JS";

    WorkerSession sess;
    spawn_worker(worker_path, bundle,
                 WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_SERVICE_WORKER,
                 false, {}, &sess);
    require(sess.ready, "NC-P2-2 sw worker failed READY: " + sess.error);
    auto [st, body] = sess.send_request(1, "GET", "http://local/");
    require(st == 200 && body == "true:false", "NC-P2-2 isTrusted mismatch: " + body);
}

void spawn_worker_with_binding(const char* worker_path, const std::string& binding_id,
                               const std::string& env_name, const std::string& binding_src,
                               const std::string& user_src, uint32_t compat_caps,
                               WorkerSession* out) {
    workerlet_worker_config cfg{};
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.strict_sandbox = 0;
    cfg.request_timeout_ms = 10000;

    workerlet_protocol_options opts{};
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities = compat_caps;

    workerlet_binding_env_entry env_entry{};
    env_entry.binding_id = binding_id.c_str();
    env_entry.env_name = env_name.c_str();

    workerlet_module_worker_options mw{};
    mw.struct_size = sizeof(mw);
    mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
    mw.tail_timeout_ms = 2000;
    mw.max_active_tails = 8;
    mw.binding_env_entries = &env_entry;
    mw.binding_env_count = 1;
    opts.module_worker = &mw;

    require(workerlet_worker_spawn_ex(&cfg, &opts, &out->worker) == WORKERLET_OK,
            "spawn_worker_with_binding failed");

    workerlet::host::EffectiveBinding b;
    b.id = binding_id;
    b.package.source = binding_src;
    b.request.config_json = "{}";
    b.profiles = {"network-client"};
    std::vector<workerlet::host::EffectiveBinding> bindings;
    bindings.push_back(std::move(b));
    std::string b_err;
    require(workerlet::host::load_effective_bindings_into_worker(out->worker, bindings, &b_err),
            "load_effective_bindings_into_worker failed: " + b_err);

    require(workerlet_worker_load_bundle_named(
                out->worker, reinterpret_cast<const uint8_t*>(user_src.data()), user_src.size(),
                "file:///binding-compat-test.js") == WORKERLET_OK,
            "load_bundle_named failed");
    out->pump_until_ready();
}

void test_service_worker_global_bindings_and_collisions(const char* worker_path) {
    // RA-P2-1 & RA-P2-5(1): Valid Binding mounts on globalThis.KV; colliding envName
    // ("fetch" own property AND "addEventListener" inherited from EventTarget.prototype)
    // must fail closed before READY.
    const std::string binding_src = R"JS(
        export default function createBinding() {
            return {
                async ping(arg) { return 'pong:' + String(arg); }
            };
        }
    )JS";
    const std::string sw_user_src = R"JS(
        addEventListener('fetch', (event) => {
            event.respondWith((async () => {
                const desc = Object.getOwnPropertyDescriptor(globalThis, 'KV');
                const reply = await globalThis.KV.ping('sw');
                return new Response(JSON.stringify({
                    reply,
                    enumerable: desc.enumerable,
                    writable: desc.writable,
                    configurable: desc.configurable,
                }));
            })());
        });
    )JS";

    {
        WorkerSession ok_sess;
        spawn_worker_with_binding(
            worker_path, "kv", "KV", binding_src, sw_user_src,
            WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_SERVICE_WORKER, &ok_sess);
        require(ok_sess.ready, "RA-P2-5 valid SW global binding failed READY: " + ok_sess.error);
        auto [st, body] = ok_sess.send_request(1, "GET", "http://local/");
        require(
            st == 200 &&
                body ==
                    R"({"reply":"pong:sw","enumerable":false,"writable":false,"configurable":false})",
            "RA-P2-5 valid SW global binding mismatch: " + body);
    }

    // Collision with own global property ("fetch") must fail closed before READY.
    {
        WorkerSession col_own;
        spawn_worker_with_binding(
            worker_path, "kv", "fetch", binding_src, sw_user_src,
            WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_SERVICE_WORKER, &col_own);
        require(!col_own.ready && col_own.failed &&
                    col_own.error.find("collides") != std::string::npos,
                "RA-P2-5 own global collision 'fetch' must fail closed: " + col_own.error);
    }

    // RA-P2-1: Collision with inherited EventTarget.prototype property ("addEventListener")
    // must fail closed before READY.
    {
        WorkerSession col_proto;
        spawn_worker_with_binding(worker_path, "kv", "addEventListener", binding_src, sw_user_src,
                                  WORKERLET_PROTOCOL_CAP_MODULE_WORKER |
                                      WORKERLET_PROTOCOL_CAP_SERVICE_WORKER,
                                  &col_proto);
        require(!col_proto.ready && col_proto.failed &&
                    col_proto.error.find("collides") != std::string::npos,
                "RA-P2-1 prototype collision 'addEventListener' must fail closed: " +
                    col_proto.error);
    }
}

void test_binding_runtime_nodejs_compat_isolation(const char* worker_path) {
    // RA-P2-5(3): Trusted Binding Runtime (workerlet/binding-v1) must NOT see nodejs_compat
    // globals or node:* modules even when the User Runtime enables nodejs_compat.
    const std::string binding_src = R"JS(
        export default function createBinding() {
            return {
                async probe() {
                    let importErr = '';
                    try {
                        await import('node:crypto');
                    } catch (e) {
                        importErr = String(e && e.message ? e.message : e);
                    }
                    return JSON.stringify({
                        hasProcess: typeof globalThis.process !== 'undefined',
                        hasBuffer: typeof globalThis.Buffer !== 'undefined',
                        hasGlobal: typeof globalThis.global !== 'undefined',
                        hasSetImmediate: typeof globalThis.setImmediate !== 'undefined',
                        importDenied: importErr.length > 0,
                    });
                }
            };
        }
    )JS";
    const std::string user_src = R"JS(
        import crypto from 'node:crypto';
        export default {
            async fetch(_req, env) {
                const bindingState = JSON.parse(await env.PROBE.probe());
                return new Response(JSON.stringify({
                    userHasNode: typeof process === 'object' && typeof Buffer === 'function' &&
                                 typeof crypto.createHash === 'function',
                    bindingState,
                }));
            }
        };
    )JS";

    WorkerSession sess;
    spawn_worker_with_binding(
        worker_path, "probe", "PROBE", binding_src, user_src,
        WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT, &sess);
    require(sess.ready, "RA-P2-5 binding isolation worker failed READY: " + sess.error);
    auto [st, body] = sess.send_request(1, "GET", "http://local/");
    require(
        st == 200 &&
            body ==
                R"({"userHasNode":true,"bindingState":{"hasProcess":false,"hasBuffer":false,"hasGlobal":false,"hasSetImmediate":false,"importDenied":true}})",
        "RA-P2-5 binding isolation mismatch: " + body);
}

void test_bytecode_bare_and_node_prefix_singleton(const char* worker_path) {
    // RA-P2-5(2): Precompiled bytecode importing both 'crypto' and 'node:crypto' loads cleanly
    // and resolves to the exact same singleton module instance (c1 === c2).
    const std::string src = R"JS(
        import c1 from 'crypto';
        import c2 from 'node:crypto';
        export default {
            fetch() {
                return new Response(String(c1 === c2) + ':' + c1.createHash('sha256').update('ok').digest('hex').slice(0, 8));
            }
        };
    )JS";
    const char* src_name = "file:///bytecode-singleton.mjs";

    workerlet_compile_options copts{};
    require(workerlet_compile_options_init(&copts, sizeof(copts)) == WORKERLET_OK,
            "compile_options_init");
    copts.worker_path = worker_path;
    copts.source_name = src_name;
    copts.strict_sandbox = 0;

    workerlet_compile_result compiled{};
    require(workerlet_compile_module_bytecode(&copts, reinterpret_cast<const uint8_t*>(src.data()),
                                              src.size(), &compiled) == WORKERLET_OK,
            "RA-P2-5 workerlet_compile_module_bytecode failed");
    require(compiled.data != nullptr && compiled.size > 0, "empty compiled bytecode");

    int64_t source_handle = -1;
    require(workerlet_immutable_source_create(reinterpret_cast<const uint8_t*>(src.data()),
                                              src.size(), &source_handle) == WORKERLET_OK,
            "workerlet_immutable_source_create failed");

    WorkerSession sess;
    workerlet_worker_config cfg{};
    workerlet_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.strict_sandbox = 0;
    cfg.request_timeout_ms = 10000;

    workerlet_protocol_options opts{};
    require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
    opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3;
    opts.capabilities = WORKERLET_PROTOCOL_CAP_MODULE_WORKER | WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT;
    opts.borrowed_source_handle = source_handle;
    opts.borrowed_source_size = src.size();
    workerlet_module_worker_options mw{};
    mw.struct_size = sizeof(mw);
    mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
    mw.tail_timeout_ms = 2000;
    mw.max_active_tails = 8;
    opts.module_worker = &mw;

    const workerlet_result spawn_rc = workerlet_worker_spawn_ex(&cfg, &opts, &sess.worker);
    workerlet_immutable_source_close(source_handle);
    require(spawn_rc == WORKERLET_OK, "spawn bytecode worker failed");
    require(workerlet_worker_load_trusted_bytecode_named(sess.worker, compiled.data, compiled.size,
                                                         src_name) == WORKERLET_OK,
            "load_trusted_bytecode_named failed");
    workerlet_compile_result_free(&compiled);

    sess.pump_until_ready();
    require(sess.ready, "RA-P2-5 bytecode worker failed READY: " + sess.error);
    auto [st, body] = sess.send_request(1, "GET", "http://local/");
    require(st == 200 && body == "true:2689367b", "RA-P2-5 bytecode singleton mismatch: " + body);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <workerlet-core>\n", argv[0]);
        return 2;
    }
    const char* worker_path = argv[1];
    test_config_and_protocol_gating(worker_path);
    test_default_pure_web_purity(worker_path);
    test_globals_core_als_crypto_zlib_stream(worker_path);
    test_service_worker_syntax(worker_path);
    test_service_worker_respond_stops_propagation(worker_path);
    test_host_policy_and_app_v2_isolation(worker_path);
    test_async_kdf_teardown_safety(worker_path);
    test_audit_security_and_conformance_contracts(worker_path);
    test_service_worker_is_trusted(worker_path);
    test_service_worker_global_bindings_and_collisions(worker_path);
    test_binding_runtime_nodejs_compat_isolation(worker_path);
    test_bytecode_bare_and_node_prefix_singleton(worker_path);
    std::cout << "PASS" << std::endl;
    return 0;
}
