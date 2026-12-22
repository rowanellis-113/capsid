// Comprehensive v0.7.0 nodejs_compat and service_worker_syntax contract suite.
// Verifies N0..N4 and all 7 security invariants (ENV-ISO-01, ALS-ISO-01,
// BUF-ISO-01, PATH-ISO-01, NEXTTICK-01, ZLIB-QUOTA-01, PROTO-ISO-01) plus
// strict Linux sandbox OpenSSL & miniz execution.

#include "capsid/runtime.h"
#include "common/win32_compat.h"
#include "host/config.h"
#include "host/host_config_model.h"
#include "host/local_dev_host.h"
#include "host/policy_compiler.h"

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
    capsid_worker* worker = nullptr;
    bool ready = false;
    bool failed = false;
    std::string error;
    uint32_t effective_caps = 0;

    ~WorkerSession() {
        if (worker)
            capsid_worker_destroy(worker);
    }

    void pump_until_ready() {
        for (int i = 0; i < 400 && !ready && !failed; ++i) {
            capsid_result f = capsid_worker_flush(worker);
            require(f == CAPSID_OK || f == CAPSID_WOULD_BLOCK,
                    std::string("flush failed: ") + capsid_result_string(f));
            capsid_event ev{};
            ev.struct_size = sizeof(ev);
            capsid_result r = capsid_worker_next_event(worker, &ev);
            if (r == CAPSID_OK) {
                if (ev.type == CAPSID_EVENT_READY) {
                    ready = true;
                    capsid_protocol_info info{};
                    info.struct_size = sizeof(info);
                    if (capsid_worker_get_protocol_info(worker, &info, sizeof(info)) == CAPSID_OK) {
                        effective_caps = info.effective_capabilities;
                    }
                    return;
                }
                if (ev.type == CAPSID_EVENT_ERROR) {
                    failed = true;
                    if (ev.payload.data && ev.payload.size) {
                        error.assign(reinterpret_cast<const char*>(ev.payload.data),
                                     ev.payload.size);
                    }
                    return;
                }
                if (ev.type == CAPSID_EVENT_EXIT) {
                    failed = true;
                    error = "worker exited before READY";
                    return;
                }
            } else if (r == CAPSID_WOULD_BLOCK) {
                capsid_pollfd pfd{};
                pfd.fd = capsid_worker_fd(worker);
                pfd.events = POLLIN;
                capsid::win32::capsid_poll(&pfd, 1, 25);
            } else {
                failed = true;
                error = capsid_result_string(r);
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
            require(capsid_worker_begin_bodyless_request(worker, req_id, method, url, nullptr, 0) ==
                        CAPSID_OK,
                    "begin_bodyless_request failed");
        } else {
            require(capsid_worker_begin_request(worker, req_id, method, url, nullptr, 0) ==
                        CAPSID_OK,
                    "begin_request failed");
        }

        uint16_t status = 0;
        std::string resp_body;
        bool done = false;
        for (int i = 0; i < 600 && !done; ++i) {
            capsid_result f = capsid_worker_flush(worker);
            require(f == CAPSID_OK || f == CAPSID_WOULD_BLOCK, "flush failed");
            capsid_event ev{};
            ev.struct_size = sizeof(ev);
            capsid_result r = capsid_worker_next_event(worker, &ev);
            if (r == CAPSID_OK) {
                if (ev.type == CAPSID_EVENT_LOG && ev.payload.data && ev.payload.size) {
                    std::fprintf(stderr, "[worker log] %.*s\n", static_cast<int>(ev.payload.size),
                                 reinterpret_cast<const char*>(ev.payload.data));
                }
                if (ev.type == CAPSID_EVENT_REQUEST_TIMEOUT) {
                    fail("request " + std::to_string(req_id) + " timed out in worker");
                }
                if (ev.request_id == req_id) {
                    if (ev.type == CAPSID_EVENT_REQUEST_CREDIT && !body_sent &&
                        ev.credit >= body.size()) {
                        require(capsid_worker_write_request(
                                    worker, req_id, reinterpret_cast<const uint8_t*>(body.data()),
                                    body.size()) == CAPSID_OK,
                                "write_request failed");
                        require(capsid_worker_end_request(worker, req_id) == CAPSID_OK,
                                "end_request failed");
                        body_sent = true;
                    } else if (ev.type == CAPSID_EVENT_RESPONSE_HEAD) {
                        status = static_cast<uint16_t>(ev.status);
                        require(capsid_worker_grant_response_credit(worker, req_id, 256u * 1024u) ==
                                    CAPSID_OK,
                                "grant_response_credit failed");
                    } else if (ev.type == CAPSID_EVENT_RESPONSE_BODY && ev.payload.data &&
                               ev.payload.size) {
                        resp_body.append(reinterpret_cast<const char*>(ev.payload.data),
                                         ev.payload.size);
                    } else if (ev.type == CAPSID_EVENT_RESPONSE_END) {
                        done = true;
                    } else if (ev.type == CAPSID_EVENT_ERROR) {
                        std::string msg =
                            (ev.payload.data && ev.payload.size)
                                ? std::string(reinterpret_cast<const char*>(ev.payload.data),
                                              ev.payload.size)
                                : "request error";
                        fail("request " + std::to_string(req_id) + " failed: " + msg);
                    }
                } else if (ev.type == CAPSID_EVENT_EXIT) {
                    fail("worker exited unexpectedly during request");
                }
            } else if (r == CAPSID_WOULD_BLOCK) {
                capsid_pollfd pfd{};
                pfd.fd = capsid_worker_fd(worker);
                pfd.events = POLLIN;
                capsid::win32::capsid_poll(&pfd, 1, 25);
            } else {
                fail(std::string("next_event failed: ") + capsid_result_string(r));
            }
        }
        require(done, "request timed out");
        return {status, resp_body};
    }
};

void spawn_worker(const char* worker_path, const std::string& bundle, uint32_t compat_caps,
                  bool strict_sandbox, const std::vector<std::pair<std::string, std::string>>& env,
                  WorkerSession* out) {
    capsid_worker_config cfg{};
    capsid_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    cfg.strict_sandbox = strict_sandbox ? 1 : 0;
    cfg.request_timeout_ms = 10000;

    capsid_capability_policy cap{};
    capsid_capability_policy_init(&cap);
    std::vector<capsid_env_entry> env_entries;
    std::vector<capsid_permission_rule> rules;
    if (!env.empty()) {
        env_entries.reserve(env.size());
        rules.reserve(env.size());
        uint32_t rid = 1;
        for (const auto& kv : env) {
            capsid_env_entry e{};
            capsid_env_entry_init(&e);
            e.name = kv.first.c_str();
            e.value = kv.second.c_str();
            env_entries.push_back(e);

            capsid_permission_rule r{};
            capsid_permission_rule_init(&r);
            r.action = CAPSID_PERMISSION_ALLOW;
            r.permission = CAPSID_PERMISSION_ENV;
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

    capsid_protocol_options opts{};
    require(capsid_protocol_options_init(&opts, sizeof(opts)) == CAPSID_OK, "init opts");
    opts.descriptor_version = CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2;
    opts.capabilities = compat_caps;
    capsid_result spawn_rc = CAPSID_OK;
    if ((compat_caps & CAPSID_PROTOCOL_CAP_MODULE_WORKER) != 0) {
        capsid_module_worker_options mw{};
        mw.struct_size = sizeof(mw);
        mw.version = CAPSID_MODULE_WORKER_OPTIONS_VERSION;
        mw.tail_timeout_ms = 2000;
        mw.max_active_tails = 8;
        opts.module_worker = &mw;
        spawn_rc = capsid_worker_spawn_ex(&cfg, &opts, &out->worker);
    } else {
        spawn_rc = capsid_worker_spawn_ex(&cfg, &opts, &out->worker);
    }
    require(spawn_rc == CAPSID_OK,
            std::string("spawn_ex failed: ") + capsid_result_string(spawn_rc));

    require(capsid_worker_load_bundle_named(out->worker,
                                            reinterpret_cast<const uint8_t*>(bundle.data()),
                                            bundle.size(), "index.js") == CAPSID_OK,
            "load_bundle failed");
    out->pump_until_ready();
}

void test_config_and_protocol_gating(const char* worker_path) {
    // 1. descriptor_version == 1 must reject NODEJS_COMPAT and SERVICE_WORKER.
    capsid_worker_config cfg{};
    capsid_worker_config_init(&cfg);
    cfg.worker_path = worker_path;
    capsid_protocol_options v1{};
    require(capsid_protocol_options_init(&v1, sizeof(v1)) == CAPSID_OK, "init v1");
    v1.descriptor_version = CAPSID_PROTOCOL_DESCRIPTOR_VERSION;
    v1.capabilities = CAPSID_PROTOCOL_CAP_NODEJS_COMPAT;
    capsid_worker* bad = nullptr;
    require(capsid_worker_spawn_ex(&cfg, &v1, &bad) == CAPSID_INVALID_ARGUMENT,
            "descriptor v1 must reject NODEJS_COMPAT");
    v1.capabilities = CAPSID_PROTOCOL_CAP_SERVICE_WORKER;
    require(capsid_worker_spawn_ex(&cfg, &v1, &bad) == CAPSID_INVALID_ARGUMENT,
            "descriptor v1 must reject SERVICE_WORKER");

    // 1b. F1: SERVICE_WORKER without MODULE_WORKER must be rejected at C ABI.
    capsid_protocol_options v2_sw_only{};
    require(capsid_protocol_options_init(&v2_sw_only, sizeof(v2_sw_only)) == CAPSID_OK,
            "init v2_sw_only");
    v2_sw_only.descriptor_version = CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2;
    v2_sw_only.capabilities = CAPSID_PROTOCOL_CAP_SERVICE_WORKER;
    require(capsid_worker_spawn_ex(&cfg, &v2_sw_only, &bad) == CAPSID_INVALID_ARGUMENT,
            "SERVICE_WORKER without MODULE_WORKER must be rejected");

    // 2. capsid/app-v3 accepts compatibility.{date,flags}; app-v2 rejects it.
    const std::string v3_ok = R"({
        "apiVersion": "capsid/app-v3",
        "compatibility": {
            "date": "2026-08-20",
            "flags": ["nodejs_compat", "service_worker_syntax"]
        }
    })";
    require(
        capsid::host::validate_config_json(capsid::host::ConfigDocument::kApplication, v3_ok).ok,
        "app-v3 compatibility must validate");

    const std::string v2_bad = R"({
        "apiVersion": "capsid/app-v2",
        "compatibility": { "flags": ["nodejs_compat"] }
    })";
    require(
        !capsid::host::validate_config_json(capsid::host::ConfigDocument::kApplication, v2_bad).ok,
        "app-v2 must reject compatibility");

    const std::string future_date = R"({
        "apiVersion": "capsid/app-v3",
        "compatibility": { "date": "2099-01-01" }
    })";
    require(
        !capsid::host::validate_config_json(capsid::host::ConfigDocument::kApplication, future_date)
             .ok,
        "future compatibility.date must be rejected");

    const std::string dup_flag = R"({
        "apiVersion": "capsid/app-v3",
        "compatibility": { "flags": ["nodejs_compat", "nodejs_compat"] }
    })";
    require(
        !capsid::host::validate_config_json(capsid::host::ConfigDocument::kApplication, dup_flag)
             .ok,
        "duplicate compatibility.flags must be rejected");

    // 3. Policy compiler digest changes when compatibility.flags toggles & respects allowedFlags.
    capsid::host::AppRequest app_off;
    app_off.module_worker = true;
    capsid::host::AppRequest app_on = app_off;
    app_on.compatibility_date = "2026-08-20";
    app_on.compatibility_flags = {"nodejs_compat"};

    capsid::host::HostPolicy host_policy;
    host_policy.max_workers = 4;
    const auto res_off = capsid::host::compile_policy(host_policy, app_off, {});
    const auto res_on = capsid::host::compile_policy(host_policy, app_on, {});
    require(res_off.ok && res_on.ok, "compile_policy failed");
    require(!res_off.effective.nodejs_compat && res_on.effective.nodejs_compat,
            "effective.nodejs_compat mismatch");
    require(res_off.effective.effective_digest != res_on.effective.effective_digest,
            "toggling nodejs_compat must change effective_digest");
    require(res_off.effective.app_config_digest != res_on.effective.app_config_digest,
            "toggling nodejs_compat must change app_config_digest");

    host_policy.has_allowed_compatibility_flags = true;
    host_policy.allowed_compatibility_flags = {"service_worker_syntax"};
    const auto res_denied = capsid::host::compile_policy(host_policy, app_on, {});
    require(!res_denied.ok, "Host maximums.compatibility.allowedFlags must deny nodejs_compat");

    // 3b. F1: Policy compiler rejects service_worker_syntax when module_worker is false (app-v2).
    capsid::host::AppRequest app_v2_sw;
    app_v2_sw.module_worker = false;
    app_v2_sw.compatibility_flags = {"service_worker_syntax"};
    const auto res_sw_v2 = capsid::host::compile_policy(host_policy, app_v2_sw, {});
    require(!res_sw_v2.ok && res_sw_v2.error.find("capsid/app-v3") != std::string::npos,
            "service_worker_syntax without module_worker must fail closed: " + res_sw_v2.error);

    // 3c. F1 Host CLI path: LocalDevHost rejects capsid/app-v2 + --compat-flag service_worker_syntax.
    capsid::host::LocalDevHostOptions local_opts;
    local_opts.worker_path = worker_path;
    local_opts.listen = "127.0.0.1:0";
    local_opts.workers_override = 1;
    local_opts.capsid_json_text = R"({"apiVersion":"capsid/app-v2"})";
    local_opts.compat_flags = {"service_worker_syntax"};
    capsid::host::LocalDevHost local_host(local_opts);
    std::string local_err;
    const std::string sw_stub =
        "addEventListener('fetch', (e) => e.respondWith(new Response('ok')));";
    const std::vector<std::uint8_t> sw_bytes(sw_stub.begin(), sw_stub.end());
    require(!local_host.start(sw_bytes, &local_err) &&
                local_err.find("capsid/app-v3") != std::string::npos,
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
    require((sess.effective_caps & CAPSID_PROTOCOL_CAP_NODEJS_COMPAT) == 0,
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
                    assert.equal(format('hi %s %d', 'capsid', 7), 'hi capsid 7');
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
                    const edSig = cryptoA.sign(null, Buffer.from('capsid-ed25519'), edPriv);
                    assert.equal(edSig.length, 64);
                    assert.equal(cryptoA.verify(null, Buffer.from('capsid-ed25519'), edPub, edSig), true);
                    assert.equal(cryptoA.verify(null, Buffer.from('capsid-ed25519'), edPubDerived, edSig), true);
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

                    // 6. Hardened miniz node:zlib + multi-member gzip (F3) + zip bomb cutoff (ZLIB-QUOTA-01)
                    const gz = zlib.gzipSync('capsid-zlib-roundtrip');
                    assert.equal(zlib.gunzipSync(gz).toString('utf8'), 'capsid-zlib-roundtrip');
                    assert.equal(zlib.unzipSync(gz).toString('utf8'), 'capsid-zlib-roundtrip');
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
                    const df = zlib.deflateSync('capsid-deflate');
                    assert.equal(zlib.unzipSync(df).toString('utf8'), 'capsid-deflate');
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
    spawn_worker(worker_path, bundle, CAPSID_PROTOCOL_CAP_NODEJS_COMPAT, strict,
                 {{"BASE_TOKEN", "authorized-value"}}, &sess);
    require(sess.ready, "nodejs_compat worker failed READY: " + sess.error);
    require((sess.effective_caps & CAPSID_PROTOCOL_CAP_NODEJS_COMPAT) != 0,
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
                 CAPSID_PROTOCOL_CAP_MODULE_WORKER | CAPSID_PROTOCOL_CAP_SERVICE_WORKER, false, {},
                 &sess);
    require(sess.ready, "service_worker_syntax worker failed READY: " + sess.error);
    require((sess.effective_caps & CAPSID_PROTOCOL_CAP_SERVICE_WORKER) != 0,
            "worker did not confirm SERVICE_WORKER");
    require((sess.effective_caps & CAPSID_PROTOCOL_CAP_MODULE_WORKER) != 0,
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
    capsid_pollfd pfd{};
    pfd.fd = capsid_worker_fd(sess.worker);
    pfd.events = POLLIN;
    capsid::win32::capsid_poll(&pfd, 1, 90);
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
                 CAPSID_PROTOCOL_CAP_MODULE_WORKER | CAPSID_PROTOCOL_CAP_SERVICE_WORKER, false, {},
                 &sess);
    require(sess.ready, "R4 sw worker failed READY: " + sess.error);
    auto [st1, b1] = sess.send_request(1, "GET", "http://local/");
    require(st1 == 200 && b1 == "first", "R4 req1 mismatch: " + b1);
    auto [st2, b2] = sess.send_request(2, "GET", "http://local/");
    require(st2 == 200 && b2 == "first", "R4 req2 mismatch: " + b2);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <capsid-worker>\n", argv[0]);
        return 2;
    }
    const char* worker_path = argv[1];
    test_config_and_protocol_gating(worker_path);
    test_default_pure_web_purity(worker_path);
    test_globals_core_als_crypto_zlib_stream(worker_path);
    test_service_worker_syntax(worker_path);
    test_service_worker_respond_stops_propagation(worker_path);
    std::cout << "PASS" << std::endl;
    return 0;
}
