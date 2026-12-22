// Native OpenSSL 3.x EVP bindings for Capsid node:crypto (V070-DELTA-P0-2,
// V070-DELTA-P2-1, CRYPTO-QUOTA-01).

#include "worker/node_crypto.h"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

extern "C" {
int tjs_capture_ctx(JSContext* ctx, void** out_ctx_data);
void tjs_release_ctx(JSContext* ctx, void* ctx_data);
void tjs_call_handler_ctx(JSContext* ctx, void* ctx_data, JSValue func, int argc, JSValue* argv);
}

namespace capsid {
namespace worker {
namespace {

struct CryptoBridgeContext {
    JSContext* ctx = nullptr;
    uv_loop_t* loop = nullptr;
    NodeCryptoQuotaState* quota = nullptr;
    JSClassID hash_class_id = 0;
    JSClassID hmac_class_id = 0;
    JSClassID cipher_class_id = 0;
    JSClassID key_class_id = 0;
};

// Per-runtime class IDs (process-global, registered once per JSRuntime).
static JSClassID g_hash_class_id = 0;
static JSClassID g_hmac_class_id = 0;
static JSClassID g_cipher_class_id = 0;
static JSClassID g_key_class_id = 0;

JSValue throw_coded(JSContext* ctx, const char* code, const char* msg, bool range = false) {
    if (range) {
        (void)JS_ThrowRangeError(ctx, "%s", msg);
    } else {
        (void)JS_ThrowTypeError(ctx, "%s", msg);
    }
    JSValue exc = JS_GetException(ctx);
    if (JS_IsObject(exc)) {
        JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, code),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return JS_Throw(ctx, exc);
}

JSValue make_coded_error(JSContext* ctx, const char* code, const char* msg) {
    JSValue err = JS_NewError(ctx);
    if (JS_IsObject(err)) {
        JS_DefinePropertyValueStr(ctx, err, "message", JS_NewString(ctx, msg),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_DefinePropertyValueStr(ctx, err, "code", JS_NewString(ctx, code),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return err;
}

bool read_bytes_view(JSContext* ctx, JSValueConst val, const uint8_t** data, size_t* size) {
    size_t offset = 0;
    size_t length = 0;
    size_t bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, val, &offset, &length, &bpe);
    if (!JS_IsException(ab)) {
        size_t ab_size = 0;
        uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, ab);
        JS_FreeValue(ctx, ab);
        if (!ptr && length > 0)
            return false;
        *data = ptr ? ptr + offset : nullptr;
        *size = length;
        return true;
    }
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
    size_t ab_size = 0;
    uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, val);
    if (ptr || ab_size == 0) {
        *data = ptr;
        *size = ab_size;
        return true;
    }
    return false;
}

JSValue make_u8(JSContext* ctx, const uint8_t* data, size_t size) {
    JSValue ab = JS_NewArrayBufferCopy(ctx, data, size);
    if (JS_IsException(ab))
        return JS_EXCEPTION;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "Uint8Array");
    JS_FreeValue(ctx, global);
    JSValue out = JS_CallConstructor(ctx, ctor, 1, &ab);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, ab);
    return out;
}

std::string normalize_algo_name(const char* raw) {
    std::string out;
    if (!raw)
        return out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p; ++p) {
        out.push_back(static_cast<char>(std::tolower(*p)));
    }
    // Common Node.js aliases
    if (out == "sha-1")
        return "sha1";
    if (out == "sha-256" || out == "rsa-sha256")
        return "sha256";
    if (out == "sha-384" || out == "rsa-sha384")
        return "sha384";
    if (out == "sha-512" || out == "rsa-sha512")
        return "sha512";
    if (out == "sha-224")
        return "sha224";
    if (out == "rsa-sha1")
        return "sha1";
    return out;
}

const EVP_MD* lookup_md(const std::string& name) {
    if (name.empty())
        return nullptr;
    return EVP_get_digestbyname(name.c_str());
}

const EVP_CIPHER* lookup_cipher(const std::string& name, bool* is_aead, bool* is_gcm) {
    *is_aead = false;
    *is_gcm = false;
    if (name == "aes-128-cbc")
        return EVP_aes_128_cbc();
    if (name == "aes-192-cbc")
        return EVP_aes_192_cbc();
    if (name == "aes-256-cbc")
        return EVP_aes_256_cbc();
    if (name == "aes-128-ctr")
        return EVP_aes_128_ctr();
    if (name == "aes-192-ctr")
        return EVP_aes_192_ctr();
    if (name == "aes-256-ctr")
        return EVP_aes_256_ctr();
    if (name == "aes-128-ecb")
        return EVP_aes_128_ecb();
    if (name == "aes-192-ecb")
        return EVP_aes_192_ecb();
    if (name == "aes-256-ecb")
        return EVP_aes_256_ecb();
    if (name == "aes-128-gcm") {
        *is_aead = true;
        *is_gcm = true;
        return EVP_aes_128_gcm();
    }
    if (name == "aes-192-gcm") {
        *is_aead = true;
        *is_gcm = true;
        return EVP_aes_192_gcm();
    }
    if (name == "aes-256-gcm") {
        *is_aead = true;
        *is_gcm = true;
        return EVP_aes_256_gcm();
    }
    if (name == "chacha20-poly1305") {
        *is_aead = true;
        *is_gcm = false;
        return EVP_chacha20_poly1305();
    }
    return EVP_get_cipherbyname(name.c_str());
}

// ---- NativeHash ----
struct NativeHash {
    EVP_MD_CTX* md_ctx = nullptr;
    uint32_t xof_len = 0;
    bool finalized = false;
    ~NativeHash() {
        if (md_ctx)
            EVP_MD_CTX_free(md_ctx);
    }
};

void hash_finalizer(JSRuntime*, JSValue val) {
    auto* h = static_cast<NativeHash*>(JS_GetOpaque(val, g_hash_class_id));
    delete h;
}

JSValue js_hash_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "algorithm required");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);
    uint32_t xof_len = 0;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        if (JS_ToUint32(ctx, &xof_len, argv[1]) < 0)
            return JS_EXCEPTION;
    }
    const EVP_MD* md = lookup_md(algo);
    if (!md)
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    auto* h = new (std::nothrow) NativeHash();
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    h->md_ctx = EVP_MD_CTX_new();
    h->xof_len = xof_len;
    if (!h->md_ctx || EVP_DigestInit_ex(h->md_ctx, md, nullptr) != 1) {
        delete h;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Digest initialization failed");
    }
    JSValue obj = JS_NewObjectClass(ctx, g_hash_class_id);
    if (JS_IsException(obj)) {
        delete h;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, h);
    return obj;
}

JSValue js_hash_update(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and data required");
    auto* h = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &len)) {
        return JS_ThrowTypeError(ctx, "data must be a byte view");
    }
    if (len > 0 && EVP_DigestUpdate(h->md_ctx, data, len) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Digest update failed");
    }
    return JS_UNDEFINED;
}

JSValue js_hash_digest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "handle required");
    auto* h = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    h->finalized = true;
    if (h->xof_len > 0) {
        if (h->xof_len > 1024u * 1024u) {
            return throw_coded(ctx, "ERR_OUT_OF_RANGE", "outputLength too large", true);
        }
        std::vector<uint8_t> out(h->xof_len);
        if (EVP_DigestFinalXOF(h->md_ctx, out.data(), out.size()) != 1) {
            return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Digest XOF final failed");
        }
        return make_u8(ctx, out.data(), out.size());
    }
    unsigned char buf[EVP_MAX_MD_SIZE];
    unsigned int out_len = 0;
    if (EVP_DigestFinal_ex(h->md_ctx, buf, &out_len) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Digest final failed");
    }
    return make_u8(ctx, buf, out_len);
}

JSValue js_hash_copy(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "handle required");
    auto* src = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!src)
        return JS_EXCEPTION;
    if (src->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    uint32_t xof_len = src->xof_len;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        uint32_t req = 0;
        if (JS_ToUint32(ctx, &req, argv[1]) < 0)
            return JS_EXCEPTION;
        if (req > 0)
            xof_len = req;
    }
    auto* dst = new (std::nothrow) NativeHash();
    if (!dst)
        return JS_ThrowOutOfMemory(ctx);
    dst->md_ctx = EVP_MD_CTX_new();
    dst->xof_len = xof_len;
    if (!dst->md_ctx || EVP_MD_CTX_copy_ex(dst->md_ctx, src->md_ctx) != 1) {
        delete dst;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Hash copy failed");
    }
    JSValue obj = JS_NewObjectClass(ctx, g_hash_class_id);
    if (JS_IsException(obj)) {
        delete dst;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, dst);
    return obj;
}

// ---- NativeHmac (OpenSSL 3 EVP_MAC) ----
struct NativeHmac {
    EVP_MAC* mac = nullptr;
    EVP_MAC_CTX* mac_ctx = nullptr;
    bool finalized = false;
    ~NativeHmac() {
        if (mac_ctx)
            EVP_MAC_CTX_free(mac_ctx);
        if (mac)
            EVP_MAC_free(mac);
    }
};

void hmac_finalizer(JSRuntime*, JSValue val) {
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque(val, g_hmac_class_id));
    delete h;
}

JSValue js_hmac_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "algorithm and key required");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);
    const uint8_t* key = nullptr;
    size_t key_len = 0;
    if (!read_bytes_view(ctx, argv[1], &key, &key_len)) {
        return JS_ThrowTypeError(ctx, "HMAC key must be a byte view");
    }
    if (!lookup_md(algo)) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    }
    auto* h = new (std::nothrow) NativeHmac();
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    h->mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
    h->mac_ctx = h->mac ? EVP_MAC_CTX_new(h->mac) : nullptr;
    OSSL_PARAM params[2];
    params[0] =
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char*>(algo.c_str()), 0);
    params[1] = OSSL_PARAM_construct_end();
    static const uint8_t kEmpty = 0;
    if (!h->mac_ctx || EVP_MAC_init(h->mac_ctx, key ? key : &kEmpty, key_len, params) != 1) {
        delete h;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HMAC initialization failed");
    }
    JSValue obj = JS_NewObjectClass(ctx, g_hmac_class_id);
    if (JS_IsException(obj)) {
        delete h;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, h);
    return obj;
}

JSValue js_hmac_update(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and data required");
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque2(ctx, argv[0], g_hmac_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &len)) {
        return JS_ThrowTypeError(ctx, "data must be a byte view");
    }
    if (len > 0 && EVP_MAC_update(h->mac_ctx, data, len) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HMAC update failed");
    }
    return JS_UNDEFINED;
}

JSValue js_hmac_digest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "handle required");
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque2(ctx, argv[0], g_hmac_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    h->finalized = true;
    unsigned char buf[EVP_MAX_MD_SIZE];
    size_t out_len = 0;
    if (EVP_MAC_final(h->mac_ctx, buf, &out_len, sizeof(buf)) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HMAC final failed");
    }
    return make_u8(ctx, buf, out_len);
}

// ---- NativeCipher ----
struct NativeCipher {
    EVP_CIPHER_CTX* cctx = nullptr;
    bool encrypt = true;
    bool is_aead = false;
    bool is_gcm = false;
    bool finalized = false;
    bool auth_tag_set = false;
    uint32_t auth_tag_len = 16;
    std::vector<uint8_t> auth_tag;
    ~NativeCipher() {
        if (cctx)
            EVP_CIPHER_CTX_free(cctx);
    }
};

void cipher_finalizer(JSRuntime*, JSValue val) {
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque(val, g_cipher_class_id));
    delete c;
}

JSValue js_cipher_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "cipher args required");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);

    const uint8_t* key = nullptr;
    size_t key_len = 0;
    const uint8_t* iv = nullptr;
    size_t iv_len = 0;
    if (!read_bytes_view(ctx, argv[1], &key, &key_len) ||
        !read_bytes_view(ctx, argv[2], &iv, &iv_len)) {
        return JS_ThrowTypeError(ctx, "key and iv must be byte views");
    }
    const bool encrypt = JS_ToBool(ctx, argv[3]) != 0;
    uint32_t tag_len = 0;
    if (argc >= 5 && !JS_IsUndefined(argv[4])) {
        if (JS_ToUint32(ctx, &tag_len, argv[4]) < 0)
            return JS_EXCEPTION;
    }

    bool is_aead = false;
    bool is_gcm = false;
    const EVP_CIPHER* cipher = lookup_cipher(algo, &is_aead, &is_gcm);
    if (!cipher)
        return throw_coded(ctx, "ERR_CRYPTO_UNKNOWN_CIPHER", "Unknown cipher");

    const int expected_key_len = EVP_CIPHER_key_length(cipher);
    if (static_cast<int>(key_len) != expected_key_len) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_KEYLEN", "Invalid key length", true);
    }
    const int expected_iv_len = EVP_CIPHER_iv_length(cipher);
    if (!is_aead && static_cast<int>(iv_len) != expected_iv_len) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector", true);
    }

    auto* c = new (std::nothrow) NativeCipher();
    if (!c)
        return JS_ThrowOutOfMemory(ctx);
    c->cctx = EVP_CIPHER_CTX_new();
    c->encrypt = encrypt;
    c->is_aead = is_aead;
    c->is_gcm = is_gcm;
    c->auth_tag_len = tag_len > 0 ? tag_len : 16;

    if (!c->cctx ||
        EVP_CipherInit_ex(c->cctx, cipher, nullptr, nullptr, nullptr, encrypt ? 1 : 0) != 1) {
        delete c;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Cipher init failed");
    }
    if (is_aead) {
        if (iv_len == 0 || EVP_CIPHER_CTX_ctrl(c->cctx, EVP_CTRL_AEAD_SET_IVLEN,
                                               static_cast<int>(iv_len), nullptr) != 1) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "Invalid AEAD IV length", true);
        }
    }
    if (EVP_CipherInit_ex(c->cctx, nullptr, nullptr, key, iv_len > 0 ? iv : nullptr,
                          encrypt ? 1 : 0) != 1) {
        delete c;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Cipher key/iv setup failed");
    }
    JSValue obj = JS_NewObjectClass(ctx, g_cipher_class_id);
    if (JS_IsException(obj)) {
        delete c;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, c);
    return obj;
}

JSValue js_cipher_set_aad(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and aad required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (!c->is_aead) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "setAAD only supported for AEAD");
    }
    const uint8_t* aad = nullptr;
    size_t aad_len = 0;
    if (!read_bytes_view(ctx, argv[1], &aad, &aad_len)) {
        return JS_ThrowTypeError(ctx, "aad must be a byte view");
    }
    int out_len = 0;
    if (aad_len > 0 &&
        EVP_CipherUpdate(c->cctx, nullptr, &out_len, aad, static_cast<int>(aad_len)) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "setAAD failed");
    }
    return JS_UNDEFINED;
}

JSValue js_cipher_set_auth_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and tag required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (!c->is_aead || c->encrypt) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE",
                           "setAuthTag only supported on AEAD decipher");
    }
    const uint8_t* tag = nullptr;
    size_t tag_len = 0;
    if (!read_bytes_view(ctx, argv[1], &tag, &tag_len) || tag_len == 0 || tag_len > 16) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG", "Invalid authentication tag length");
    }
    c->auth_tag.assign(tag, tag + tag_len);
    c->auth_tag_set = true;
    return JS_UNDEFINED;
}

JSValue js_cipher_get_auth_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "handle required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (!c->is_aead || !c->encrypt || !c->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE",
                           "Unsupported state or unable to get auth tag");
    }
    return make_u8(ctx, c->auth_tag.data(), c->auth_tag.size());
}

JSValue js_cipher_set_auto_padding(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and flag required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    const int pad = JS_ToBool(ctx, argv[1]) ? 1 : 0;
    if (EVP_CIPHER_CTX_set_padding(c->cctx, pad) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "setAutoPadding failed");
    }
    return JS_UNDEFINED;
}

JSValue js_cipher_update(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "handle and data required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->finalized)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &len)) {
        return JS_ThrowTypeError(ctx, "data must be a byte view");
    }
    if (len == 0)
        return make_u8(ctx, nullptr, 0);
    const size_t bs = static_cast<size_t>(EVP_CIPHER_CTX_block_size(c->cctx));
    std::vector<uint8_t> out(len + bs);
    int out_len = 0;
    if (EVP_CipherUpdate(c->cctx, out.data(), &out_len, data, static_cast<int>(len)) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Cipher update failed");
    }
    return make_u8(ctx, out.data(), static_cast<size_t>(out_len));
}

JSValue js_cipher_final(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "handle required");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->finalized)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");
    c->finalized = true;
    if (c->is_aead && !c->encrypt) {
        if (!c->auth_tag_set ||
            EVP_CIPHER_CTX_ctrl(c->cctx, EVP_CTRL_AEAD_SET_TAG,
                                static_cast<int>(c->auth_tag.size()), c->auth_tag.data()) != 1) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                               "Unsupported state or unable to authenticate data");
        }
    }
    const size_t bs = static_cast<size_t>(EVP_CIPHER_CTX_block_size(c->cctx));
    std::vector<uint8_t> out(bs + 32);
    int out_len = 0;
    if (EVP_CipherFinal_ex(c->cctx, out.data(), &out_len) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                           "Unsupported state or unable to authenticate data");
    }
    if (c->is_aead && c->encrypt) {
        c->auth_tag.resize(c->auth_tag_len);
        if (EVP_CIPHER_CTX_ctrl(c->cctx, EVP_CTRL_AEAD_GET_TAG, static_cast<int>(c->auth_tag_len),
                                c->auth_tag.data()) != 1) {
            return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to read auth tag");
        }
    }
    return make_u8(ctx, out.data(), static_cast<size_t>(out_len));
}

// ---- NativeKeyObject ----
enum class KeyKind { kSecret, kPublic, kPrivate };

struct NativeKeyObject {
    KeyKind kind = KeyKind::kSecret;
    std::vector<uint8_t> secret;
    EVP_PKEY* pkey = nullptr;
    ~NativeKeyObject() {
        if (pkey)
            EVP_PKEY_free(pkey);
        if (!secret.empty())
            OPENSSL_cleanse(secret.data(), secret.size());
    }
};

void key_finalizer(JSRuntime*, JSValue val) {
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque(val, g_key_class_id));
    delete k;
}

static int password_cb(char* buf, int size, int, void* u) {
    auto* pass = static_cast<const std::string*>(u);
    if (!pass || pass->empty())
        return 0;
    const int n = std::min<int>(size, static_cast<int>(pass->size()));
    std::memcpy(buf, pass->data(), static_cast<size_t>(n));
    return n;
}

EVP_PKEY* parse_evp_key(JSContext* ctx, JSValueConst key_obj, bool want_private) {
    JSValue handle_val = JS_GetPropertyStr(ctx, key_obj, "handle");
    if (!JS_IsUndefined(handle_val)) {
        auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque(handle_val, g_key_class_id));
        JS_FreeValue(ctx, handle_val);
        if (!k || !k->pkey) {
            throw_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", "Expected asymmetric KeyObject");
            return nullptr;
        }
        EVP_PKEY_up_ref(k->pkey);
        return k->pkey;
    }
    JS_FreeValue(ctx, handle_val);

    JSValue fmt_val = JS_GetPropertyStr(ctx, key_obj, "format");
    const char* fmt_c = JS_IsString(fmt_val) ? JS_ToCString(ctx, fmt_val) : nullptr;
    const std::string format = fmt_c ? fmt_c : "pem";
    if (fmt_c)
        JS_FreeCString(ctx, fmt_c);
    JS_FreeValue(ctx, fmt_val);

    JSValue type_val = JS_GetPropertyStr(ctx, key_obj, "type");
    const char* type_c = JS_IsString(type_val) ? JS_ToCString(ctx, type_val) : nullptr;
    const std::string key_type = type_c ? type_c : "";
    if (type_c)
        JS_FreeCString(ctx, type_c);
    JS_FreeValue(ctx, type_val);

    std::string passphrase;
    JSValue pass_val = JS_GetPropertyStr(ctx, key_obj, "passphrase");
    if (!JS_IsUndefined(pass_val)) {
        const uint8_t* pdata = nullptr;
        size_t plen = 0;
        if (read_bytes_view(ctx, pass_val, &pdata, &plen) && pdata) {
            passphrase.assign(reinterpret_cast<const char*>(pdata), plen);
        }
    }
    JS_FreeValue(ctx, pass_val);

    JSValue key_val = JS_GetPropertyStr(ctx, key_obj, "key");
    const uint8_t* data = nullptr;
    size_t len = 0;
    const bool ok = read_bytes_view(ctx, key_val, &data, &len);
    if (!ok || !data || len == 0) {
        JS_FreeValue(ctx, key_val);
        throw_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", "Invalid key bytes");
        return nullptr;
    }

    EVP_PKEY* pkey = nullptr;
    if (format == "der") {
        const unsigned char* p = data;
        if (want_private) {
            pkey = d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(len));
        } else {
            pkey = d2i_PUBKEY(nullptr, &p, static_cast<long>(len));
            if (!pkey) {
                p = data;
                pkey = d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(len));
            }
        }
    } else {
        BIO* bio = BIO_new_mem_buf(data, static_cast<int>(len));
        if (bio) {
            if (want_private) {
                pkey = PEM_read_bio_PrivateKey(bio, nullptr,
                                               passphrase.empty() ? nullptr : password_cb,
                                               passphrase.empty() ? nullptr : &passphrase);
            } else {
                pkey = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
                if (!pkey) {
                    BIO_reset(bio);
                    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
                    if (cert) {
                        pkey = X509_get_pubkey(cert);
                        X509_free(cert);
                    }
                }
                if (!pkey) {
                    BIO_reset(bio);
                    pkey = PEM_read_bio_PrivateKey(bio, nullptr,
                                                   passphrase.empty() ? nullptr : password_cb,
                                                   passphrase.empty() ? nullptr : &passphrase);
                }
            }
            BIO_free(bio);
        }
    }
    JS_FreeValue(ctx, key_val);
    if (!pkey) {
        throw_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", "Failed to parse asymmetric key");
    }
    return pkey;
}

JSValue js_create_secret_key(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "key required");
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[0], &data, &len)) {
        return JS_ThrowTypeError(ctx, "secret key must be a byte view");
    }
    auto* k = new (std::nothrow) NativeKeyObject();
    if (!k)
        return JS_ThrowOutOfMemory(ctx);
    k->kind = KeyKind::kSecret;
    if (data && len > 0)
        k->secret.assign(data, data + len);
    JSValue obj = JS_NewObjectClass(ctx, g_key_class_id);
    if (JS_IsException(obj)) {
        delete k;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, k);
    return obj;
}

JSValue js_create_asym_key(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int magic) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "key required");
    const bool want_private = (magic != 0);
    EVP_PKEY* pkey = parse_evp_key(ctx, argv[0], want_private);
    if (!pkey)
        return JS_EXCEPTION;
    auto* k = new (std::nothrow) NativeKeyObject();
    if (!k) {
        EVP_PKEY_free(pkey);
        return JS_ThrowOutOfMemory(ctx);
    }
    k->kind = want_private ? KeyKind::kPrivate : KeyKind::kPublic;
    k->pkey = pkey;
    JSValue obj = JS_NewObjectClass(ctx, g_key_class_id);
    if (JS_IsException(obj)) {
        delete k;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, k);
    return obj;
}

JSValue js_key_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* k = argc >= 1 ? static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id))
                        : nullptr;
    if (!k)
        return JS_EXCEPTION;
    switch (k->kind) {
    case KeyKind::kSecret:
        return JS_NewString(ctx, "secret");
    case KeyKind::kPublic:
        return JS_NewString(ctx, "public");
    case KeyKind::kPrivate:
        return JS_NewString(ctx, "private");
    }
    return JS_UNDEFINED;
}

JSValue js_key_asym_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* k = argc >= 1 ? static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id))
                        : nullptr;
    if (!k)
        return JS_EXCEPTION;
    if (!k->pkey)
        return JS_UNDEFINED;
    const int base_id = EVP_PKEY_base_id(k->pkey);
    if (base_id == EVP_PKEY_RSA)
        return JS_NewString(ctx, "rsa");
    if (base_id == EVP_PKEY_RSA_PSS)
        return JS_NewString(ctx, "rsa-pss");
    if (base_id == EVP_PKEY_EC)
        return JS_NewString(ctx, "ec");
    if (base_id == EVP_PKEY_ED25519)
        return JS_NewString(ctx, "ed25519");
    if (base_id == EVP_PKEY_ED448)
        return JS_NewString(ctx, "ed448");
    if (base_id == EVP_PKEY_X25519)
        return JS_NewString(ctx, "x25519");
    return JS_UNDEFINED;
}

JSValue js_key_sym_size(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* k = argc >= 1 ? static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id))
                        : nullptr;
    if (!k)
        return JS_EXCEPTION;
    if (k->kind != KeyKind::kSecret)
        return JS_UNDEFINED;
    return JS_NewUint32(ctx, static_cast<uint32_t>(k->secret.size()));
}

JSValue js_key_export(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* k = argc >= 1 ? static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id))
                        : nullptr;
    if (!k)
        return JS_EXCEPTION;
    if (k->kind == KeyKind::kSecret) {
        return make_u8(ctx, k->secret.data(), k->secret.size());
    }
    std::string format = "pem";
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue f = JS_GetPropertyStr(ctx, argv[1], "format");
        if (JS_IsString(f)) {
            const char* s = JS_ToCString(ctx, f);
            if (s) {
                format = s;
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, f);
    }
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio)
        return JS_ThrowOutOfMemory(ctx);
    int rc = 0;
    if (format == "der") {
        if (k->kind == KeyKind::kPublic) {
            rc = i2d_PUBKEY_bio(bio, k->pkey);
        } else {
            PKCS8_PRIV_KEY_INFO* p8 = EVP_PKEY2PKCS8(k->pkey);
            if (p8) {
                rc = i2d_PKCS8_PRIV_KEY_INFO_bio(bio, p8);
                PKCS8_PRIV_KEY_INFO_free(p8);
            } else {
                rc = 0;
            }
        }
    } else {
        rc = (k->kind == KeyKind::kPublic)
                 ? PEM_write_bio_PUBKEY(bio, k->pkey)
                 : PEM_write_bio_PKCS8PrivateKey(bio, k->pkey, nullptr, nullptr, 0, nullptr,
                                                 nullptr);
    }
    if (rc != 1) {
        BIO_free(bio);
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Key export failed");
    }
    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio, &mem);
    JSValue out = (format == "der")
                      ? make_u8(ctx, reinterpret_cast<const uint8_t*>(mem->data), mem->length)
                      : JS_NewStringLen(ctx, mem->data, mem->length);
    BIO_free(bio);
    return out;
}

// ---- Sign / Verify (RSA PKCS1/PSS, ECDSA DER & ieee-p1363, Ed25519) ----
bool ecdsa_der_to_p1363(const uint8_t* der, size_t der_len, size_t coord_size,
                        std::vector<uint8_t>* out) {
    const unsigned char* p = der;
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_len));
    if (!sig)
        return false;
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    out->assign(coord_size * 2, 0);
    const bool ok = BN_bn2binpad(r, out->data(), static_cast<int>(coord_size)) >= 0 &&
                    BN_bn2binpad(s, out->data() + coord_size, static_cast<int>(coord_size)) >= 0;
    ECDSA_SIG_free(sig);
    return ok;
}

bool ecdsa_p1363_to_der(const uint8_t* raw, size_t raw_len, std::vector<uint8_t>* out) {
    if (raw_len == 0 || (raw_len & 1u) != 0)
        return false;
    const size_t half = raw_len / 2;
    BIGNUM* r = BN_bin2bn(raw, static_cast<int>(half), nullptr);
    BIGNUM* s = BN_bin2bn(raw + half, static_cast<int>(half), nullptr);
    ECDSA_SIG* sig = ECDSA_SIG_new();
    if (!r || !s || !sig || ECDSA_SIG_set0(sig, r, s) != 1) {
        if (sig)
            ECDSA_SIG_free(sig);
        else {
            BN_free(r);
            BN_free(s);
        }
        return false;
    }
    const int der_len = i2d_ECDSA_SIG(sig, nullptr);
    if (der_len <= 0) {
        ECDSA_SIG_free(sig);
        return false;
    }
    out->resize(static_cast<size_t>(der_len));
    unsigned char* dst = out->data();
    i2d_ECDSA_SIG(sig, &dst);
    ECDSA_SIG_free(sig);
    return true;
}

void configure_sign_verify_opts(JSContext* ctx, JSValueConst key_obj, EVP_PKEY* pkey,
                                EVP_PKEY_CTX* pctx, bool* want_p1363) {
    *want_p1363 = false;
    if (!JS_IsObject(key_obj))
        return;
    if (EVP_PKEY_base_id(pkey) == EVP_PKEY_RSA) {
        JSValue pad_val = JS_GetPropertyStr(ctx, key_obj, "padding");
        if (JS_IsNumber(pad_val)) {
            int32_t pad = 0;
            if (JS_ToInt32(ctx, &pad, pad_val) == 0) {
                EVP_PKEY_CTX_set_rsa_padding(pctx, pad);
                if (pad == RSA_PKCS1_PSS_PADDING) {
                    JSValue sl_val = JS_GetPropertyStr(ctx, key_obj, "saltLength");
                    if (JS_IsNumber(sl_val)) {
                        int32_t sl = RSA_PSS_SALTLEN_DIGEST;
                        if (JS_ToInt32(ctx, &sl, sl_val) == 0) {
                            EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, sl);
                        }
                    }
                    JS_FreeValue(ctx, sl_val);
                }
            }
        }
        JS_FreeValue(ctx, pad_val);
    }
    if (EVP_PKEY_base_id(pkey) == EVP_PKEY_EC) {
        JSValue enc_val = JS_GetPropertyStr(ctx, key_obj, "dsaEncoding");
        if (JS_IsString(enc_val)) {
            const char* s = JS_ToCString(ctx, enc_val);
            if (s && std::strcmp(s, "ieee-p1363") == 0) {
                *want_p1363 = true;
            }
            if (s)
                JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, enc_val);
    }
}

JSValue js_crypto_sign(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "sign requires algo, data, key");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);

    const uint8_t* data = nullptr;
    size_t data_len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &data_len)) {
        return JS_ThrowTypeError(ctx, "data must be a byte view");
    }
    EVP_PKEY* pkey = parse_evp_key(ctx, argv[2], true);
    if (!pkey)
        return JS_EXCEPTION;

    const int key_id = EVP_PKEY_base_id(pkey);
    const EVP_MD* md =
        (key_id == EVP_PKEY_ED25519 || key_id == EVP_PKEY_ED448) ? nullptr : lookup_md(algo);
    if (key_id != EVP_PKEY_ED25519 && key_id != EVP_PKEY_ED448 && !md) {
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    }

    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    EVP_PKEY_CTX* pctx = nullptr;
    if (!mctx || EVP_DigestSignInit(mctx, &pctx, md, nullptr, pkey) != 1) {
        if (mctx)
            EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "DigestSignInit failed");
    }
    bool want_p1363 = false;
    configure_sign_verify_opts(ctx, argv[2], pkey, pctx, &want_p1363);

    size_t sig_len = 0;
    static const uint8_t kEmpty = 0;
    const uint8_t* ptr = data ? data : &kEmpty;
    if (EVP_DigestSign(mctx, nullptr, &sig_len, ptr, data_len) != 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "DigestSign size query failed");
    }
    std::vector<uint8_t> sig(sig_len);
    if (EVP_DigestSign(mctx, sig.data(), &sig_len, ptr, data_len) != 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "DigestSign failed");
    }
    sig.resize(sig_len);
    const size_t ec_coord =
        (key_id == EVP_PKEY_EC) ? static_cast<size_t>((EVP_PKEY_bits(pkey) + 7) / 8) : 0;
    EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(pkey);

    if (want_p1363 && ec_coord > 0) {
        std::vector<uint8_t> p1363;
        if (!ecdsa_der_to_p1363(sig.data(), sig.size(), ec_coord, &p1363)) {
            return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "ECDSA P1363 conversion failed");
        }
        return make_u8(ctx, p1363.data(), p1363.size());
    }
    return make_u8(ctx, sig.data(), sig.size());
}

JSValue js_crypto_verify(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "verify requires algo, data, key, signature");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);

    const uint8_t* data = nullptr;
    size_t data_len = 0;
    const uint8_t* sig = nullptr;
    size_t sig_len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &data_len) ||
        !read_bytes_view(ctx, argv[3], &sig, &sig_len)) {
        return JS_ThrowTypeError(ctx, "data and signature must be byte views");
    }
    EVP_PKEY* pkey = parse_evp_key(ctx, argv[2], false);
    if (!pkey)
        return JS_EXCEPTION;

    const int key_id = EVP_PKEY_base_id(pkey);
    const EVP_MD* md =
        (key_id == EVP_PKEY_ED25519 || key_id == EVP_PKEY_ED448) ? nullptr : lookup_md(algo);
    if (key_id != EVP_PKEY_ED25519 && key_id != EVP_PKEY_ED448 && !md) {
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    }

    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    EVP_PKEY_CTX* pctx = nullptr;
    if (!mctx || EVP_DigestVerifyInit(mctx, &pctx, md, nullptr, pkey) != 1) {
        if (mctx)
            EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "DigestVerifyInit failed");
    }
    bool want_p1363 = false;
    configure_sign_verify_opts(ctx, argv[2], pkey, pctx, &want_p1363);

    std::vector<uint8_t> der_buf;
    const uint8_t* verify_sig = sig;
    size_t verify_sig_len = sig_len;
    if (want_p1363 && key_id == EVP_PKEY_EC) {
        if (!ecdsa_p1363_to_der(sig, sig_len, &der_buf)) {
            EVP_MD_CTX_free(mctx);
            EVP_PKEY_free(pkey);
            return JS_FALSE;
        }
        verify_sig = der_buf.data();
        verify_sig_len = der_buf.size();
    }
    static const uint8_t kEmpty = 0;
    const int rc = EVP_DigestVerify(mctx, verify_sig ? verify_sig : &kEmpty, verify_sig_len,
                                    data ? data : &kEmpty, data_len);
    EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(pkey);
    return JS_NewBool(ctx, rc == 1);
}

// ---- Random & timingSafeEqual ----
JSValue js_random_bytes(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "size required");
    uint32_t size = 0;
    if (JS_ToUint32(ctx, &size, argv[0]) < 0)
        return JS_EXCEPTION;
    if (size > 64u * 1024u * 1024u) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "randomBytes size exceeds 64 MiB limit", true);
    }
    std::vector<uint8_t> buf(size);
    if (size > 0 && RAND_bytes(buf.data(), static_cast<int>(size)) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "CSPRNG failure");
    }
    return make_u8(ctx, buf.data(), buf.size());
}

JSValue js_random_int(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "min and max required");
    int64_t min_v = 0;
    int64_t max_v = 0;
    if (JS_ToInt64(ctx, &min_v, argv[0]) < 0 || JS_ToInt64(ctx, &max_v, argv[1]) < 0 ||
        max_v <= min_v) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "invalid randomInt range", true);
    }
    const uint64_t range = static_cast<uint64_t>(max_v - min_v);
    const uint64_t limit =
        std::numeric_limits<uint64_t>::max() - (std::numeric_limits<uint64_t>::max() % range);
    uint64_t r = 0;
    do {
        if (RAND_bytes(reinterpret_cast<unsigned char*>(&r), sizeof(r)) != 1) {
            return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "CSPRNG failure");
        }
    } while (r >= limit);
    return JS_NewInt64(ctx, min_v + static_cast<int64_t>(r % range));
}

JSValue js_timing_safe_equal(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "two buffers required");
    const uint8_t* a = nullptr;
    size_t a_len = 0;
    const uint8_t* b = nullptr;
    size_t b_len = 0;
    if (!read_bytes_view(ctx, argv[0], &a, &a_len) || !read_bytes_view(ctx, argv[1], &b, &b_len)) {
        return JS_ThrowTypeError(ctx, "arguments must be byte views");
    }
    if (a_len != b_len) {
        return throw_coded(ctx, "ERR_CRYPTO_TIMING_SAFE_EQUAL_LENGTH",
                           "Input buffers must have the same byte length", true);
    }
    if (a_len == 0)
        return JS_TRUE;
    return JS_NewBool(ctx, CRYPTO_memcmp(a, b, a_len) == 0);
}

// ---- KDFs (CRYPTO-QUOTA-01) ----
bool validate_scrypt_params(uint64_t N, uint64_t r, uint64_t p, uint64_t maxmem, uint32_t keylen,
                            uint64_t* estimated_bytes_out, const char** err_out) {
    if (keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        *err_out = "scrypt keylen exceeds maximum";
        return false;
    }
    if (N < 2 || (N & (N - 1)) != 0 || N > NodeCryptoQuotaState::kMaxScryptN || r == 0 || p == 0) {
        *err_out = "Invalid scrypt parameters";
        return false;
    }
    if (maxmem > NodeCryptoQuotaState::kMaxScryptMaxMem) {
        *err_out = "scrypt maxmem exceeds 32 MiB ceiling";
        return false;
    }
    if (N > maxmem / 128ULL || r > (maxmem / 128ULL) / N) {
        *err_out = "scrypt memory limit exceeded";
        return false;
    }
    const uint64_t needed = 128ULL * N * r;
    if (needed > maxmem) {
        *err_out = "scrypt memory limit exceeded";
        return false;
    }
    *estimated_bytes_out = needed;
    return true;
}

bool try_acquire_kdf_quota(NodeCryptoQuotaState* quota, uint64_t bytes) {
    if (!quota)
        return true;
    uint32_t cur_jobs = quota->inflight_kdf_jobs.load(std::memory_order_relaxed);
    while (true) {
        if (cur_jobs >= NodeCryptoQuotaState::kMaxInflightKdfJobs)
            return false;
        if (quota->inflight_kdf_jobs.compare_exchange_weak(cur_jobs, cur_jobs + 1,
                                                           std::memory_order_acq_rel)) {
            break;
        }
    }
    uint64_t cur_bytes = quota->inflight_kdf_bytes.load(std::memory_order_relaxed);
    while (true) {
        if (bytes > NodeCryptoQuotaState::kMaxInflightKdfBytes ||
            cur_bytes > NodeCryptoQuotaState::kMaxInflightKdfBytes - bytes) {
            quota->inflight_kdf_jobs.fetch_sub(1, std::memory_order_acq_rel);
            return false;
        }
        if (quota->inflight_kdf_bytes.compare_exchange_weak(cur_bytes, cur_bytes + bytes,
                                                            std::memory_order_acq_rel)) {
            return true;
        }
    }
}

void release_kdf_quota(NodeCryptoQuotaState* quota, uint64_t bytes) {
    if (!quota)
        return;
    quota->inflight_kdf_bytes.fetch_sub(bytes, std::memory_order_acq_rel);
    quota->inflight_kdf_jobs.fetch_sub(1, std::memory_order_acq_rel);
}

bool run_hkdf_openssl(const EVP_MD* md, const std::vector<uint8_t>& ikm,
                      const std::vector<uint8_t>& salt, const std::vector<uint8_t>& info,
                      uint32_t keylen, std::vector<uint8_t>* out) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    if (!pctx)
        return false;
    out->resize(keylen);
    size_t out_len = keylen;
    static const uint8_t kEmpty = 0;
    const bool ok = EVP_PKEY_derive_init(pctx) > 0 && EVP_PKEY_CTX_set_hkdf_md(pctx, md) > 0 &&
                    EVP_PKEY_CTX_set1_hkdf_salt(pctx, salt.empty() ? &kEmpty : salt.data(),
                                                static_cast<int>(salt.size())) > 0 &&
                    EVP_PKEY_CTX_set1_hkdf_key(pctx, ikm.empty() ? &kEmpty : ikm.data(),
                                               static_cast<int>(ikm.size())) > 0 &&
                    EVP_PKEY_CTX_add1_hkdf_info(pctx, info.empty() ? &kEmpty : info.data(),
                                                static_cast<int>(info.size())) > 0 &&
                    EVP_PKEY_derive(pctx, out->data(), &out_len) > 0;
    EVP_PKEY_CTX_free(pctx);
    return ok;
}

JSValue js_pbkdf2_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "pbkdf2Sync requires 5 arguments");
    const uint8_t* pass = nullptr;
    size_t pass_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    uint32_t iterations = 0;
    uint32_t keylen = 0;
    if (!read_bytes_view(ctx, argv[0], &pass, &pass_len) ||
        !read_bytes_view(ctx, argv[1], &salt, &salt_len) ||
        JS_ToUint32(ctx, &iterations, argv[2]) < 0 || JS_ToUint32(ctx, &keylen, argv[3]) < 0) {
        return JS_ThrowTypeError(ctx, "invalid pbkdf2 arguments");
    }
    if (iterations == 0 || iterations > NodeCryptoQuotaState::kMaxPbkdf2Iterations ||
        keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "pbkdf2 iterations or keylen out of range",
                           true);
    }
    const char* raw_digest = JS_ToCString(ctx, argv[4]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const EVP_MD* md = lookup_md(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (!md)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");

    std::vector<uint8_t> out(keylen);
    static const uint8_t kEmpty = 0;
    if (PKCS5_PBKDF2_HMAC(reinterpret_cast<const char*>(pass ? pass : &kEmpty),
                          static_cast<int>(pass_len), salt ? salt : &kEmpty,
                          static_cast<int>(salt_len), static_cast<int>(iterations), md,
                          static_cast<int>(keylen), out.data()) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "PBKDF2 failed");
    }
    return make_u8(ctx, out.data(), out.size());
}

JSValue js_scrypt_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 7)
        return JS_ThrowTypeError(ctx, "scryptSync requires 7 arguments");
    const uint8_t* pass = nullptr;
    size_t pass_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    uint32_t keylen = 0;
    int64_t N = 0, r = 0, p = 0, maxmem = 0;
    if (!read_bytes_view(ctx, argv[0], &pass, &pass_len) ||
        !read_bytes_view(ctx, argv[1], &salt, &salt_len) ||
        JS_ToUint32(ctx, &keylen, argv[2]) < 0 || JS_ToInt64(ctx, &N, argv[3]) < 0 ||
        JS_ToInt64(ctx, &r, argv[4]) < 0 || JS_ToInt64(ctx, &p, argv[5]) < 0 ||
        JS_ToInt64(ctx, &maxmem, argv[6]) < 0 || N < 0 || r < 0 || p < 0 || maxmem < 0) {
        return JS_ThrowTypeError(ctx, "invalid scrypt arguments");
    }
    uint64_t needed = 0;
    const char* err_msg = nullptr;
    if (!validate_scrypt_params(static_cast<uint64_t>(N), static_cast<uint64_t>(r),
                                static_cast<uint64_t>(p), static_cast<uint64_t>(maxmem), keylen,
                                &needed, &err_msg)) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_SCRYPT_PARAMS", err_msg, true);
    }
    std::vector<uint8_t> out(keylen);
    static const uint8_t kEmpty = 0;
    if (EVP_PBE_scrypt(reinterpret_cast<const char*>(pass ? pass : &kEmpty), pass_len,
                       salt ? salt : &kEmpty, salt_len, static_cast<uint64_t>(N),
                       static_cast<uint64_t>(r), static_cast<uint64_t>(p),
                       static_cast<uint64_t>(maxmem), out.data(), out.size()) != 1) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "scrypt failed");
    }
    return make_u8(ctx, out.data(), out.size());
}

JSValue js_hkdf_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "hkdfSync requires 5 arguments");
    const char* raw_digest = JS_ToCString(ctx, argv[0]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const EVP_MD* md = lookup_md(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (!md)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");

    const uint8_t* ikm = nullptr;
    size_t ikm_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    const uint8_t* info = nullptr;
    size_t info_len = 0;
    uint32_t keylen = 0;
    if (!read_bytes_view(ctx, argv[1], &ikm, &ikm_len) ||
        !read_bytes_view(ctx, argv[2], &salt, &salt_len) ||
        !read_bytes_view(ctx, argv[3], &info, &info_len) ||
        JS_ToUint32(ctx, &keylen, argv[4]) < 0 || keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "invalid hkdf arguments", true);
    }
    std::vector<uint8_t> ikm_v(ikm, ikm + ikm_len);
    std::vector<uint8_t> salt_v(salt, salt + salt_len);
    std::vector<uint8_t> info_v(info, info + info_len);
    std::vector<uint8_t> out;
    if (!run_hkdf_openssl(md, ikm_v, salt_v, info_v, keylen, &out)) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HKDF failed");
    }
    return make_u8(ctx, out.data(), out.size());
}

// ---- Async KDF jobs on libuv threadpool with CRYPTO-QUOTA-01 + ALS propagation ----
enum class AsyncKdfKind { kPbkdf2, kScrypt, kHkdf };

struct AsyncKdfWork {
    uv_work_t req{};
    AsyncKdfKind kind = AsyncKdfKind::kPbkdf2;
    JSContext* ctx = nullptr;
    NodeCryptoQuotaState* quota = nullptr;
    uint64_t reserved_bytes = 0;
    JSValue callback = JS_UNDEFINED;
    JSValue als_snapshot = JS_UNDEFINED;
    void* ctx_data = nullptr;

    // Inputs
    std::vector<uint8_t> a;
    std::vector<uint8_t> b;
    std::vector<uint8_t> c;
    const EVP_MD* md = nullptr;
    uint32_t iterations = 0;
    uint32_t keylen = 0;
    uint64_t N = 0;
    uint64_t r = 0;
    uint64_t p = 0;
    uint64_t maxmem = 0;

    // Output
    std::vector<uint8_t> out;
    bool ok = false;
    std::string error;
};

void async_kdf_work_cb(uv_work_t* req) {
    auto* job = static_cast<AsyncKdfWork*>(req->data);
    if (job->quota && job->quota->shutting_down.load(std::memory_order_acquire)) {
        job->ok = false;
        job->error = "worker shutting down";
        return;
    }
    static const uint8_t kEmpty = 0;
    if (job->kind == AsyncKdfKind::kPbkdf2) {
        job->out.resize(job->keylen);
        job->ok = PKCS5_PBKDF2_HMAC(
                      reinterpret_cast<const char*>(job->a.empty() ? &kEmpty : job->a.data()),
                      static_cast<int>(job->a.size()), job->b.empty() ? &kEmpty : job->b.data(),
                      static_cast<int>(job->b.size()), static_cast<int>(job->iterations), job->md,
                      static_cast<int>(job->keylen), job->out.data()) == 1;
        if (!job->ok)
            job->error = "PBKDF2 failed";
    } else if (job->kind == AsyncKdfKind::kScrypt) {
        job->out.resize(job->keylen);
        job->ok = EVP_PBE_scrypt(
                      reinterpret_cast<const char*>(job->a.empty() ? &kEmpty : job->a.data()),
                      job->a.size(), job->b.empty() ? &kEmpty : job->b.data(), job->b.size(),
                      job->N, job->r, job->p, job->maxmem, job->out.data(), job->out.size()) == 1;
        if (!job->ok)
            job->error = "scrypt failed";
    } else {
        job->ok = run_hkdf_openssl(job->md, job->a, job->b, job->c, job->keylen, &job->out);
        if (!job->ok)
            job->error = "HKDF failed";
    }
}

void async_kdf_after_cb(uv_work_t* req, int status) {
    auto* job = static_cast<AsyncKdfWork*>(req->data);
    release_kdf_quota(job->quota, job->reserved_bytes);
    JSContext* ctx = job->ctx;
    if (!job->quota || !job->quota->shutting_down.load(std::memory_order_acquire)) {
        JSValue prev_als = JS_SwapAsyncLocalSnapshot(ctx, job->als_snapshot);
        job->als_snapshot = JS_UNDEFINED;
        JSValue argv[2] = {JS_NULL, JS_UNDEFINED};
        if (status != 0 || !job->ok) {
            argv[0] = make_coded_error(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                       job->error.empty() ? "KDF cancelled" : job->error.c_str());
        } else {
            argv[1] = make_u8(ctx, job->out.data(), job->out.size());
        }
        tjs_call_handler_ctx(ctx, job->ctx_data, job->callback, 2, argv);
        JS_FreeValue(ctx, argv[0]);
        JS_FreeValue(ctx, argv[1]);
        JS_FreeValue(ctx, JS_SwapAsyncLocalSnapshot(ctx, prev_als));
    }
    tjs_release_ctx(ctx, job->ctx_data);
    job->ctx_data = nullptr;
    JS_FreeValue(ctx, job->als_snapshot);
    JS_FreeValue(ctx, job->callback);
    delete job;
}

// Store CryptoBridgeContext* in JSValue opaque holder using an internal class.
static JSClassID g_bridge_holder_class_id = 0;

void bridge_holder_finalizer(JSRuntime*, JSValue val) {
    auto* b = static_cast<CryptoBridgeContext*>(JS_GetOpaque(val, g_bridge_holder_class_id));
    delete b;
}

JSValue js_pbkdf2_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                        JSValue* func_data) {
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || argc < 6 || !JS_IsFunction(ctx, argv[5])) {
        return JS_ThrowTypeError(ctx, "invalid pbkdf2 arguments");
    }
    const uint8_t* pass = nullptr;
    size_t pass_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    uint32_t iterations = 0, keylen = 0;
    if (!read_bytes_view(ctx, argv[0], &pass, &pass_len) ||
        !read_bytes_view(ctx, argv[1], &salt, &salt_len) ||
        JS_ToUint32(ctx, &iterations, argv[2]) < 0 || JS_ToUint32(ctx, &keylen, argv[3]) < 0) {
        return JS_ThrowTypeError(ctx, "invalid pbkdf2 arguments");
    }
    if (iterations == 0 || iterations > NodeCryptoQuotaState::kMaxPbkdf2Iterations ||
        keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "pbkdf2 iterations or keylen out of range",
                           true);
    }
    const char* raw_digest = JS_ToCString(ctx, argv[4]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const EVP_MD* md = lookup_md(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (!md)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");

    const uint64_t reserved = 4096ULL;
    if (!try_acquire_kdf_quota(b->quota, reserved)) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                           "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota, reserved);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kPbkdf2;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = reserved;
    job->callback = JS_DupValue(ctx, argv[5]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota, reserved);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return JS_EXCEPTION;
    }
    if (pass && pass_len > 0)
        job->a.assign(pass, pass + pass_len);
    if (salt && salt_len > 0)
        job->b.assign(salt, salt + salt_len);
    job->md = md;
    job->iterations = iterations;
    job->keylen = keylen;
    job->req.data = job;
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        release_kdf_quota(b->quota, reserved);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue PBKDF2 work");
    }
    return JS_UNDEFINED;
}

JSValue js_scrypt_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                        JSValue* func_data) {
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || argc < 8 || !JS_IsFunction(ctx, argv[7])) {
        return JS_ThrowTypeError(ctx, "invalid scrypt arguments");
    }
    const uint8_t* pass = nullptr;
    size_t pass_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    uint32_t keylen = 0;
    int64_t N = 0, r = 0, p = 0, maxmem = 0;
    if (!read_bytes_view(ctx, argv[0], &pass, &pass_len) ||
        !read_bytes_view(ctx, argv[1], &salt, &salt_len) ||
        JS_ToUint32(ctx, &keylen, argv[2]) < 0 || JS_ToInt64(ctx, &N, argv[3]) < 0 ||
        JS_ToInt64(ctx, &r, argv[4]) < 0 || JS_ToInt64(ctx, &p, argv[5]) < 0 ||
        JS_ToInt64(ctx, &maxmem, argv[6]) < 0 || N < 0 || r < 0 || p < 0 || maxmem < 0) {
        return JS_ThrowTypeError(ctx, "invalid scrypt arguments");
    }
    uint64_t needed = 0;
    const char* err_msg = nullptr;
    if (!validate_scrypt_params(static_cast<uint64_t>(N), static_cast<uint64_t>(r),
                                static_cast<uint64_t>(p), static_cast<uint64_t>(maxmem), keylen,
                                &needed, &err_msg)) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_SCRYPT_PARAMS", err_msg, true);
    }
    if (!try_acquire_kdf_quota(b->quota, needed)) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                           "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota, needed);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kScrypt;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = needed;
    job->callback = JS_DupValue(ctx, argv[7]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota, needed);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return JS_EXCEPTION;
    }
    if (pass && pass_len > 0)
        job->a.assign(pass, pass + pass_len);
    if (salt && salt_len > 0)
        job->b.assign(salt, salt + salt_len);
    job->keylen = keylen;
    job->N = static_cast<uint64_t>(N);
    job->r = static_cast<uint64_t>(r);
    job->p = static_cast<uint64_t>(p);
    job->maxmem = static_cast<uint64_t>(maxmem);
    job->req.data = job;
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        release_kdf_quota(b->quota, needed);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue scrypt work");
    }
    return JS_UNDEFINED;
}

JSValue js_hkdf_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                      JSValue* func_data) {
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || argc < 6 || !JS_IsFunction(ctx, argv[5])) {
        return JS_ThrowTypeError(ctx, "invalid hkdf arguments");
    }
    const char* raw_digest = JS_ToCString(ctx, argv[0]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const EVP_MD* md = lookup_md(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (!md)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");

    const uint8_t* ikm = nullptr;
    size_t ikm_len = 0;
    const uint8_t* salt = nullptr;
    size_t salt_len = 0;
    const uint8_t* info = nullptr;
    size_t info_len = 0;
    uint32_t keylen = 0;
    if (!read_bytes_view(ctx, argv[1], &ikm, &ikm_len) ||
        !read_bytes_view(ctx, argv[2], &salt, &salt_len) ||
        !read_bytes_view(ctx, argv[3], &info, &info_len) ||
        JS_ToUint32(ctx, &keylen, argv[4]) < 0 || keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "invalid hkdf arguments", true);
    }
    const uint64_t reserved = 4096ULL;
    if (!try_acquire_kdf_quota(b->quota, reserved)) {
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                           "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota, reserved);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kHkdf;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = reserved;
    job->callback = JS_DupValue(ctx, argv[5]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota, reserved);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return JS_EXCEPTION;
    }
    job->md = md;
    if (ikm && ikm_len > 0)
        job->a.assign(ikm, ikm + ikm_len);
    if (salt && salt_len > 0)
        job->b.assign(salt, salt + salt_len);
    if (info && info_len > 0)
        job->c.assign(info, info + info_len);
    job->keylen = keylen;
    job->req.data = job;
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        release_kdf_quota(b->quota, reserved);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue HKDF work");
    }
    return JS_UNDEFINED;
}

JSValue js_get_hashes(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    static constexpr const char* kHashes[] = {
        "md5",      "sha1",     "sha224",     "sha256",     "sha384",   "sha512",   "sha3-256",
        "sha3-384", "sha3-512", "blake2b512", "blake2s256", "shake128", "shake256",
    };
    JSValue arr = JS_NewArray(ctx);
    uint32_t i = 0;
    for (const char* name : kHashes) {
        JS_SetPropertyUint32(ctx, arr, i++, JS_NewString(ctx, name));
    }
    return arr;
}

JSValue js_get_ciphers(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    static constexpr const char* kCiphers[] = {
        "aes-128-cbc", "aes-192-cbc", "aes-256-cbc",       "aes-128-ctr", "aes-192-ctr",
        "aes-256-ctr", "aes-128-ecb", "aes-192-ecb",       "aes-256-ecb", "aes-128-gcm",
        "aes-192-gcm", "aes-256-gcm", "chacha20-poly1305",
    };
    JSValue arr = JS_NewArray(ctx);
    uint32_t i = 0;
    for (const char* name : kCiphers) {
        JS_SetPropertyUint32(ctx, arr, i++, JS_NewString(ctx, name));
    }
    return arr;
}

void ensure_class_registered(JSRuntime* rt, JSClassID* id, const char* name,
                             JSClassFinalizer* finalizer) {
    if (*id == 0) {
        JS_NewClassID(rt, id);
    }
    if (!JS_IsRegisteredClass(rt, *id)) {
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = name;
        def.finalizer = finalizer;
        JS_NewClass(rt, *id, &def);
    }
}

} // namespace

bool warm_openssl_for_nodejs_compat(std::string* error) {
    if (OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG | OPENSSL_INIT_ADD_ALL_CIPHERS |
                                OPENSSL_INIT_ADD_ALL_DIGESTS,
                            nullptr) != 1) {
        if (error)
            *error = "OPENSSL_init_crypto failed before sandbox";
        return false;
    }
    unsigned char warm_rand[16];
    if (RAND_bytes(warm_rand, sizeof(warm_rand)) != 1) {
        if (error)
            *error = "OpenSSL RAND_bytes warm-up failed before sandbox";
        return false;
    }
    OPENSSL_cleanse(warm_rand, sizeof(warm_rand));
    return true;
}

bool install_node_crypto_natives(JSContext* ctx, uv_loop_t* loop, JSValue native_obj,
                                 NodeCryptoQuotaState* quota) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    ensure_class_registered(rt, &g_hash_class_id, "CapsidNodeHash", hash_finalizer);
    ensure_class_registered(rt, &g_hmac_class_id, "CapsidNodeHmac", hmac_finalizer);
    ensure_class_registered(rt, &g_cipher_class_id, "CapsidNodeCipher", cipher_finalizer);
    ensure_class_registered(rt, &g_key_class_id, "CapsidNodeKeyObject", key_finalizer);
    ensure_class_registered(rt, &g_bridge_holder_class_id, "CapsidNodeCryptoBridge",
                            bridge_holder_finalizer);

    auto* bridge = new (std::nothrow) CryptoBridgeContext();
    if (!bridge)
        return false;
    bridge->ctx = ctx;
    bridge->loop = loop;
    bridge->quota = quota;
    JSValue holder = JS_NewObjectClass(ctx, g_bridge_holder_class_id);
    if (JS_IsException(holder)) {
        delete bridge;
        return false;
    }
    JS_SetOpaque(holder, bridge);

    const auto def = [&](const char* name, JSCFunction* fn, int len) -> bool {
        return JS_DefinePropertyValueStr(ctx, native_obj, name, JS_NewCFunction(ctx, fn, name, len),
                                         0) >= 0;
    };
    const auto def_magic = [&](const char* name, JSCFunctionMagic* fn, int len, int magic) -> bool {
        return JS_DefinePropertyValueStr(
                   ctx, native_obj, name,
                   JS_NewCFunctionMagic(ctx, fn, name, len, JS_CFUNC_generic_magic, magic), 0) >= 0;
    };
    const auto def_data = [&](const char* name, JSCFunctionData* fn, int len) -> bool {
        return JS_DefinePropertyValueStr(ctx, native_obj, name,
                                         JS_NewCFunctionData(ctx, fn, len, 0, 1, &holder), 0) >= 0;
    };

    const bool ok =
        def("cryptoHashCreate", js_hash_create, 2) && def("cryptoHashUpdate", js_hash_update, 2) &&
        def("cryptoHashDigest", js_hash_digest, 1) && def("cryptoHashCopy", js_hash_copy, 2) &&
        def("cryptoHmacCreate", js_hmac_create, 2) && def("cryptoHmacUpdate", js_hmac_update, 2) &&
        def("cryptoHmacDigest", js_hmac_digest, 1) &&
        def("cryptoCipherCreate", js_cipher_create, 5) &&
        def("cryptoCipherSetAAD", js_cipher_set_aad, 3) &&
        def("cryptoCipherSetAuthTag", js_cipher_set_auth_tag, 2) &&
        def("cryptoCipherGetAuthTag", js_cipher_get_auth_tag, 1) &&
        def("cryptoCipherSetAutoPadding", js_cipher_set_auto_padding, 2) &&
        def("cryptoCipherUpdate", js_cipher_update, 2) &&
        def("cryptoCipherFinal", js_cipher_final, 1) &&
        def("cryptoCreateSecretKey", js_create_secret_key, 1) &&
        def_magic("cryptoCreatePublicKey", js_create_asym_key, 1, 0) &&
        def_magic("cryptoCreatePrivateKey", js_create_asym_key, 1, 1) &&
        def("cryptoKeyType", js_key_type, 1) &&
        def("cryptoKeyAsymmetricType", js_key_asym_type, 1) &&
        def("cryptoKeySymmetricSize", js_key_sym_size, 1) &&
        def("cryptoKeyExport", js_key_export, 2) && def("cryptoSign", js_crypto_sign, 3) &&
        def("cryptoVerify", js_crypto_verify, 4) && def("cryptoRandomBytes", js_random_bytes, 1) &&
        def("cryptoRandomInt", js_random_int, 2) &&
        def("cryptoTimingSafeEqual", js_timing_safe_equal, 2) &&
        def("cryptoPbkdf2Sync", js_pbkdf2_sync, 5) && def("cryptoScryptSync", js_scrypt_sync, 7) &&
        def("cryptoHkdfSync", js_hkdf_sync, 5) &&
        def_data("cryptoPbkdf2Async", js_pbkdf2_async, 6) &&
        def_data("cryptoScryptAsync", js_scrypt_async, 8) &&
        def_data("cryptoHkdfAsync", js_hkdf_async, 6) && def("cryptoGetHashes", js_get_hashes, 0) &&
        def("cryptoGetCiphers", js_get_ciphers, 0);
    JS_FreeValue(ctx, holder);
    return ok;
}

} // namespace worker
} // namespace capsid
