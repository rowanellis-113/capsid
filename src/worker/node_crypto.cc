// Native mbedcrypto + TweetNaCl Ed25519 + RFC 7914 scrypt + RFC 7693 BLAKE2
// bindings for workerlet node:crypto (NC-P0-2, NC-P0-4, NC-P1-1, NC-P1-2, CRYPTO-QUOTA-01).
//
// Zero OpenSSL dependency in workerlet-core: reuses vendored mbedcrypto and
// ed25519 already linked into libtjs, keeping disabled-feature Worker PSS at
// +0.0 KiB vs main while working inside strict Linux/macOS/Windows sandboxes.

#include "worker/node_crypto.h"

extern "C" {
#include "ed25519.h"
int tjs_capture_ctx(JSContext* ctx, void** out_ctx_data);
void tjs_release_ctx(JSContext* ctx, void* ctx_data);
void tjs_call_timer_handler_ctx(JSContext* ctx, void* ctx_data, JSValue func, int argc,
                                JSValue* argv);
bool tjs_top_level_timer_denied(JSContext* ctx);
}

#include <mbedtls/asn1.h>
#include <mbedtls/asn1write.h>
#include <mbedtls/base64.h>
#include <mbedtls/bignum.h>
#include <mbedtls/chachapoly.h>
#include <mbedtls/cipher.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/gcm.h>
#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/rsa.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <cerrno>
#include <sys/random.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace workerlet {
namespace worker {

enum class AsyncKdfKind { kPbkdf2, kScrypt, kHkdf };

int ct_memcmp_const_time(const uint8_t* a, const uint8_t* b, size_t len) {
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff != 0 ? 1 : 0;
}

enum class HashAlgoKind {
    kInvalid = 0,
    kMbedMd,
    kBlake2b512,
    kBlake2s256,
};

struct HashAlgoSpec {
    HashAlgoKind kind;
    mbedtls_md_type_t md_type;
    size_t digest_len;
    size_t block_len;
    HashAlgoSpec()
        : kind(HashAlgoKind::kInvalid), md_type(MBEDTLS_MD_NONE), digest_len(0), block_len(64) {}
    HashAlgoSpec(HashAlgoKind k, mbedtls_md_type_t m, size_t d, size_t b)
        : kind(k), md_type(m), digest_len(d), block_len(b) {}
};

struct AsyncKdfWork {
    uv_work_t req{};
    AsyncKdfKind kind = AsyncKdfKind::kPbkdf2;
    JSContext* ctx = nullptr;
    std::shared_ptr<NodeCryptoQuotaState> quota;
    uint64_t reserved_bytes = 0;
    JSValue callback = JS_UNDEFINED;
    JSValue als_snapshot = JS_UNDEFINED;
    void* ctx_data = nullptr;

    // Inputs
    std::vector<uint8_t> a;
    std::vector<uint8_t> b;
    std::vector<uint8_t> c;
    HashAlgoSpec hash_spec;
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

namespace {

// ---- OS CSPRNG (sandbox-safe on Linux Landlock/seccomp, macOS Seatbelt, Windows Low-IL) ----
bool os_random_bytes(uint8_t* out, size_t len) {
    if (len == 0)
        return true;
#if defined(_WIN32)
    size_t done = 0;
    while (done < len) {
        const ULONG chunk = static_cast<ULONG>(
            std::min<size_t>(len - done, static_cast<size_t>(std::numeric_limits<ULONG>::max())));
        if (BCryptGenRandom(nullptr, out + done, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            return false;
        }
        done += chunk;
    }
    return true;
#elif defined(__APPLE__)
    arc4random_buf(out, len);
    return true;
#else
    size_t done = 0;
    while (done < len) {
        const ssize_t n = getrandom(out + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        done += static_cast<size_t>(n);
    }
    return true;
#endif
}

int mbedtls_os_rng(void*, unsigned char* output, size_t len) {
    return os_random_bytes(output, len) ? 0 : MBEDTLS_ERR_PK_BAD_INPUT_DATA;
}

// ---- Minimal RFC 7693 BLAKE2b-512 & BLAKE2s-256 (zero .data.rel.ro) ----
struct Blake2bState {
    uint64_t h[8];
    uint64_t t[2];
    uint8_t buf[128];
    size_t buflen;
    size_t outlen;
};

static constexpr uint64_t kBlake2bIV[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};
static constexpr uint8_t kBlake2Sigma[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
};

inline uint64_t rotr64(uint64_t x, unsigned n) { return (x >> n) | (x << (64u - n)); }
inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
inline uint32_t rotl32(uint32_t x, unsigned n) { return (x << n) | (x >> (32u - n)); }

inline uint64_t load64_le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}
inline uint32_t load32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline void store64_le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xffu);
}
inline void store32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

void blake2b_compress(Blake2bState* S, const uint8_t block[128], bool last) {
    uint64_t m[16];
    uint64_t v[16];
    for (int i = 0; i < 16; ++i)
        m[i] = load64_le(block + i * 8);
    for (int i = 0; i < 8; ++i) {
        v[i] = S->h[i];
        v[i + 8] = kBlake2bIV[i];
    }
    v[12] ^= S->t[0];
    v[13] ^= S->t[1];
    if (last)
        v[14] = ~v[14];
    auto G = [&](int a, int b, int c, int d, uint64_t x, uint64_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = rotr64(v[d] ^ v[a], 32);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 24);
        v[a] = v[a] + v[b] + y;
        v[d] = rotr64(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 63);
    };
    for (int r = 0; r < 12; ++r) {
        const uint8_t* s = kBlake2Sigma[r];
        G(0, 4, 8, 12, m[s[0]], m[s[1]]);
        G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        G(2, 6, 10, 14, m[s[4]], m[s[5]]);
        G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        G(0, 5, 10, 15, m[s[8]], m[s[9]]);
        G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        G(2, 7, 8, 13, m[s[12]], m[s[13]]);
        G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i)
        S->h[i] ^= v[i] ^ v[i + 8];
}

void blake2b_init(Blake2bState* S, size_t outlen) {
    std::memset(S, 0, sizeof(*S));
    for (int i = 0; i < 8; ++i)
        S->h[i] = kBlake2bIV[i];
    S->outlen = outlen;
    S->h[0] ^= 0x01010000ULL ^ static_cast<uint64_t>(outlen);
}

void blake2b_update(Blake2bState* S, const uint8_t* in, size_t inlen) {
    while (inlen > 0) {
        if (S->buflen == 128) {
            S->t[0] += 128;
            if (S->t[0] < 128)
                S->t[1] += 1;
            blake2b_compress(S, S->buf, false);
            S->buflen = 0;
        }
        const size_t take = std::min<size_t>(128 - S->buflen, inlen);
        std::memcpy(S->buf + S->buflen, in, take);
        S->buflen += take;
        in += take;
        inlen -= take;
    }
}

void blake2b_final(Blake2bState* S, uint8_t* out) {
    S->t[0] += S->buflen;
    if (S->t[0] < S->buflen)
        S->t[1] += 1;
    if (S->buflen < 128)
        std::memset(S->buf + S->buflen, 0, 128 - S->buflen);
    blake2b_compress(S, S->buf, true);
    uint8_t tmp[64];
    for (int i = 0; i < 8; ++i)
        store64_le(tmp + i * 8, S->h[i]);
    std::memcpy(out, tmp, S->outlen);
}

struct Blake2sState {
    uint32_t h[8];
    uint32_t t[2];
    uint8_t buf[64];
    size_t buflen;
    size_t outlen;
};

static constexpr uint32_t kBlake2sIV[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

void blake2s_compress(Blake2sState* S, const uint8_t block[64], bool last) {
    uint32_t m[16];
    uint32_t v[16];
    for (int i = 0; i < 16; ++i)
        m[i] = load32_le(block + i * 4);
    for (int i = 0; i < 8; ++i) {
        v[i] = S->h[i];
        v[i + 8] = kBlake2sIV[i];
    }
    v[12] ^= S->t[0];
    v[13] ^= S->t[1];
    if (last)
        v[14] = ~v[14];
    auto G = [&](int a, int b, int c, int d, uint32_t x, uint32_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = rotr32(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = rotr32(v[b] ^ v[c], 12);
        v[a] = v[a] + v[b] + y;
        v[d] = rotr32(v[d] ^ v[a], 8);
        v[c] = v[c] + v[d];
        v[b] = rotr32(v[b] ^ v[c], 7);
    };
    for (int r = 0; r < 10; ++r) {
        const uint8_t* s = kBlake2Sigma[r];
        G(0, 4, 8, 12, m[s[0]], m[s[1]]);
        G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        G(2, 6, 10, 14, m[s[4]], m[s[5]]);
        G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        G(0, 5, 10, 15, m[s[8]], m[s[9]]);
        G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        G(2, 7, 8, 13, m[s[12]], m[s[13]]);
        G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i)
        S->h[i] ^= v[i] ^ v[i + 8];
}

void blake2s_init(Blake2sState* S, size_t outlen) {
    std::memset(S, 0, sizeof(*S));
    for (int i = 0; i < 8; ++i)
        S->h[i] = kBlake2sIV[i];
    S->outlen = outlen;
    S->h[0] ^= 0x01010000u ^ static_cast<uint32_t>(outlen);
}

void blake2s_update(Blake2sState* S, const uint8_t* in, size_t inlen) {
    while (inlen > 0) {
        if (S->buflen == 64) {
            S->t[0] += 64;
            if (S->t[0] < 64)
                S->t[1] += 1;
            blake2s_compress(S, S->buf, false);
            S->buflen = 0;
        }
        const size_t take = std::min<size_t>(64 - S->buflen, inlen);
        std::memcpy(S->buf + S->buflen, in, take);
        S->buflen += take;
        in += take;
        inlen -= take;
    }
}

void blake2s_final(Blake2sState* S, uint8_t* out) {
    S->t[0] += static_cast<uint32_t>(S->buflen);
    if (S->t[0] < static_cast<uint32_t>(S->buflen))
        S->t[1] += 1;
    if (S->buflen < 64)
        std::memset(S->buf + S->buflen, 0, 64 - S->buflen);
    blake2s_compress(S, S->buf, true);
    uint8_t tmp[32];
    for (int i = 0; i < 8; ++i)
        store32_le(tmp + i * 4, S->h[i]);
    std::memcpy(out, tmp, S->outlen);
}

// ---- Minimal RFC 7914 scrypt (uses mbedtls_pkcs5_pbkdf2_hmac_ext SHA-256) ----
void salsa20_8_core(uint32_t B[16]) {
    uint32_t x[16];
    std::memcpy(x, B, sizeof(x));
    for (int i = 0; i < 8; i += 2) {
        x[4] ^= rotl32(x[0] + x[12], 7);
        x[8] ^= rotl32(x[4] + x[0], 9);
        x[12] ^= rotl32(x[8] + x[4], 13);
        x[0] ^= rotl32(x[12] + x[8], 18);
        x[9] ^= rotl32(x[5] + x[1], 7);
        x[13] ^= rotl32(x[9] + x[5], 9);
        x[1] ^= rotl32(x[13] + x[9], 13);
        x[5] ^= rotl32(x[1] + x[13], 18);
        x[14] ^= rotl32(x[10] + x[6], 7);
        x[2] ^= rotl32(x[14] + x[10], 9);
        x[6] ^= rotl32(x[2] + x[14], 13);
        x[10] ^= rotl32(x[6] + x[2], 18);
        x[3] ^= rotl32(x[15] + x[11], 7);
        x[7] ^= rotl32(x[3] + x[15], 9);
        x[11] ^= rotl32(x[7] + x[3], 13);
        x[15] ^= rotl32(x[11] + x[7], 18);

        x[1] ^= rotl32(x[0] + x[3], 7);
        x[2] ^= rotl32(x[1] + x[0], 9);
        x[3] ^= rotl32(x[2] + x[1], 13);
        x[0] ^= rotl32(x[3] + x[2], 18);
        x[6] ^= rotl32(x[5] + x[4], 7);
        x[7] ^= rotl32(x[6] + x[5], 9);
        x[4] ^= rotl32(x[7] + x[6], 13);
        x[5] ^= rotl32(x[4] + x[7], 18);
        x[11] ^= rotl32(x[10] + x[9], 7);
        x[8] ^= rotl32(x[11] + x[10], 9);
        x[9] ^= rotl32(x[8] + x[11], 13);
        x[10] ^= rotl32(x[9] + x[8], 18);
        x[12] ^= rotl32(x[15] + x[14], 7);
        x[13] ^= rotl32(x[12] + x[15], 9);
        x[14] ^= rotl32(x[13] + x[12], 13);
        x[15] ^= rotl32(x[14] + x[13], 18);
    }
    for (int i = 0; i < 16; ++i)
        B[i] += x[i];
}

void scrypt_blockmix(const uint32_t* B, uint32_t* Y, size_t r) {
    uint32_t X[16];
    std::memcpy(X, B + (2 * r - 1) * 16, sizeof(X));
    for (size_t i = 0; i < 2 * r; ++i) {
        for (int k = 0; k < 16; ++k)
            X[k] ^= B[i * 16 + k];
        salsa20_8_core(X);
        const size_t dst = (i & 1u) ? (r + (i >> 1)) : (i >> 1);
        std::memcpy(Y + dst * 16, X, sizeof(X));
    }
}

struct ZeroizeGuard {
    void* ptr;
    size_t len;
    ZeroizeGuard(void* p, size_t n) : ptr(p), len(n) {}
    ~ZeroizeGuard() {
        if (ptr && len > 0)
            mbedtls_platform_zeroize(ptr, len);
    }
    ZeroizeGuard(const ZeroizeGuard&) = delete;
    ZeroizeGuard& operator=(const ZeroizeGuard&) = delete;
};

bool run_scrypt_rfc7914(const uint8_t* pass, size_t pass_len, const uint8_t* salt, size_t salt_len,
                        uint64_t N, uint64_t r, uint64_t p, uint8_t* out, size_t out_len,
                        const std::atomic<bool>* cancel_flag) {
    static const uint8_t kEmpty = 0;
    const uint8_t* pass_p = pass_len > 0 && pass ? pass : &kEmpty;
    const uint8_t* salt_p = salt_len > 0 && salt ? salt : &kEmpty;
    const size_t block_bytes = static_cast<size_t>(128ULL * r);
    const size_t block_words = static_cast<size_t>(32ULL * r);
    const size_t b_bytes = static_cast<size_t>(128ULL * r * p);
    std::vector<uint8_t> B(b_bytes);
    ZeroizeGuard guard_b(B.data(), B.size());
    if (mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, pass_p, pass_len, salt_p, salt_len, 1,
                                      static_cast<uint32_t>(b_bytes), B.data()) != 0) {
        return false;
    }
    std::vector<uint32_t> V(static_cast<size_t>(N) * block_words);
    ZeroizeGuard guard_v(V.data(), V.size() * sizeof(uint32_t));
    std::vector<uint32_t> X(block_words);
    ZeroizeGuard guard_x(X.data(), X.size() * sizeof(uint32_t));
    std::vector<uint32_t> Y(block_words);
    ZeroizeGuard guard_y(Y.data(), Y.size() * sizeof(uint32_t));
    const uint64_t n_mask = N - 1;
    for (uint64_t lane = 0; lane < p; ++lane) {
        const uint8_t* lane_b = B.data() + lane * block_bytes;
        for (size_t k = 0; k < block_words; ++k)
            X[k] = load32_le(lane_b + k * 4);
        for (uint64_t i = 0; i < N; ++i) {
            if (cancel_flag && (i & 0x3ffu) == 0 && cancel_flag->load(std::memory_order_acquire)) {
                return false;
            }
            std::memcpy(V.data() + static_cast<size_t>(i) * block_words, X.data(),
                        block_words * sizeof(uint32_t));
            scrypt_blockmix(X.data(), Y.data(), static_cast<size_t>(r));
            X.swap(Y);
        }
        for (uint64_t i = 0; i < N; ++i) {
            if (cancel_flag && (i & 0x3ffu) == 0 && cancel_flag->load(std::memory_order_acquire)) {
                return false;
            }
            const uint64_t j =
                (static_cast<uint64_t>(X[(2 * static_cast<size_t>(r) - 1) * 16]) |
                 (static_cast<uint64_t>(X[(2 * static_cast<size_t>(r) - 1) * 16 + 1]) << 32)) &
                n_mask;
            const uint32_t* vj = V.data() + static_cast<size_t>(j) * block_words;
            for (size_t k = 0; k < block_words; ++k)
                X[k] ^= vj[k];
            scrypt_blockmix(X.data(), Y.data(), static_cast<size_t>(r));
            X.swap(Y);
        }
        uint8_t* dst = B.data() + lane * block_bytes;
        for (size_t k = 0; k < block_words; ++k)
            store32_le(dst + k * 4, X[k]);
    }
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, pass_p, pass_len, B.data(), B.size(), 1,
                                         static_cast<uint32_t>(out_len), out) == 0;
}

// ---- JS Helpers ----
struct CryptoBridgeContext {
    JSContext* ctx = nullptr;
    uv_loop_t* loop = nullptr;
    std::shared_ptr<NodeCryptoQuotaState> quota;
};

static JSClassID g_hash_class_id = 0;
static JSClassID g_hmac_class_id = 0;
static JSClassID g_cipher_class_id = 0;
static JSClassID g_key_class_id = 0;
static JSClassID g_bridge_holder_class_id = 0;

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

JSValue throw_error_coded(JSContext* ctx, const char* code, const char* msg) {
    JSValue err = JS_NewError(ctx);
    if (JS_IsObject(err)) {
        JS_DefinePropertyValueStr(ctx, err, "message", JS_NewString(ctx, msg),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_DefinePropertyValueStr(ctx, err, "code", JS_NewString(ctx, code),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return JS_Throw(ctx, err);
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
        // RA-P1-1: Detached ArrayBuffer sets ab_size = 0 and a pending TypeError.
        if (!ptr) {
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                return false;
            }
            if (length > 0)
                return false;
        }
        *data = ptr ? ptr + offset : nullptr;
        *size = length;
        return true;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    size_t ab_size = 0;
    uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, val);
    if (!ptr) {
        if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return false;
        }
        *data = nullptr;
        *size = 0;
        return true;
    }
    *data = ptr;
    *size = ab_size;
    return true;
}

// Always returns a raw ArrayBuffer so native code never looks up mutable globalThis.Uint8Array.
JSValue make_ab(JSContext* ctx, const uint8_t* data, size_t size) {
    static const uint8_t kEmpty = 0;
    return JS_NewArrayBufferCopy(ctx, size > 0 && data ? data : &kEmpty, size);
}

std::string normalize_algo_name(const char* raw) {
    std::string out;
    if (!raw)
        return out;
    for (const char* p = raw; *p; ++p) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    }
    return out;
}

HashAlgoSpec lookup_hash_algo(const std::string& name) {
    if (name == "md5")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_MD5, 16, 64};
    if (name == "sha1" || name == "sha-1" || name == "rsa-sha1")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA1, 20, 64};
    if (name == "sha224" || name == "sha-224" || name == "rsa-sha224")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA224, 28, 64};
    if (name == "sha256" || name == "sha-256" || name == "rsa-sha256")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA256, 32, 64};
    if (name == "sha384" || name == "sha-384" || name == "rsa-sha384")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA384, 48, 128};
    if (name == "sha512" || name == "sha-512" || name == "rsa-sha512")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA512, 64, 128};
    if (name == "sha3-224")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA3_224, 28, 144};
    if (name == "sha3-256")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA3_256, 32, 136};
    if (name == "sha3-384")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA3_384, 48, 104};
    if (name == "sha3-512")
        return {HashAlgoKind::kMbedMd, MBEDTLS_MD_SHA3_512, 64, 72};
    if (name == "blake2b512")
        return {HashAlgoKind::kBlake2b512, MBEDTLS_MD_NONE, 64, 128};
    if (name == "blake2s256")
        return {HashAlgoKind::kBlake2s256, MBEDTLS_MD_NONE, 32, 64};
    return {};
}

bool compute_oneshot_hash(const HashAlgoSpec& spec, const uint8_t* data, size_t len, uint8_t* out) {
    static const uint8_t kEmpty = 0;
    const uint8_t* ptr = len > 0 && data ? data : &kEmpty;
    if (spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* info = mbedtls_md_info_from_type(spec.md_type);
        return info != nullptr && mbedtls_md(info, ptr, len, out) == 0;
    }
    if (spec.kind == HashAlgoKind::kBlake2b512) {
        Blake2bState st;
        blake2b_init(&st, 64);
        blake2b_update(&st, ptr, len);
        blake2b_final(&st, out);
        return true;
    }
    if (spec.kind == HashAlgoKind::kBlake2s256) {
        Blake2sState st;
        blake2s_init(&st, 32);
        blake2s_update(&st, ptr, len);
        blake2s_final(&st, out);
        return true;
    }
    return false;
}

bool compute_hmac_generic(const HashAlgoSpec& spec, const uint8_t* key, size_t key_len,
                          const uint8_t* msg, size_t msg_len, uint8_t* out) {
    static const uint8_t kEmpty = 0;
    const uint8_t* kp = key_len > 0 && key ? key : &kEmpty;
    const uint8_t* mp = msg_len > 0 && msg ? msg : &kEmpty;
    if (spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* info = mbedtls_md_info_from_type(spec.md_type);
        return info != nullptr && mbedtls_md_hmac(info, kp, key_len, mp, msg_len, out) == 0;
    }
    // Generic RFC 2104 HMAC for BLAKE2b512 / BLAKE2s256
    std::vector<uint8_t> kblock(spec.block_len, 0);
    if (key_len > spec.block_len) {
        if (!compute_oneshot_hash(spec, kp, key_len, kblock.data()))
            return false;
    } else if (key_len > 0) {
        std::memcpy(kblock.data(), kp, key_len);
    }
    std::vector<uint8_t> inner(spec.block_len + msg_len);
    for (size_t i = 0; i < spec.block_len; ++i)
        inner[i] = static_cast<uint8_t>(kblock[i] ^ 0x36u);
    if (msg_len > 0)
        std::memcpy(inner.data() + spec.block_len, mp, msg_len);
    uint8_t inner_hash[64];
    if (!compute_oneshot_hash(spec, inner.data(), inner.size(), inner_hash))
        return false;
    std::vector<uint8_t> outer(spec.block_len + spec.digest_len);
    for (size_t i = 0; i < spec.block_len; ++i)
        outer[i] = static_cast<uint8_t>(kblock[i] ^ 0x5cu);
    std::memcpy(outer.data() + spec.block_len, inner_hash, spec.digest_len);
    const bool ok = compute_oneshot_hash(spec, outer.data(), outer.size(), out);
    mbedtls_platform_zeroize(kblock.data(), kblock.size());
    return ok;
}

// ---- Native Hash Handle ----
struct NativeHash {
    HashAlgoSpec spec;
    mbedtls_md_context_t md_ctx;
    bool md_initialized = false;
    Blake2bState b2b{};
    Blake2sState b2s{};
    bool finalized = false;

    NativeHash() { mbedtls_md_init(&md_ctx); }
    ~NativeHash() {
        if (md_initialized)
            mbedtls_md_free(&md_ctx);
    }
};

void hash_finalizer(JSRuntime*, JSValue val) {
    auto* h = static_cast<NativeHash*>(JS_GetOpaque(val, g_hash_class_id));
    delete h;
}

JSValue js_hash_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "hash algorithm required");
    const char* raw = JS_ToCString(ctx, argv[0]);
    if (!raw)
        return JS_EXCEPTION;
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw));
    JS_FreeCString(ctx, raw);
    if (spec.kind == HashAlgoKind::kInvalid) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    }
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        int32_t out_len = -1;
        if (JS_ToInt32(ctx, &out_len, argv[1]) < 0)
            return JS_EXCEPTION;
        if (out_len >= 0 && static_cast<size_t>(out_len) != spec.digest_len) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST",
                               "Output length is not supported for fixed-length digest algorithm");
        }
    }
    auto* h = new (std::nothrow) NativeHash();
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    h->spec = spec;
    if (spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* info = mbedtls_md_info_from_type(spec.md_type);
        if (!info || mbedtls_md_setup(&h->md_ctx, info, 0) != 0 ||
            mbedtls_md_starts(&h->md_ctx) != 0) {
            delete h;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to initialize hash");
        }
        h->md_initialized = true;
    } else if (spec.kind == HashAlgoKind::kBlake2b512) {
        blake2b_init(&h->b2b, 64);
    } else {
        blake2s_init(&h->b2s, 32);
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
        return JS_ThrowTypeError(ctx, "hashUpdate requires handle and data");
    auto* h = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_error_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &len)) {
        return JS_ThrowTypeError(ctx, "hash data must be a byte view");
    }
    if (len > 0 && data) {
        if (h->spec.kind == HashAlgoKind::kMbedMd) {
            if (mbedtls_md_update(&h->md_ctx, data, len) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Hash update failed");
            }
        } else if (h->spec.kind == HashAlgoKind::kBlake2b512) {
            blake2b_update(&h->b2b, data, len);
        } else {
            blake2s_update(&h->b2s, data, len);
        }
    }
    return JS_UNDEFINED;
}

JSValue js_hash_digest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "hashDigest requires handle");
    auto* h = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_error_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    h->finalized = true;
    uint8_t out[64];
    if (h->spec.kind == HashAlgoKind::kMbedMd) {
        if (mbedtls_md_finish(&h->md_ctx, out) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Hash digest failed");
        }
    } else if (h->spec.kind == HashAlgoKind::kBlake2b512) {
        blake2b_final(&h->b2b, out);
    } else {
        blake2s_final(&h->b2s, out);
    }
    return make_ab(ctx, out, h->spec.digest_len);
}

JSValue js_hash_copy(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "hashCopy requires handle");
    auto* src = static_cast<NativeHash*>(JS_GetOpaque2(ctx, argv[0], g_hash_class_id));
    if (!src)
        return JS_EXCEPTION;
    if (src->finalized) {
        return throw_error_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        int32_t out_len = -1;
        if (JS_ToInt32(ctx, &out_len, argv[1]) < 0)
            return JS_EXCEPTION;
        if (out_len >= 0 && static_cast<size_t>(out_len) != src->spec.digest_len) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST",
                               "Output length is not supported for fixed-length digest algorithm");
        }
    }
    auto* dst = new (std::nothrow) NativeHash();
    if (!dst)
        return JS_ThrowOutOfMemory(ctx);
    dst->spec = src->spec;
    if (src->spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* info = mbedtls_md_info_from_type(src->spec.md_type);
        if (!info || mbedtls_md_setup(&dst->md_ctx, info, 0) != 0 ||
            mbedtls_md_clone(&dst->md_ctx, &src->md_ctx) != 0) {
            delete dst;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Hash copy failed");
        }
        dst->md_initialized = true;
    } else if (src->spec.kind == HashAlgoKind::kBlake2b512) {
        dst->b2b = src->b2b;
    } else {
        dst->b2s = src->b2s;
    }
    JSValue obj = JS_NewObjectClass(ctx, g_hash_class_id);
    if (JS_IsException(obj)) {
        delete dst;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, dst);
    return obj;
}

// ---- Native HMAC Handle ----
struct NativeHmac {
    HashAlgoSpec spec;
    mbedtls_md_context_t md_ctx;
    bool md_initialized = false;
    // For BLAKE2 HMAC: store inner hash state and opad block.
    std::vector<uint8_t> opad;
    Blake2bState b2b{};
    Blake2sState b2s{};
    bool finalized = false;

    NativeHmac() { mbedtls_md_init(&md_ctx); }
    ~NativeHmac() {
        if (md_initialized)
            mbedtls_md_free(&md_ctx);
        if (!opad.empty())
            mbedtls_platform_zeroize(opad.data(), opad.size());
    }
};

void hmac_finalizer(JSRuntime*, JSValue val) {
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque(val, g_hmac_class_id));
    delete h;
}

JSValue js_hmac_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "hmacCreate requires algorithm and key");
    const char* raw = JS_ToCString(ctx, argv[0]);
    if (!raw)
        return JS_EXCEPTION;
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw));
    JS_FreeCString(ctx, raw);
    if (spec.kind == HashAlgoKind::kInvalid) {
        return throw_coded(ctx, "ERR_CRYPTO_HASH_UNKNOWN", "Digest method not supported");
    }
    const uint8_t* key = nullptr;
    size_t key_len = 0;
    if (!read_bytes_view(ctx, argv[1], &key, &key_len)) {
        return JS_ThrowTypeError(ctx, "hmac key must be a byte view");
    }
    auto* h = new (std::nothrow) NativeHmac();
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    h->spec = spec;
    static const uint8_t kEmpty = 0;
    const uint8_t* kp = key_len > 0 && key ? key : &kEmpty;
    if (spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* info = mbedtls_md_info_from_type(spec.md_type);
        if (!info || mbedtls_md_setup(&h->md_ctx, info, 1) != 0 ||
            mbedtls_md_hmac_starts(&h->md_ctx, kp, key_len) != 0) {
            delete h;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to initialize HMAC");
        }
        h->md_initialized = true;
    } else {
        std::vector<uint8_t> kblock(spec.block_len, 0);
        if (key_len > spec.block_len) {
            compute_oneshot_hash(spec, kp, key_len, kblock.data());
        } else if (key_len > 0) {
            std::memcpy(kblock.data(), kp, key_len);
        }
        std::vector<uint8_t> ipad(spec.block_len);
        h->opad.resize(spec.block_len);
        for (size_t i = 0; i < spec.block_len; ++i) {
            ipad[i] = static_cast<uint8_t>(kblock[i] ^ 0x36u);
            h->opad[i] = static_cast<uint8_t>(kblock[i] ^ 0x5cu);
        }
        if (spec.kind == HashAlgoKind::kBlake2b512) {
            blake2b_init(&h->b2b, 64);
            blake2b_update(&h->b2b, ipad.data(), ipad.size());
        } else {
            blake2s_init(&h->b2s, 32);
            blake2s_update(&h->b2s, ipad.data(), ipad.size());
        }
        mbedtls_platform_zeroize(kblock.data(), kblock.size());
        mbedtls_platform_zeroize(ipad.data(), ipad.size());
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
        return JS_ThrowTypeError(ctx, "hmacUpdate requires handle and data");
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque2(ctx, argv[0], g_hmac_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_error_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &len)) {
        return JS_ThrowTypeError(ctx, "hmac data must be a byte view");
    }
    if (len > 0 && data) {
        if (h->spec.kind == HashAlgoKind::kMbedMd) {
            if (mbedtls_md_hmac_update(&h->md_ctx, data, len) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HMAC update failed");
            }
        } else if (h->spec.kind == HashAlgoKind::kBlake2b512) {
            blake2b_update(&h->b2b, data, len);
        } else {
            blake2s_update(&h->b2s, data, len);
        }
    }
    return JS_UNDEFINED;
}

JSValue js_hmac_digest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "hmacDigest requires handle");
    auto* h = static_cast<NativeHmac*>(JS_GetOpaque2(ctx, argv[0], g_hmac_class_id));
    if (!h)
        return JS_EXCEPTION;
    if (h->finalized) {
        return throw_error_coded(ctx, "ERR_CRYPTO_HASH_FINALIZED", "Digest already called");
    }
    h->finalized = true;
    uint8_t out[64];
    if (h->spec.kind == HashAlgoKind::kMbedMd) {
        if (mbedtls_md_hmac_finish(&h->md_ctx, out) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HMAC digest failed");
        }
    } else if (h->spec.kind == HashAlgoKind::kBlake2b512) {
        uint8_t inner[64];
        blake2b_final(&h->b2b, inner);
        Blake2bState ost;
        blake2b_init(&ost, 64);
        blake2b_update(&ost, h->opad.data(), h->opad.size());
        blake2b_update(&ost, inner, 64);
        blake2b_final(&ost, out);
    } else {
        uint8_t inner[32];
        blake2s_final(&h->b2s, inner);
        Blake2sState ost;
        blake2s_init(&ost, 32);
        blake2s_update(&ost, h->opad.data(), h->opad.size());
        blake2s_update(&ost, inner, 32);
        blake2s_final(&ost, out);
    }
    return make_ab(ctx, out, h->spec.digest_len);
}

// ---- Symmetric Ciphers (AES-CBC/CTR/ECB, AES-GCM, ChaCha20-Poly1305) ----
enum class CipherKind {
    kInvalid = 0,
    kMbedBlockOrStream,
    kAesGcm,
    kChaChaPoly,
};

struct CipherSpec {
    CipherKind kind;
    mbedtls_cipher_type_t mbed_type;
    size_t key_len;
    size_t iv_len; // For AES-GCM: 0 means variable >= 1
    bool is_ecb;
    bool is_cbc;
    CipherSpec()
        : kind(CipherKind::kInvalid), mbed_type(MBEDTLS_CIPHER_NONE), key_len(0), iv_len(0),
          is_ecb(false), is_cbc(false) {}
    CipherSpec(CipherKind k, mbedtls_cipher_type_t m, size_t kl, size_t il, bool ecb, bool cbc)
        : kind(k), mbed_type(m), key_len(kl), iv_len(il), is_ecb(ecb), is_cbc(cbc) {}
};

CipherSpec lookup_cipher_spec(const std::string& name) {
    if (name == "aes-128-cbc")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_128_CBC, 16, 16, false, true};
    if (name == "aes-192-cbc")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_192_CBC, 24, 16, false, true};
    if (name == "aes-256-cbc")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_256_CBC, 32, 16, false, true};
    if (name == "aes-128-ctr")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_128_CTR, 16, 16, false, false};
    if (name == "aes-192-ctr")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_192_CTR, 24, 16, false, false};
    if (name == "aes-256-ctr")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_256_CTR, 32, 16, false, false};
    if (name == "aes-128-ecb")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_128_ECB, 16, 0, true, false};
    if (name == "aes-192-ecb")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_192_ECB, 24, 0, true, false};
    if (name == "aes-256-ecb")
        return {CipherKind::kMbedBlockOrStream, MBEDTLS_CIPHER_AES_256_ECB, 32, 0, true, false};
    if (name == "aes-128-gcm")
        return {CipherKind::kAesGcm, MBEDTLS_CIPHER_NONE, 16, 0, false, false};
    if (name == "aes-192-gcm")
        return {CipherKind::kAesGcm, MBEDTLS_CIPHER_NONE, 24, 0, false, false};
    if (name == "aes-256-gcm")
        return {CipherKind::kAesGcm, MBEDTLS_CIPHER_NONE, 32, 0, false, false};
    if (name == "chacha20-poly1305")
        return {CipherKind::kChaChaPoly, MBEDTLS_CIPHER_NONE, 32, 12, false, false};
    return {};
}

bool is_valid_gcm_tag_length(uint32_t len) {
    return len == 4 || len == 8 || (len >= 12 && len <= 16);
}

struct NativeCipher {
    CipherSpec spec;
    bool encrypt = true;
    bool finalized = false;
    bool data_started = false;
    bool auto_padding = true;
    uint32_t auth_tag_len = 16;
    bool auth_tag_len_explicit = false;
    bool has_auth_tag = false;
    uint8_t auth_tag[16]{};
    // ECB padding buffer (mbedtls ECB operates 16 bytes at a time)
    std::vector<uint8_t> ecb_buf;
    mbedtls_cipher_context_t cipher_ctx;
    bool cipher_init = false;
    mbedtls_gcm_context gcm_ctx;
    bool gcm_init = false;
    mbedtls_chachapoly_context chacha_ctx;
    bool chacha_init = false;

    NativeCipher() {
        mbedtls_cipher_init(&cipher_ctx);
        mbedtls_gcm_init(&gcm_ctx);
        mbedtls_chachapoly_init(&chacha_ctx);
    }
    ~NativeCipher() {
        if (cipher_init)
            mbedtls_cipher_free(&cipher_ctx);
        if (gcm_init)
            mbedtls_gcm_free(&gcm_ctx);
        if (chacha_init)
            mbedtls_chachapoly_free(&chacha_ctx);
        mbedtls_platform_zeroize(auth_tag, sizeof(auth_tag));
        if (!ecb_buf.empty())
            mbedtls_platform_zeroize(ecb_buf.data(), ecb_buf.size());
    }
};

void cipher_finalizer(JSRuntime*, JSValue val) {
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque(val, g_cipher_class_id));
    delete c;
}

JSValue js_cipher_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "cipherCreate requires algorithm, key, iv, encrypt");
    const char* raw = JS_ToCString(ctx, argv[0]);
    if (!raw)
        return JS_EXCEPTION;
    const CipherSpec spec = lookup_cipher_spec(normalize_algo_name(raw));
    JS_FreeCString(ctx, raw);
    if (spec.kind == CipherKind::kInvalid) {
        return throw_coded(ctx, "ERR_CRYPTO_UNKNOWN_CIPHER", "Unknown cipher");
    }
    const uint8_t* key = nullptr;
    size_t key_len = 0;
    const uint8_t* iv = nullptr;
    size_t iv_len = 0;
    if (!read_bytes_view(ctx, argv[1], &key, &key_len) ||
        !read_bytes_view(ctx, argv[2], &iv, &iv_len)) {
        return JS_ThrowTypeError(ctx, "cipher key and iv must be byte views");
    }
    if (key_len != spec.key_len) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_KEYLEN", "Invalid key length", true);
    }
    const bool encrypt = JS_ToBool(ctx, argv[3]) != 0;
    uint32_t requested_tag_len = 0;
    bool tag_len_explicit = false;
    if (argc >= 5 && !JS_IsUndefined(argv[4])) {
        int32_t tl = 0;
        if (JS_ToInt32(ctx, &tl, argv[4]) < 0)
            return JS_EXCEPTION;
        if (tl < 0) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                               "Invalid authentication tag length", true);
        }
        if (tl > 0) {
            requested_tag_len = static_cast<uint32_t>(tl);
            tag_len_explicit = true;
        }
    }

    auto* c = new (std::nothrow) NativeCipher();
    if (!c)
        return JS_ThrowOutOfMemory(ctx);
    c->spec = spec;
    c->encrypt = encrypt;

    if (spec.kind == CipherKind::kAesGcm) {
        if (iv_len == 0) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector", true);
        }
        if (tag_len_explicit) {
            if (!is_valid_gcm_tag_length(requested_tag_len)) {
                delete c;
                return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                                   "Invalid authentication tag length", true);
            }
            c->auth_tag_len = requested_tag_len;
            c->auth_tag_len_explicit = true;
        } else {
            c->auth_tag_len = 16;
            c->auth_tag_len_explicit = false;
        }
        if (mbedtls_gcm_setkey(&c->gcm_ctx, MBEDTLS_CIPHER_ID_AES, key,
                               static_cast<unsigned int>(key_len * 8)) != 0 ||
            mbedtls_gcm_starts(&c->gcm_ctx, encrypt ? MBEDTLS_GCM_ENCRYPT : MBEDTLS_GCM_DECRYPT, iv,
                               iv_len) != 0) {
            delete c;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to initialize AES-GCM");
        }
        c->gcm_init = true;
    } else if (spec.kind == CipherKind::kChaChaPoly) {
        if (iv_len != 12) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV",
                               "ChaCha20-Poly1305 requires a 12-byte IV", true);
        }
        if (tag_len_explicit && requested_tag_len != 16) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                               "ChaCha20-Poly1305 requires a 16-byte authentication tag", true);
        }
        c->auth_tag_len = 16;
        c->auth_tag_len_explicit = true;
        if (mbedtls_chachapoly_setkey(&c->chacha_ctx, key) != 0 ||
            mbedtls_chachapoly_starts(&c->chacha_ctx, iv,
                                      encrypt ? MBEDTLS_CHACHAPOLY_ENCRYPT
                                              : MBEDTLS_CHACHAPOLY_DECRYPT) != 0) {
            delete c;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to initialize ChaCha20-Poly1305");
        }
        c->chacha_init = true;
    } else {
        if (spec.is_ecb) {
            if (iv_len != 0) {
                delete c;
                return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "ECB mode does not accept an IV",
                                   true);
            }
        } else if (iv_len != spec.iv_len) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector", true);
        }
        const mbedtls_cipher_info_t* info = mbedtls_cipher_info_from_type(spec.mbed_type);
        if (!info || mbedtls_cipher_setup(&c->cipher_ctx, info) != 0 ||
            mbedtls_cipher_setkey(&c->cipher_ctx, key, static_cast<int>(key_len * 8),
                                  encrypt ? MBEDTLS_ENCRYPT : MBEDTLS_DECRYPT) != 0) {
            delete c;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to initialize cipher");
        }
        c->cipher_init = true;
        if (spec.is_cbc) {
            (void)mbedtls_cipher_set_padding_mode(&c->cipher_ctx, MBEDTLS_PADDING_PKCS7);
        }
        if (!spec.is_ecb && mbedtls_cipher_set_iv(&c->cipher_ctx, iv, iv_len) != 0) {
            delete c;
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector", true);
        }
        if (mbedtls_cipher_reset(&c->cipher_ctx) != 0) {
            delete c;
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Cipher reset failed");
        }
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
        return JS_ThrowTypeError(ctx, "setAAD requires handle and buffer");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->spec.kind != CipherKind::kAesGcm && c->spec.kind != CipherKind::kChaChaPoly) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "AAD is only valid for AEAD ciphers");
    }
    if (c->finalized || c->data_started) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cannot set AAD after update/final");
    }
    const uint8_t* aad = nullptr;
    size_t aad_len = 0;
    if (!read_bytes_view(ctx, argv[1], &aad, &aad_len)) {
        return JS_ThrowTypeError(ctx, "AAD must be a byte view");
    }
    if (aad_len > 0 && aad) {
        int rc = 0;
        if (c->spec.kind == CipherKind::kAesGcm) {
            rc = mbedtls_gcm_update_ad(&c->gcm_ctx, aad, aad_len);
        } else {
            rc = mbedtls_chachapoly_update_aad(&c->chacha_ctx, aad, aad_len);
        }
        if (rc != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to set AAD");
        }
    }
    return JS_UNDEFINED;
}

JSValue js_cipher_set_auth_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "setAuthTag requires handle and buffer");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if ((c->spec.kind != CipherKind::kAesGcm && c->spec.kind != CipherKind::kChaChaPoly) ||
        c->encrypt || c->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE",
                           "setAuthTag is only valid on an active AEAD decipher");
    }
    const uint8_t* tag = nullptr;
    size_t tag_len = 0;
    if (!read_bytes_view(ctx, argv[1], &tag, &tag_len)) {
        return JS_ThrowTypeError(ctx, "auth tag must be a byte view");
    }
    // NC-P1-1.1: Strict NIST SP 800-38D / RFC 8439 auth tag length enforcement!
    // Defeats 1-byte AES-GCM tag truncation forgery.
    if (c->spec.kind == CipherKind::kChaChaPoly) {
        if (tag_len != 16) {
            return throw_coded(
                ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                "Invalid authentication tag length (ChaCha20-Poly1305 requires 16 bytes)", true);
        }
    } else {
        // AES-GCM
        if (c->auth_tag_len_explicit) {
            if (tag_len != c->auth_tag_len) {
                return throw_coded(ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                                   "Invalid authentication tag length", true);
            }
        } else {
            if (!is_valid_gcm_tag_length(static_cast<uint32_t>(tag_len))) {
                return throw_coded(
                    ctx, "ERR_CRYPTO_INVALID_AUTH_TAG",
                    "Invalid authentication tag length (AES-GCM requires 4, 8, or 12..16 bytes)",
                    true);
            }
            c->auth_tag_len = static_cast<uint32_t>(tag_len);
        }
    }
    std::memcpy(c->auth_tag, tag, tag_len);
    c->has_auth_tag = true;
    return JS_UNDEFINED;
}

JSValue js_cipher_set_auto_padding(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "setAutoPadding requires handle and flag");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");
    }
    c->auto_padding = JS_ToBool(ctx, argv[1]) != 0;
    if (c->spec.kind == CipherKind::kMbedBlockOrStream && c->spec.is_cbc) {
        (void)mbedtls_cipher_set_padding_mode(
            &c->cipher_ctx, c->auto_padding ? MBEDTLS_PADDING_PKCS7 : MBEDTLS_PADDING_NONE);
    }
    return JS_UNDEFINED;
}

JSValue js_cipher_update(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "cipherUpdate requires handle and data");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");
    }
    const uint8_t* in = nullptr;
    size_t in_len = 0;
    if (!read_bytes_view(ctx, argv[1], &in, &in_len)) {
        return JS_ThrowTypeError(ctx, "cipher data must be a byte view");
    }
    if (in_len == 0)
        return make_ab(ctx, nullptr, 0);
    c->data_started = true;

    if (c->spec.kind == CipherKind::kAesGcm) {
        std::vector<uint8_t> out(in_len + 16);
        size_t out_len = 0;
        if (mbedtls_gcm_update(&c->gcm_ctx, in, in_len, out.data(), out.size(), &out_len) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "AES-GCM update failed");
        }
        return make_ab(ctx, out.data(), out_len);
    }
    if (c->spec.kind == CipherKind::kChaChaPoly) {
        std::vector<uint8_t> out(in_len);
        if (mbedtls_chachapoly_update(&c->chacha_ctx, in_len, in, out.data()) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "ChaCha20-Poly1305 update failed");
        }
        return make_ab(ctx, out.data(), out.size());
    }
    if (c->spec.is_ecb) {
        // Buffer ECB blocks so multi-block update + PKCS#7 padding match Node.js
        c->ecb_buf.insert(c->ecb_buf.end(), in, in + in_len);
        size_t ready = (c->ecb_buf.size() / 16u) * 16u;
        if (!c->encrypt && c->auto_padding && ready > 0 && ready == c->ecb_buf.size()) {
            // Keep final block for PKCS#7 unpadding in final()
            ready -= 16u;
        }
        if (ready == 0)
            return make_ab(ctx, nullptr, 0);
        std::vector<uint8_t> out(ready);
        for (size_t off = 0; off < ready; off += 16u) {
            size_t olen = 0;
            if (mbedtls_cipher_update(&c->cipher_ctx, c->ecb_buf.data() + off, 16u,
                                      out.data() + off, &olen) != 0 ||
                olen != 16u) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "ECB update failed");
            }
        }
        c->ecb_buf.erase(c->ecb_buf.begin(), c->ecb_buf.begin() + static_cast<ptrdiff_t>(ready));
        return make_ab(ctx, out.data(), out.size());
    }
    std::vector<uint8_t> out(in_len + 32);
    size_t out_len = 0;
    if (mbedtls_cipher_update(&c->cipher_ctx, in, in_len, out.data(), &out_len) != 0) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Cipher update failed");
    }
    return make_ab(ctx, out.data(), out_len);
}

JSValue js_cipher_final(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "cipherFinal requires handle");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if (c->finalized) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");
    }
    c->finalized = true;

    if (c->spec.kind == CipherKind::kAesGcm) {
        uint8_t tail[32];
        size_t tail_len = 0;
        uint8_t computed_tag[16];
        if (!c->encrypt && !c->has_auth_tag) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Unsupported state or unable to authenticate data");
        }
        if (mbedtls_gcm_finish(&c->gcm_ctx, tail, sizeof(tail), &tail_len, computed_tag,
                               c->auth_tag_len) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Unsupported state or unable to authenticate data");
        }
        if (c->encrypt) {
            std::memcpy(c->auth_tag, computed_tag, c->auth_tag_len);
            c->has_auth_tag = true;
        } else {
            if (ct_memcmp_const_time(computed_tag, c->auth_tag, c->auth_tag_len) != 0) {
                mbedtls_platform_zeroize(tail, sizeof(tail));
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Unsupported state or unable to authenticate data");
            }
        }
        return make_ab(ctx, tail, tail_len);
    }

    if (c->spec.kind == CipherKind::kChaChaPoly) {
        uint8_t computed_tag[16];
        if (!c->encrypt && !c->has_auth_tag) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Unsupported state or unable to authenticate data");
        }
        if (mbedtls_chachapoly_finish(&c->chacha_ctx, computed_tag) != 0) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Unsupported state or unable to authenticate data");
        }
        if (c->encrypt) {
            std::memcpy(c->auth_tag, computed_tag, 16);
            c->has_auth_tag = true;
        } else {
            if (ct_memcmp_const_time(computed_tag, c->auth_tag, 16) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Unsupported state or unable to authenticate data");
            }
        }
        return make_ab(ctx, nullptr, 0);
    }

    if (c->spec.is_ecb) {
        if (c->encrypt) {
            if (c->auto_padding) {
                const uint8_t pad = static_cast<uint8_t>(16u - (c->ecb_buf.size() % 16u));
                c->ecb_buf.insert(c->ecb_buf.end(), pad, pad);
            } else if ((c->ecb_buf.size() % 16u) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Wrong final block length");
            }
            if (c->ecb_buf.empty())
                return make_ab(ctx, nullptr, 0);
            std::vector<uint8_t> out(c->ecb_buf.size());
            for (size_t off = 0; off < c->ecb_buf.size(); off += 16u) {
                size_t olen = 0;
                if (mbedtls_cipher_update(&c->cipher_ctx, c->ecb_buf.data() + off, 16u,
                                          out.data() + off, &olen) != 0 ||
                    olen != 16u) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                             "ECB final failed");
                }
            }
            c->ecb_buf.clear();
            return make_ab(ctx, out.data(), out.size());
        } else {
            if ((c->ecb_buf.size() % 16u) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Wrong final block length");
            }
            if (c->ecb_buf.empty()) {
                if (c->auto_padding) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Bad decrypt");
                }
                return make_ab(ctx, nullptr, 0);
            }
            std::vector<uint8_t> out(c->ecb_buf.size());
            for (size_t off = 0; off < c->ecb_buf.size(); off += 16u) {
                size_t olen = 0;
                if (mbedtls_cipher_update(&c->cipher_ctx, c->ecb_buf.data() + off, 16u,
                                          out.data() + off, &olen) != 0 ||
                    olen != 16u) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                             "ECB final failed");
                }
            }
            c->ecb_buf.clear();
            if (c->auto_padding) {
                const uint8_t pad = out.back();
                if (pad == 0 || pad > 16u || pad > out.size()) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Bad decrypt");
                }
                uint8_t bad = 0;
                for (size_t i = 0; i < pad; ++i) {
                    bad |= static_cast<uint8_t>(out[out.size() - 1 - i] ^ pad);
                }
                if (bad != 0) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Bad decrypt");
                }
                out.resize(out.size() - pad);
            }
            return make_ab(ctx, out.data(), out.size());
        }
    }

    uint8_t out[64];
    size_t out_len = 0;
    if (mbedtls_cipher_finish(&c->cipher_ctx, out, &out_len) != 0) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                 "Unsupported state or unable to authenticate data");
    }
    return make_ab(ctx, out, out_len);
}

JSValue js_cipher_get_auth_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "getAuthTag requires handle");
    auto* c = static_cast<NativeCipher*>(JS_GetOpaque2(ctx, argv[0], g_cipher_class_id));
    if (!c)
        return JS_EXCEPTION;
    if ((c->spec.kind != CipherKind::kAesGcm && c->spec.kind != CipherKind::kChaChaPoly) ||
        !c->encrypt || !c->finalized || !c->has_auth_tag) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_STATE",
                           "Unable to get auth tag before final()");
    }
    return make_ab(ctx, c->auth_tag, c->auth_tag_len);
}

// ---- Base64URL helpers for JWK ----
std::string b64url_encode(const uint8_t* data, size_t len) {
    if (len == 0)
        return {};
    size_t olen = 0;
    (void)mbedtls_base64_encode(nullptr, 0, &olen, data, len);
    std::string b64(olen, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&b64[0]), b64.size(), &olen, data,
                              len) != 0) {
        return {};
    }
    b64.resize(olen);
    while (!b64.empty() && b64.back() == '=')
        b64.pop_back();
    for (char& ch : b64) {
        if (ch == '+')
            ch = '-';
        else if (ch == '/')
            ch = '_';
    }
    return b64;
}

bool b64url_decode(const std::string& in, std::vector<uint8_t>* out) {
    std::string b64 = in;
    for (char& ch : b64) {
        if (ch == '-')
            ch = '+';
        else if (ch == '_')
            ch = '/';
    }
    while ((b64.size() & 3u) != 0)
        b64.push_back('=');
    size_t olen = 0;
    const int rc1 = mbedtls_base64_decode(
        nullptr, 0, &olen, reinterpret_cast<const unsigned char*>(b64.data()), b64.size());
    if (rc1 != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL && rc1 != 0)
        return false;
    out->assign(olen, 0);
    if (olen == 0)
        return true;
    if (mbedtls_base64_decode(out->data(), out->size(), &olen,
                              reinterpret_cast<const unsigned char*>(b64.data()),
                              b64.size()) != 0) {
        return false;
    }
    out->resize(olen);
    return true;
}

// ---- Ed25519 DER / PEM helpers (RFC 8410) ----
static constexpr uint8_t kEd25519SpkiPrefix[12] = {0x30, 0x2a, 0x30, 0x05, 0x06, 0x03,
                                                   0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
static constexpr uint8_t kEd25519Pkcs8Prefix[16] = {0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                                    0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};

bool decode_pem_block(const uint8_t* data, size_t len, const char* begin_marker,
                      const char* end_marker, std::vector<uint8_t>* der_out) {
    const std::string s(reinterpret_cast<const char*>(data), len);
    const size_t bpos = s.find(begin_marker);
    if (bpos == std::string::npos)
        return false;
    const size_t start = bpos + std::strlen(begin_marker);
    const size_t epos = s.find(end_marker, start);
    if (epos == std::string::npos)
        return false;
    std::string b64;
    b64.reserve(epos - start);
    for (size_t i = start; i < epos; ++i) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        if (!std::isspace(ch))
            b64.push_back(static_cast<char>(ch));
    }
    size_t olen = 0;
    const int rc1 = mbedtls_base64_decode(
        nullptr, 0, &olen, reinterpret_cast<const unsigned char*>(b64.data()), b64.size());
    if (rc1 != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL && rc1 != 0)
        return false;
    der_out->assign(olen, 0);
    if (olen == 0)
        return false;
    if (mbedtls_base64_decode(der_out->data(), der_out->size(), &olen,
                              reinterpret_cast<const unsigned char*>(b64.data()),
                              b64.size()) != 0) {
        return false;
    }
    der_out->resize(olen);
    return true;
}

std::string encode_pem_block(const uint8_t* der, size_t len, const char* label) {
    size_t olen = 0;
    (void)mbedtls_base64_encode(nullptr, 0, &olen, der, len);
    std::string b64(olen, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&b64[0]), b64.size(), &olen, der,
                              len) != 0) {
        return {};
    }
    b64.resize(olen);
    std::string pem = "-----BEGIN ";
    pem += label;
    pem += "-----\n";
    for (size_t i = 0; i < b64.size(); i += 64) {
        pem.append(b64, i, std::min<size_t>(64, b64.size() - i));
        pem.push_back('\n');
    }
    pem += "-----END ";
    pem += label;
    pem += "-----\n";
    return pem;
}

bool parse_ed25519_spki_der(const uint8_t* der, size_t len, uint8_t pk_out[32]) {
    if (len == 44 && std::memcmp(der, kEd25519SpkiPrefix, 12) == 0) {
        std::memcpy(pk_out, der + 12, 32);
        return true;
    }
    return false;
}

bool parse_ed25519_pkcs8_der(const uint8_t* der, size_t len, uint8_t seed_out[32]) {
    // Fast path: standard v1 RFC 8410 PKCS#8 (48 bytes)
    if (len == 48 && std::memcmp(der, kEd25519Pkcs8Prefix, 16) == 0) {
        std::memcpy(seed_out, der + 16, 32);
        return true;
    }
    // General ASN.1 parse for v1/v2 PKCS#8 with OID 1.3.101.112 (RA-P2-2 strict DER)
    unsigned char* p = const_cast<unsigned char*>(der);
    const unsigned char* end = der + len;
    size_t seq_len = 0;
    if (mbedtls_asn1_get_tag(&p, end, &seq_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) !=
            0 ||
        p + seq_len != end) {
        return false;
    }
    int version = 0;
    if (mbedtls_asn1_get_int(&p, end, &version) != 0 || (version != 0 && version != 1))
        return false;
    size_t alg_len = 0;
    if (mbedtls_asn1_get_tag(&p, end, &alg_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) !=
        0) {
        return false;
    }
    unsigned char* alg_end = p + alg_len;
    size_t oid_len = 0;
    if (mbedtls_asn1_get_tag(&p, alg_end, &oid_len, MBEDTLS_ASN1_OID) != 0)
        return false;
    static constexpr uint8_t kOidEd25519[3] = {0x2b, 0x65, 0x70};
    // RFC 8410 §3: AlgorithmIdentifier.parameters MUST be absent for Ed25519.
    if (oid_len != 3 || std::memcmp(p, kOidEd25519, 3) != 0 || p + oid_len != alg_end)
        return false;
    p = alg_end;
    size_t oct_len = 0;
    if (mbedtls_asn1_get_tag(&p, end, &oct_len, MBEDTLS_ASN1_OCTET_STRING) != 0)
        return false;
    unsigned char* inner = p;
    const unsigned char* inner_end = p + oct_len;
    size_t seed_len = 0;
    if (mbedtls_asn1_get_tag(&inner, inner_end, &seed_len, MBEDTLS_ASN1_OCTET_STRING) != 0 ||
        seed_len != 32 || inner + seed_len != inner_end) {
        return false;
    }
    p = const_cast<unsigned char*>(inner_end);
    if (p != end) {
        if (version == 0) {
            // Optional [0] attributes only.
            size_t attr_len = 0;
            if (mbedtls_asn1_get_tag(&p, end, &attr_len,
                                     MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED |
                                         0) != 0 ||
                p + attr_len != end) {
                return false;
            }
        } else {
            // v2 allows optional [0] attributes and optional [1] publicKey BIT STRING.
            if (p < end && *p == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0)) {
                size_t attr_len = 0;
                if (mbedtls_asn1_get_tag(&p, end, &attr_len,
                                         MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED |
                                             0) != 0) {
                    return false;
                }
                p += attr_len;
            }
            if (p < end && *p == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | 1)) {
                size_t pub_len = 0;
                if (mbedtls_asn1_get_tag(&p, end, &pub_len, MBEDTLS_ASN1_CONTEXT_SPECIFIC | 1) !=
                        0 ||
                    pub_len != 33 || p[0] != 0) {
                    return false;
                }
                p += pub_len;
            }
            if (p != end)
                return false;
        }
    }
    std::memcpy(seed_out, inner, 32);
    return true;
}

// ---- KeyObject (NC-P1-1.2 & NC-P1-1.5 hardened) ----
enum class KeyKind { kSecret, kPublic, kPrivate };
enum class KeyFamily { kSecretBytes, kMbedPk, kEd25519 };

struct NativeKeyObject {
    KeyKind kind = KeyKind::kSecret;
    KeyFamily family = KeyFamily::kSecretBytes;
    std::vector<uint8_t> secret;
    mbedtls_pk_context pk;
    bool pk_init = false;
    // Ed25519 storage: kPublic ONLY stores ed_pk (ed_has_sk is ALWAYS false for kPublic!).
    uint8_t ed_pk[32]{};
    uint8_t ed_sk[64]{};
    bool ed_has_sk = false;

    NativeKeyObject() { mbedtls_pk_init(&pk); }
    ~NativeKeyObject() {
        if (pk_init)
            mbedtls_pk_free(&pk);
        if (!secret.empty())
            mbedtls_platform_zeroize(secret.data(), secret.size());
        mbedtls_platform_zeroize(ed_sk, sizeof(ed_sk));
    }
};

void key_finalizer(JSRuntime*, JSValue val) {
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque(val, g_key_class_id));
    delete k;
}

bool clone_as_public_only(const NativeKeyObject& src, NativeKeyObject* dst) {
    if (src.kind == KeyKind::kSecret)
        return false;
    dst->kind = KeyKind::kPublic;
    dst->family = src.family;
    if (src.family == KeyFamily::kEd25519) {
        std::memcpy(dst->ed_pk, src.ed_pk, 32);
        dst->ed_has_sk = false;
        return true;
    }
    if (src.family == KeyFamily::kMbedPk && src.pk_init) {
        uint8_t der[4096];
        const int n = mbedtls_pk_write_pubkey_der(&src.pk, der, sizeof(der));
        if (n <= 0)
            return false;
        if (mbedtls_pk_parse_public_key(&dst->pk, der + sizeof(der) - n, static_cast<size_t>(n)) !=
            0) {
            return false;
        }
        dst->pk_init = true;
        return true;
    }
    return false;
}

bool get_jwk_str_field(JSContext* ctx, JSValueConst obj, const char* name, std::string* out) {
    static constexpr size_t kMaxJwkFieldBytes = 16u * 1024u;
    JSValue v = JS_GetPropertyStr(ctx, obj, name);
    if (JS_IsException(v))
        return false;
    if (!JS_IsString(v)) {
        JS_FreeValue(ctx, v);
        return false;
    }
    size_t slen = 0;
    const char* s = JS_ToCStringLen(ctx, &slen, v);
    JS_FreeValue(ctx, v);
    if (!s)
        return false;
    if (slen > kMaxJwkFieldBytes) {
        JS_FreeCString(ctx, s);
        return false;
    }
    out->assign(s, slen);
    JS_FreeCString(ctx, s);
    return true;
}

bool parse_jwk_key(JSContext* ctx, JSValueConst jwk_obj, bool want_private, NativeKeyObject* out,
                   std::string* err_msg) {
    std::string kty;
    if (!get_jwk_str_field(ctx, jwk_obj, "kty", &kty)) {
        *err_msg = "JWK missing kty";
        return false;
    }
    if (kty == "OKP") {
        std::string crv, x_str, d_str;
        if (!get_jwk_str_field(ctx, jwk_obj, "crv", &crv) || crv != "Ed25519") {
            *err_msg = "Unsupported OKP JWK curve";
            return false;
        }
        out->family = KeyFamily::kEd25519;
        if (want_private) {
            if (!get_jwk_str_field(ctx, jwk_obj, "d", &d_str)) {
                *err_msg = "Ed25519 private JWK missing d";
                return false;
            }
            std::vector<uint8_t> seed;
            if (!b64url_decode(d_str, &seed) || seed.size() != 32) {
                if (!seed.empty())
                    mbedtls_platform_zeroize(seed.data(), seed.size());
                *err_msg = "Invalid Ed25519 JWK d";
                return false;
            }
            ZeroizeGuard seed_guard(seed.data(), seed.size());
            out->kind = KeyKind::kPrivate;
            crypto_sign_ed25519_seed_keypair(out->ed_pk, out->ed_sk, seed.data());
            // RA-P2-2: Verify RFC 8037 "x" public coordinate matches derived public key.
            if (get_jwk_str_field(ctx, jwk_obj, "x", &x_str)) {
                std::vector<uint8_t> pk;
                if (!b64url_decode(x_str, &pk) || pk.size() != 32 ||
                    ct_memcmp_const_time(pk.data(), out->ed_pk, 32) != 0) {
                    mbedtls_platform_zeroize(out->ed_sk, sizeof(out->ed_sk));
                    *err_msg = "Ed25519 private JWK x does not match d";
                    return false;
                }
            }
            out->ed_has_sk = true;
            return true;
        }
        if (get_jwk_str_field(ctx, jwk_obj, "x", &x_str)) {
            std::vector<uint8_t> pk;
            if (!b64url_decode(x_str, &pk) || pk.size() != 32) {
                *err_msg = "Invalid Ed25519 JWK x";
                return false;
            }
            out->kind = KeyKind::kPublic;
            std::memcpy(out->ed_pk, pk.data(), 32);
            out->ed_has_sk = false;
            return true;
        }
        if (get_jwk_str_field(ctx, jwk_obj, "d", &d_str)) {
            std::vector<uint8_t> seed;
            if (!b64url_decode(d_str, &seed) || seed.size() != 32) {
                *err_msg = "Invalid Ed25519 JWK d";
                return false;
            }
            uint8_t tmp_sk[64];
            crypto_sign_ed25519_seed_keypair(out->ed_pk, tmp_sk, seed.data());
            mbedtls_platform_zeroize(tmp_sk, sizeof(tmp_sk));
            mbedtls_platform_zeroize(seed.data(), seed.size());
            out->kind = KeyKind::kPublic;
            out->ed_has_sk = false;
            return true;
        }
        *err_msg = "Ed25519 JWK missing x";
        return false;
    }

    if (kty == "EC") {
        std::string crv, x_str, y_str, d_str;
        if (!get_jwk_str_field(ctx, jwk_obj, "crv", &crv)) {
            *err_msg = "EC JWK missing crv";
            return false;
        }
        mbedtls_ecp_group_id grp_id = MBEDTLS_ECP_DP_NONE;
        size_t coord_len = 0;
        if (crv == "P-256") {
            grp_id = MBEDTLS_ECP_DP_SECP256R1;
            coord_len = 32;
        } else if (crv == "P-384") {
            grp_id = MBEDTLS_ECP_DP_SECP384R1;
            coord_len = 48;
        } else if (crv == "P-521") {
            grp_id = MBEDTLS_ECP_DP_SECP521R1;
            coord_len = 66;
        } else {
            *err_msg = "Unsupported EC JWK curve";
            return false;
        }
        if (!get_jwk_str_field(ctx, jwk_obj, "x", &x_str) ||
            !get_jwk_str_field(ctx, jwk_obj, "y", &y_str)) {
            *err_msg = "EC JWK missing x/y";
            return false;
        }
        std::vector<uint8_t> xb, yb;
        if (!b64url_decode(x_str, &xb) || !b64url_decode(y_str, &yb) || xb.size() != coord_len ||
            yb.size() != coord_len) {
            *err_msg = "Invalid EC JWK x/y";
            return false;
        }
        if (mbedtls_pk_setup(&out->pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) {
            *err_msg = "Failed to setup EC key";
            return false;
        }
        out->pk_init = true;
        out->family = KeyFamily::kMbedPk;
        mbedtls_ecp_keypair* ec = mbedtls_pk_ec(out->pk);
        if (mbedtls_ecp_group_load(&ec->MBEDTLS_PRIVATE(grp), grp_id) != 0) {
            *err_msg = "Failed to load EC group";
            return false;
        }
        std::vector<uint8_t> uncompressed(1 + 2 * coord_len);
        uncompressed[0] = 0x04;
        std::memcpy(uncompressed.data() + 1, xb.data(), coord_len);
        std::memcpy(uncompressed.data() + 1 + coord_len, yb.data(), coord_len);
        if (mbedtls_ecp_point_read_binary(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(Q),
                                          uncompressed.data(), uncompressed.size()) != 0 ||
            mbedtls_ecp_check_pubkey(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(Q)) != 0) {
            *err_msg = "Invalid EC public point";
            return false;
        }
        if (want_private) {
            if (!get_jwk_str_field(ctx, jwk_obj, "d", &d_str)) {
                *err_msg = "EC private JWK missing d";
                return false;
            }
            std::vector<uint8_t> db;
            const bool dec_ok = b64url_decode(d_str, &db);
            ZeroizeGuard db_guard(db.data(), db.size());
            if (!dec_ok || db.size() != coord_len ||
                mbedtls_mpi_read_binary(&ec->MBEDTLS_PRIVATE(d), db.data(), db.size()) != 0 ||
                mbedtls_ecp_check_privkey(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(d)) !=
                    0 ||
                mbedtls_ecp_check_pub_priv(ec, ec, mbedtls_os_rng, nullptr) != 0) {
                *err_msg = "Invalid EC private key";
                return false;
            }
            out->kind = KeyKind::kPrivate;
        } else {
            out->kind = KeyKind::kPublic;
        }
        return true;
    }

    if (kty == "RSA") {
        std::string n_str, e_str;
        if (!get_jwk_str_field(ctx, jwk_obj, "n", &n_str) ||
            !get_jwk_str_field(ctx, jwk_obj, "e", &e_str)) {
            *err_msg = "RSA JWK missing n/e";
            return false;
        }
        std::vector<uint8_t> nb, eb;
        if (!b64url_decode(n_str, &nb) || !b64url_decode(e_str, &eb) || nb.empty() || eb.empty()) {
            *err_msg = "Invalid RSA JWK n/e";
            return false;
        }
        if (mbedtls_pk_setup(&out->pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) {
            *err_msg = "Failed to setup RSA key";
            return false;
        }
        out->pk_init = true;
        out->family = KeyFamily::kMbedPk;
        mbedtls_rsa_context* rsa = mbedtls_pk_rsa(out->pk);
        if (want_private) {
            std::string d_str, p_str, q_str;
            if (!get_jwk_str_field(ctx, jwk_obj, "d", &d_str) ||
                !get_jwk_str_field(ctx, jwk_obj, "p", &p_str) ||
                !get_jwk_str_field(ctx, jwk_obj, "q", &q_str)) {
                *err_msg = "RSA private JWK missing d/p/q";
                return false;
            }
            std::vector<uint8_t> db, pb, qb;
            const bool dec_ok =
                b64url_decode(d_str, &db) && b64url_decode(p_str, &pb) && b64url_decode(q_str, &qb);
            ZeroizeGuard db_guard(db.data(), db.size());
            ZeroizeGuard pb_guard(pb.data(), pb.size());
            ZeroizeGuard qb_guard(qb.data(), qb.size());
            if (!dec_ok ||
                mbedtls_rsa_import_raw(rsa, nb.data(), nb.size(), pb.data(), pb.size(), qb.data(),
                                       qb.size(), db.data(), db.size(), eb.data(),
                                       eb.size()) != 0 ||
                mbedtls_rsa_complete(rsa) != 0 || mbedtls_rsa_check_privkey(rsa) != 0) {
                *err_msg = "Invalid RSA private JWK";
                return false;
            }
            out->kind = KeyKind::kPrivate;
        } else {
            if (mbedtls_rsa_import_raw(rsa, nb.data(), nb.size(), nullptr, 0, nullptr, 0, nullptr,
                                       0, eb.data(), eb.size()) != 0 ||
                mbedtls_rsa_complete(rsa) != 0 || mbedtls_rsa_check_pubkey(rsa) != 0) {
                *err_msg = "Invalid RSA public JWK";
                return false;
            }
            out->kind = KeyKind::kPublic;
        }
        return true;
    }

    *err_msg = "Unsupported JWK kty";
    return false;
}

bool parse_key_input_into(JSContext* ctx, JSValueConst key_input, bool want_private,
                          NativeKeyObject* out, std::string* err_msg) {
    // 1. Existing KeyObject handle
    JSValue handle = JS_GetPropertyStr(ctx, key_input, "handle");
    if (JS_IsException(handle)) {
        *err_msg = "Failed to read key handle";
        return false;
    }
    if (!JS_IsUndefined(handle)) {
        auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque(handle, g_key_class_id));
        JS_FreeValue(ctx, handle);
        if (!k) {
            *err_msg = "Invalid KeyObject handle";
            return false;
        }
        if (k->kind == KeyKind::kSecret) {
            *err_msg = "Secret key cannot be used as asymmetric key";
            return false;
        }
        // NC-P1-1.2: Strictly enforce KeyKind::kPrivate when private key is required!
        if (want_private) {
            if (k->kind != KeyKind::kPrivate) {
                *err_msg = "Public KeyObject cannot be used where a private key is required";
                return false;
            }
            out->kind = KeyKind::kPrivate;
            out->family = k->family;
            if (k->family == KeyFamily::kEd25519) {
                std::memcpy(out->ed_pk, k->ed_pk, 32);
                std::memcpy(out->ed_sk, k->ed_sk, 64);
                out->ed_has_sk = true;
                return true;
            }
            uint8_t der[4096];
            const int n = mbedtls_pk_write_key_der(&k->pk, der, sizeof(der));
            if (n <= 0) {
                *err_msg = "Failed to clone private key";
                return false;
            }
            const int rc =
                mbedtls_pk_parse_key(&out->pk, der + sizeof(der) - n, static_cast<size_t>(n),
                                     nullptr, 0, mbedtls_os_rng, nullptr);
            mbedtls_platform_zeroize(der, sizeof(der));
            if (rc != 0) {
                *err_msg = "Failed to clone private key";
                return false;
            }
            out->pk_init = true;
            return true;
        }
        // Public key requested: ALWAYS strip private material (NC-P1-1.2)!
        if (!clone_as_public_only(*k, out)) {
            *err_msg = "Failed to derive public key";
            return false;
        }
        return true;
    }
    JS_FreeValue(ctx, handle);

    // 2. Check format (pem / der / jwk)
    std::string fmt = "pem";
    JSValue fmt_val = JS_GetPropertyStr(ctx, key_input, "format");
    if (JS_IsException(fmt_val)) {
        *err_msg = "Invalid key format";
        return false;
    }
    if (JS_IsString(fmt_val)) {
        const char* fs = JS_ToCString(ctx, fmt_val);
        if (fs) {
            fmt = fs;
            JS_FreeCString(ctx, fs);
        }
    }
    JS_FreeValue(ctx, fmt_val);

    if (fmt == "jwk") {
        JSValue jwk_val = JS_GetPropertyStr(ctx, key_input, "jwkObj");
        if (JS_IsException(jwk_val)) {
            *err_msg = "Invalid JWK object";
            return false;
        }
        if (!JS_IsObject(jwk_val)) {
            JS_FreeValue(ctx, jwk_val);
            *err_msg = "Missing JWK object";
            return false;
        }
        const bool ok = parse_jwk_key(ctx, jwk_val, want_private, out, err_msg);
        JS_FreeValue(ctx, jwk_val);
        return ok;
    }

    JSValue bytes_val = JS_GetPropertyStr(ctx, key_input, "key");
    if (JS_IsException(bytes_val)) {
        *err_msg = "Invalid key bytes";
        return false;
    }
    const uint8_t* raw_bytes = nullptr;
    size_t raw_len = 0;
    if (!read_bytes_view(ctx, bytes_val, &raw_bytes, &raw_len) || raw_len == 0 ||
        raw_len > 64u * 1024u) {
        JS_FreeValue(ctx, bytes_val);
        *err_msg = "Invalid key bytes";
        return false;
    }
    std::vector<uint8_t> key_buf(raw_bytes, raw_bytes + raw_len);
    JS_FreeValue(ctx, bytes_val);

    std::vector<uint8_t> pass_buf;
    JSValue pass_val = JS_GetPropertyStr(ctx, key_input, "passphrase");
    if (!JS_IsException(pass_val) && !JS_IsUndefined(pass_val)) {
        const uint8_t* pp = nullptr;
        size_t pl = 0;
        if (read_bytes_view(ctx, pass_val, &pp, &pl) && pp && pl > 0) {
            pass_buf.assign(pp, pp + pl);
        }
    }
    JS_FreeValue(ctx, pass_val);

    const bool is_der = (fmt == "der");

    // 3. Try Ed25519 (PEM or DER) first since mbedtls_pk does not implement Ed25519
    std::vector<uint8_t> ed_der;
    bool has_ed_der = false;
    if (is_der) {
        ed_der = key_buf;
        has_ed_der = true;
    } else {
        if (decode_pem_block(key_buf.data(), key_buf.size(), "-----BEGIN PRIVATE KEY-----",
                             "-----END PRIVATE KEY-----", &ed_der) ||
            decode_pem_block(key_buf.data(), key_buf.size(), "-----BEGIN PUBLIC KEY-----",
                             "-----END PUBLIC KEY-----", &ed_der)) {
            has_ed_der = true;
        }
    }
    if (has_ed_der) {
        uint8_t seed[32];
        if (parse_ed25519_pkcs8_der(ed_der.data(), ed_der.size(), seed)) {
            out->family = KeyFamily::kEd25519;
            if (want_private) {
                out->kind = KeyKind::kPrivate;
                crypto_sign_ed25519_seed_keypair(out->ed_pk, out->ed_sk, seed);
                out->ed_has_sk = true;
            } else {
                uint8_t tmp_sk[64];
                crypto_sign_ed25519_seed_keypair(out->ed_pk, tmp_sk, seed);
                mbedtls_platform_zeroize(tmp_sk, sizeof(tmp_sk));
                out->kind = KeyKind::kPublic;
                out->ed_has_sk = false;
            }
            mbedtls_platform_zeroize(seed, sizeof(seed));
            return true;
        }
        uint8_t pk[32];
        if (!want_private && parse_ed25519_spki_der(ed_der.data(), ed_der.size(), pk)) {
            out->family = KeyFamily::kEd25519;
            out->kind = KeyKind::kPublic;
            std::memcpy(out->ed_pk, pk, 32);
            out->ed_has_sk = false;
            return true;
        }
    }

    // 4. Parse RSA / ECDSA via mbedtls_pk (mbedtls requires NUL-terminated PEM)
    if (!is_der) {
        key_buf.push_back(0);
    }
    const unsigned char* pwd = pass_buf.empty() ? nullptr : pass_buf.data();
    const size_t pwd_len = pass_buf.size();
    if (want_private) {
        if (mbedtls_pk_parse_key(&out->pk, key_buf.data(), key_buf.size(), pwd, pwd_len,
                                 mbedtls_os_rng, nullptr) != 0) {
            *err_msg = "Failed to parse private key";
            return false;
        }
        out->pk_init = true;
        out->family = KeyFamily::kMbedPk;
        out->kind = KeyKind::kPrivate;
        return true;
    }

    // Public key requested: try public key parse first; if input is a private PEM/DER,
    // parse it into a temporary pk and strip private components via clone_as_public_only!
    if (mbedtls_pk_parse_public_key(&out->pk, key_buf.data(), key_buf.size()) == 0) {
        out->pk_init = true;
        out->family = KeyFamily::kMbedPk;
        out->kind = KeyKind::kPublic;
        return true;
    }
    NativeKeyObject tmp_priv;
    if (mbedtls_pk_parse_key(&tmp_priv.pk, key_buf.data(), key_buf.size(), pwd, pwd_len,
                             mbedtls_os_rng, nullptr) == 0) {
        tmp_priv.pk_init = true;
        tmp_priv.family = KeyFamily::kMbedPk;
        tmp_priv.kind = KeyKind::kPrivate;
        if (clone_as_public_only(tmp_priv, out)) {
            return true;
        }
    }
    *err_msg = "Failed to parse public key";
    return false;
}

JSValue js_create_secret_key(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "secret key bytes required");
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!read_bytes_view(ctx, argv[0], &data, &len)) {
        return JS_ThrowTypeError(ctx, "secret key must be a byte view");
    }
    auto* k = new (std::nothrow) NativeKeyObject();
    if (!k)
        return JS_ThrowOutOfMemory(ctx);
    k->kind = KeyKind::kSecret;
    k->family = KeyFamily::kSecretBytes;
    if (len > 0 && data)
        k->secret.assign(data, data + len);
    JSValue obj = JS_NewObjectClass(ctx, g_key_class_id);
    if (JS_IsException(obj)) {
        delete k;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, k);
    return obj;
}

JSValue js_create_public_key(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "public key input required");
    auto* k = new (std::nothrow) NativeKeyObject();
    if (!k)
        return JS_ThrowOutOfMemory(ctx);
    std::string err;
    if (!parse_key_input_into(ctx, argv[0], false, k, &err)) {
        delete k;
        return throw_error_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", err.c_str());
    }
    JSValue obj = JS_NewObjectClass(ctx, g_key_class_id);
    if (JS_IsException(obj)) {
        delete k;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, k);
    return obj;
}

JSValue js_create_private_key(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "private key input required");
    auto* k = new (std::nothrow) NativeKeyObject();
    if (!k)
        return JS_ThrowOutOfMemory(ctx);
    std::string err;
    if (!parse_key_input_into(ctx, argv[0], true, k, &err)) {
        delete k;
        return throw_error_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", err.c_str());
    }
    JSValue obj = JS_NewObjectClass(ctx, g_key_class_id);
    if (JS_IsException(obj)) {
        delete k;
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, k);
    return obj;
}

JSValue js_key_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_UNDEFINED;
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id));
    if (!k)
        return JS_EXCEPTION;
    if (k->kind == KeyKind::kSecret)
        return JS_NewString(ctx, "secret");
    if (k->kind == KeyKind::kPublic)
        return JS_NewString(ctx, "public");
    return JS_NewString(ctx, "private");
}

JSValue js_key_asymmetric_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_UNDEFINED;
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id));
    if (!k)
        return JS_EXCEPTION;
    if (k->kind == KeyKind::kSecret)
        return JS_UNDEFINED;
    if (k->family == KeyFamily::kEd25519)
        return JS_NewString(ctx, "ed25519");
    const mbedtls_pk_type_t t = mbedtls_pk_get_type(&k->pk);
    if (t == MBEDTLS_PK_RSA || t == MBEDTLS_PK_RSASSA_PSS)
        return JS_NewString(ctx, "rsa");
    if (t == MBEDTLS_PK_ECKEY || t == MBEDTLS_PK_ECDSA)
        return JS_NewString(ctx, "ec");
    return JS_UNDEFINED;
}

JSValue js_key_symmetric_size(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_UNDEFINED;
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id));
    if (!k)
        return JS_EXCEPTION;
    if (k->kind != KeyKind::kSecret)
        return JS_UNDEFINED;
    return JS_NewUint32(ctx, static_cast<uint32_t>(k->secret.size()));
}

JSValue export_jwk(JSContext* ctx, const NativeKeyObject& k) {
    JSValue jwk = JS_NewObject(ctx);
    if (JS_IsException(jwk))
        return JS_EXCEPTION;
    if (k.kind == KeyKind::kSecret) {
        JS_SetPropertyStr(ctx, jwk, "kty", JS_NewString(ctx, "oct"));
        const std::string k64 = b64url_encode(k.secret.data(), k.secret.size());
        JS_SetPropertyStr(ctx, jwk, "k", JS_NewStringLen(ctx, k64.data(), k64.size()));
        return jwk;
    }
    if (k.family == KeyFamily::kEd25519) {
        JS_SetPropertyStr(ctx, jwk, "kty", JS_NewString(ctx, "OKP"));
        JS_SetPropertyStr(ctx, jwk, "crv", JS_NewString(ctx, "Ed25519"));
        const std::string x = b64url_encode(k.ed_pk, 32);
        JS_SetPropertyStr(ctx, jwk, "x", JS_NewStringLen(ctx, x.data(), x.size()));
        if (k.kind == KeyKind::kPrivate && k.ed_has_sk) {
            const std::string d = b64url_encode(k.ed_sk, 32);
            JS_SetPropertyStr(ctx, jwk, "d", JS_NewStringLen(ctx, d.data(), d.size()));
        }
        return jwk;
    }
    const mbedtls_pk_type_t t = mbedtls_pk_get_type(&k.pk);
    if (t == MBEDTLS_PK_ECKEY || t == MBEDTLS_PK_ECDSA) {
        const mbedtls_ecp_keypair* ec = mbedtls_pk_ec(k.pk);
        const char* crv = nullptr;
        size_t coord_len = 0;
        if (ec->MBEDTLS_PRIVATE(grp).id == MBEDTLS_ECP_DP_SECP256R1) {
            crv = "P-256";
            coord_len = 32;
        } else if (ec->MBEDTLS_PRIVATE(grp).id == MBEDTLS_ECP_DP_SECP384R1) {
            crv = "P-384";
            coord_len = 48;
        } else if (ec->MBEDTLS_PRIVATE(grp).id == MBEDTLS_ECP_DP_SECP521R1) {
            crv = "P-521";
            coord_len = 66;
        } else {
            JS_FreeValue(ctx, jwk);
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Unsupported EC curve for JWK export");
        }
        std::vector<uint8_t> pt(1 + 2 * coord_len);
        size_t olen = 0;
        if (mbedtls_ecp_point_write_binary(&ec->MBEDTLS_PRIVATE(grp), &ec->MBEDTLS_PRIVATE(Q),
                                           MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pt.data(),
                                           pt.size()) != 0 ||
            olen != pt.size()) {
            JS_FreeValue(ctx, jwk);
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to export EC JWK");
        }
        JS_SetPropertyStr(ctx, jwk, "kty", JS_NewString(ctx, "EC"));
        JS_SetPropertyStr(ctx, jwk, "crv", JS_NewString(ctx, crv));
        const std::string x = b64url_encode(pt.data() + 1, coord_len);
        const std::string y = b64url_encode(pt.data() + 1 + coord_len, coord_len);
        JS_SetPropertyStr(ctx, jwk, "x", JS_NewStringLen(ctx, x.data(), x.size()));
        JS_SetPropertyStr(ctx, jwk, "y", JS_NewStringLen(ctx, y.data(), y.size()));
        if (k.kind == KeyKind::kPrivate) {
            std::vector<uint8_t> db(coord_len);
            if (mbedtls_mpi_write_binary(&ec->MBEDTLS_PRIVATE(d), db.data(), db.size()) != 0) {
                JS_FreeValue(ctx, jwk);
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Failed to export EC private JWK");
            }
            const std::string d = b64url_encode(db.data(), db.size());
            mbedtls_platform_zeroize(db.data(), db.size());
            JS_SetPropertyStr(ctx, jwk, "d", JS_NewStringLen(ctx, d.data(), d.size()));
        }
        return jwk;
    }
    if (t == MBEDTLS_PK_RSA || t == MBEDTLS_PK_RSASSA_PSS) {
        const mbedtls_rsa_context* rsa = mbedtls_pk_rsa(k.pk);
        auto mpi_b64 = [](const mbedtls_mpi* m) -> std::string {
            const size_t n = std::max<size_t>(1, mbedtls_mpi_size(m));
            std::vector<uint8_t> buf(n);
            if (mbedtls_mpi_write_binary(m, buf.data(), buf.size()) != 0)
                return {};
            const std::string s = b64url_encode(buf.data(), buf.size());
            mbedtls_platform_zeroize(buf.data(), buf.size());
            return s;
        };
        JS_SetPropertyStr(ctx, jwk, "kty", JS_NewString(ctx, "RSA"));
        const std::string n = mpi_b64(&rsa->MBEDTLS_PRIVATE(N));
        const std::string e = mpi_b64(&rsa->MBEDTLS_PRIVATE(E));
        JS_SetPropertyStr(ctx, jwk, "n", JS_NewStringLen(ctx, n.data(), n.size()));
        JS_SetPropertyStr(ctx, jwk, "e", JS_NewStringLen(ctx, e.data(), e.size()));
        if (k.kind == KeyKind::kPrivate) {
            const std::string d = mpi_b64(&rsa->MBEDTLS_PRIVATE(D));
            const std::string p = mpi_b64(&rsa->MBEDTLS_PRIVATE(P));
            const std::string q = mpi_b64(&rsa->MBEDTLS_PRIVATE(Q));
            const std::string dp = mpi_b64(&rsa->MBEDTLS_PRIVATE(DP));
            const std::string dq = mpi_b64(&rsa->MBEDTLS_PRIVATE(DQ));
            const std::string qi = mpi_b64(&rsa->MBEDTLS_PRIVATE(QP));
            JS_SetPropertyStr(ctx, jwk, "d", JS_NewStringLen(ctx, d.data(), d.size()));
            JS_SetPropertyStr(ctx, jwk, "p", JS_NewStringLen(ctx, p.data(), p.size()));
            JS_SetPropertyStr(ctx, jwk, "q", JS_NewStringLen(ctx, q.data(), q.size()));
            JS_SetPropertyStr(ctx, jwk, "dp", JS_NewStringLen(ctx, dp.data(), dp.size()));
            JS_SetPropertyStr(ctx, jwk, "dq", JS_NewStringLen(ctx, dq.data(), dq.size()));
            JS_SetPropertyStr(ctx, jwk, "qi", JS_NewStringLen(ctx, qi.data(), qi.size()));
        }
        return jwk;
    }
    JS_FreeValue(ctx, jwk);
    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Unsupported key type for JWK");
}

bool wrap_pkcs8_private_der(const mbedtls_pk_context& pk, const uint8_t* raw_der, size_t raw_len,
                            std::vector<uint8_t>* pkcs8_out) {
    static constexpr uint8_t kAlgRsa[] = {0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86,
                                          0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00};
    static constexpr uint8_t kAlgP256[] = {0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48,
                                           0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a,
                                           0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
    static constexpr uint8_t kAlgP384[] = {0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                           0x02, 0x01, 0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x22};
    static constexpr uint8_t kAlgP521[] = {0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                           0x02, 0x01, 0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x23};
    const uint8_t* alg = nullptr;
    size_t alg_len = 0;
    const mbedtls_pk_type_t pk_type = mbedtls_pk_get_type(&pk);
    if (pk_type == MBEDTLS_PK_RSA || pk_type == MBEDTLS_PK_RSASSA_PSS) {
        alg = kAlgRsa;
        alg_len = sizeof(kAlgRsa);
    } else if (pk_type == MBEDTLS_PK_ECKEY || pk_type == MBEDTLS_PK_ECDSA) {
        const mbedtls_ecp_keypair* ec = mbedtls_pk_ec(pk);
        if (!ec)
            return false;
        switch (ec->MBEDTLS_PRIVATE(grp).id) {
        case MBEDTLS_ECP_DP_SECP256R1:
            alg = kAlgP256;
            alg_len = sizeof(kAlgP256);
            break;
        case MBEDTLS_ECP_DP_SECP384R1:
            alg = kAlgP384;
            alg_len = sizeof(kAlgP384);
            break;
        case MBEDTLS_ECP_DP_SECP521R1:
            alg = kAlgP521;
            alg_len = sizeof(kAlgP521);
            break;
        default:
            return false;
        }
    } else {
        return false;
    }

    uint8_t buf[4608];
    ZeroizeGuard buf_guard(buf, sizeof(buf));
    unsigned char* p = buf + sizeof(buf);
    size_t total = 0;
    int ret = mbedtls_asn1_write_octet_string(&p, buf, raw_der, raw_len);
    if (ret < 0)
        return false;
    total += static_cast<size_t>(ret);
    ret = mbedtls_asn1_write_raw_buffer(&p, buf, alg, alg_len);
    if (ret < 0)
        return false;
    total += static_cast<size_t>(ret);
    ret = mbedtls_asn1_write_int(&p, buf, 0);
    if (ret < 0)
        return false;
    total += static_cast<size_t>(ret);
    ret = mbedtls_asn1_write_len(&p, buf, total);
    if (ret < 0)
        return false;
    total += static_cast<size_t>(ret);
    ret = mbedtls_asn1_write_tag(&p, buf, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
    if (ret < 0)
        return false;
    total += static_cast<size_t>(ret);
    pkcs8_out->assign(p, p + total);
    return true;
}

JSValue js_key_export(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "keyExport requires handle");
    auto* k = static_cast<NativeKeyObject*>(JS_GetOpaque2(ctx, argv[0], g_key_class_id));
    if (!k)
        return JS_EXCEPTION;
    std::string fmt;
    std::string key_type;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue f = JS_GetPropertyStr(ctx, argv[1], "format");
        if (JS_IsException(f))
            return JS_EXCEPTION;
        if (JS_IsString(f)) {
            const char* fs = JS_ToCString(ctx, f);
            if (!fs) {
                JS_FreeValue(ctx, f);
                return JS_EXCEPTION;
            }
            fmt = fs;
            JS_FreeCString(ctx, fs);
        }
        JS_FreeValue(ctx, f);

        JSValue t = JS_GetPropertyStr(ctx, argv[1], "type");
        if (JS_IsException(t))
            return JS_EXCEPTION;
        if (JS_IsString(t)) {
            const char* ts = JS_ToCString(ctx, t);
            if (!ts) {
                JS_FreeValue(ctx, t);
                return JS_EXCEPTION;
            }
            key_type = ts;
            JS_FreeCString(ctx, ts);
        }
        JS_FreeValue(ctx, t);
    }
    if (fmt == "jwk") {
        return export_jwk(ctx, *k);
    }
    if (k->kind == KeyKind::kSecret) {
        if ((!fmt.empty() && fmt != "buffer") || !key_type.empty()) {
            return throw_coded(ctx, "ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS",
                               "Incompatible key export options for secret key");
        }
        return make_ab(ctx, k->secret.data(), k->secret.size());
    }
    if (fmt.empty())
        fmt = "pem";
    if (fmt != "pem" && fmt != "der") {
        return throw_coded(ctx, "ERR_INVALID_ARG_VALUE",
                           "The property 'options.format' must be 'pem', 'der', or 'jwk'");
    }
    const bool want_der = (fmt == "der");

    if (k->family == KeyFamily::kEd25519) {
        if (k->kind == KeyKind::kPublic) {
            if (!key_type.empty() && key_type != "spki") {
                return throw_coded(ctx, "ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS",
                                   "Ed25519 public key export requires type 'spki'");
            }
            uint8_t der[44];
            std::memcpy(der, kEd25519SpkiPrefix, 12);
            std::memcpy(der + 12, k->ed_pk, 32);
            if (want_der)
                return make_ab(ctx, der, sizeof(der));
            const std::string pem = encode_pem_block(der, sizeof(der), "PUBLIC KEY");
            return JS_NewStringLen(ctx, pem.data(), pem.size());
        }
        if (!key_type.empty() && key_type != "pkcs8") {
            return throw_coded(ctx, "ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS",
                               "Ed25519 private key export requires type 'pkcs8'");
        }
        uint8_t der[48];
        ZeroizeGuard der_guard(der, sizeof(der));
        std::memcpy(der, kEd25519Pkcs8Prefix, 16);
        std::memcpy(der + 16, k->ed_sk, 32);
        if (want_der)
            return make_ab(ctx, der, sizeof(der));
        const std::string pem = encode_pem_block(der, sizeof(der), "PRIVATE KEY");
        return JS_NewStringLen(ctx, pem.data(), pem.size());
    }

    const mbedtls_pk_type_t pk_type = mbedtls_pk_get_type(&k->pk);
    const bool is_rsa = (pk_type == MBEDTLS_PK_RSA || pk_type == MBEDTLS_PK_RSASSA_PSS);
    const bool is_ec = (pk_type == MBEDTLS_PK_ECKEY || pk_type == MBEDTLS_PK_ECDSA);

    if (k->kind == KeyKind::kPublic) {
        if (key_type.empty())
            key_type = "spki";
        if (key_type == "spki") {
            if (want_der) {
                uint8_t der[4096];
                const int n = mbedtls_pk_write_pubkey_der(&k->pk, der, sizeof(der));
                if (n <= 0) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                             "Key DER export failed");
                }
                return make_ab(ctx, der + sizeof(der) - n, static_cast<size_t>(n));
            }
            unsigned char pem[8192];
            if (mbedtls_pk_write_pubkey_pem(&k->pk, pem, sizeof(pem)) != 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "Key PEM export failed");
            }
            return JS_NewString(ctx, reinterpret_cast<const char*>(pem));
        }
        if (key_type == "pkcs1" && is_rsa) {
            uint8_t der[4096];
            unsigned char* p = der + sizeof(der);
            const int n = mbedtls_pk_write_pubkey(&p, der, &k->pk);
            if (n <= 0) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "RSA PKCS#1 public key export failed");
            }
            if (want_der) {
                return make_ab(ctx, p, static_cast<size_t>(n));
            }
            const std::string pem = encode_pem_block(p, static_cast<size_t>(n), "RSA PUBLIC KEY");
            return JS_NewStringLen(ctx, pem.data(), pem.size());
        }
        return throw_coded(ctx, "ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS",
                           "Incompatible public key export type");
    }

    // Private key export (RA-P1-2: honor pkcs8, pkcs1, sec1)
    if (key_type.empty())
        key_type = "pkcs8";
    const bool valid_priv_type =
        (key_type == "pkcs8") || (key_type == "pkcs1" && is_rsa) || (key_type == "sec1" && is_ec);
    if (!valid_priv_type) {
        return throw_coded(ctx, "ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS",
                           "Incompatible private key export type");
    }

    uint8_t raw_der[4096];
    ZeroizeGuard raw_guard(raw_der, sizeof(raw_der));
    const int n = mbedtls_pk_write_key_der(&k->pk, raw_der, sizeof(raw_der));
    if (n <= 0) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Key DER export failed");
    }
    const uint8_t* raw_ptr = raw_der + sizeof(raw_der) - n;
    const size_t raw_len = static_cast<size_t>(n);

    if (key_type == "pkcs8") {
        std::vector<uint8_t> pkcs8_der;
        if (!wrap_pkcs8_private_der(k->pk, raw_ptr, raw_len, &pkcs8_der)) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "PKCS#8 private key export failed");
        }
        ZeroizeGuard p8_guard(pkcs8_der.data(), pkcs8_der.size());
        if (want_der) {
            return make_ab(ctx, pkcs8_der.data(), pkcs8_der.size());
        }
        const std::string pem = encode_pem_block(pkcs8_der.data(), pkcs8_der.size(), "PRIVATE KEY");
        return JS_NewStringLen(ctx, pem.data(), pem.size());
    }

    // Native PKCS#1 (RSA) or SEC1 (EC)
    if (want_der) {
        return make_ab(ctx, raw_ptr, raw_len);
    }
    unsigned char pem[8192];
    ZeroizeGuard pem_guard(pem, sizeof(pem));
    if (mbedtls_pk_write_key_pem(&k->pk, pem, sizeof(pem)) != 0) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Key PEM export failed");
    }
    return JS_NewString(ctx, reinterpret_cast<const char*>(pem));
}

// ---- Strict ECDSA DER <-> IEEE P1363 helpers (NC-P1-1.5: zero malleability, zero leaks) ----
bool ecdsa_der_to_p1363(const uint8_t* der, size_t der_len, size_t coord_len,
                        std::vector<uint8_t>* out) {
    unsigned char* p = const_cast<unsigned char*>(der);
    const unsigned char* end = der + der_len;
    size_t seq_len = 0;
    if (mbedtls_asn1_get_tag(&p, end, &seq_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) !=
        0) {
        return false;
    }
    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    const bool ok = mbedtls_asn1_get_mpi(&p, end, &r) == 0 &&
                    mbedtls_asn1_get_mpi(&p, end, &s) == 0 && p == end;
    if (ok) {
        out->assign(2 * coord_len, 0);
        if (mbedtls_mpi_write_binary(&r, out->data(), coord_len) != 0 ||
            mbedtls_mpi_write_binary(&s, out->data() + coord_len, coord_len) != 0) {
            mbedtls_mpi_free(&r);
            mbedtls_mpi_free(&s);
            return false;
        }
    }
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ok;
}

bool ecdsa_p1363_to_der(const uint8_t* raw, size_t raw_len, size_t expected_coord_len,
                        std::vector<uint8_t>* der_out) {
    // NC-P1-1.5: Strictly require exact 2 * coord_len bytes (rejects zero-padded/stripped sigs).
    if (expected_coord_len == 0 || raw_len != 2 * expected_coord_len)
        return false;
    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    if (mbedtls_mpi_read_binary(&r, raw, expected_coord_len) != 0 ||
        mbedtls_mpi_read_binary(&s, raw + expected_coord_len, expected_coord_len) != 0) {
        mbedtls_mpi_free(&r);
        mbedtls_mpi_free(&s);
        return false;
    }
    unsigned char buf[MBEDTLS_ECDSA_MAX_LEN];
    unsigned char* p = buf + sizeof(buf);
    int len = 0;
    int ret = mbedtls_asn1_write_mpi(&p, buf, &s);
    if (ret > 0) {
        len += ret;
        ret = mbedtls_asn1_write_mpi(&p, buf, &r);
    }
    if (ret > 0) {
        len += ret;
        ret = mbedtls_asn1_write_len(&p, buf, static_cast<size_t>(len));
    }
    if (ret > 0) {
        len += ret;
        ret = mbedtls_asn1_write_tag(&p, buf, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
    }
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    if (ret <= 0)
        return false;
    len += ret;
    der_out->assign(p, p + len);
    return true;
}

// ---- Sign / Verify ----
JSValue js_sign(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "sign requires algorithm, data, key");
    const char* raw_algo = JS_ToCString(ctx, argv[0]);
    if (!raw_algo)
        return JS_EXCEPTION;
    const std::string algo = normalize_algo_name(raw_algo);
    JS_FreeCString(ctx, raw_algo);

    const uint8_t* data = nullptr;
    size_t data_len = 0;
    if (!read_bytes_view(ctx, argv[1], &data, &data_len)) {
        return JS_ThrowTypeError(ctx, "sign data must be a byte view");
    }

    NativeKeyObject key;
    std::string key_err;
    if (!parse_key_input_into(ctx, argv[2], true, &key, &key_err)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", key_err.c_str());
    }

    if (key.family == KeyFamily::kEd25519) {
        if (!algo.empty()) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST",
                               "Ed25519 signing requires null/empty digest algorithm");
        }
        static const uint8_t kEmpty = 0;
        std::vector<uint8_t> sm(data_len + crypto_sign_ed25519_BYTES);
        unsigned long long smlen = 0;
        crypto_sign_ed25519(sm.data(), &smlen, data_len > 0 && data ? data : &kEmpty,
                            static_cast<unsigned long long>(data_len), key.ed_sk);
        return make_ab(ctx, sm.data(), crypto_sign_ed25519_BYTES);
    }

    const HashAlgoSpec hspec = lookup_hash_algo(algo);
    if (hspec.kind != HashAlgoKind::kMbedMd) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest algorithm");
    }
    uint8_t digest[64];
    if (!compute_oneshot_hash(hspec, data, data_len, digest)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Hash computation failed");
    }

    // Optional RSA PSS padding & ECDSA ieee-p1363
    int32_t padding = 1; // RSA_PKCS1_PADDING
    int32_t salt_len = -2;
    std::string dsa_enc = "der";
    if (JS_IsObject(argv[2])) {
        JSValue pv = JS_GetPropertyStr(ctx, argv[2], "padding");
        if (JS_IsNumber(pv))
            (void)JS_ToInt32(ctx, &padding, pv);
        JS_FreeValue(ctx, pv);
        JSValue sv = JS_GetPropertyStr(ctx, argv[2], "saltLength");
        if (JS_IsNumber(sv))
            (void)JS_ToInt32(ctx, &salt_len, sv);
        JS_FreeValue(ctx, sv);
        JSValue dv = JS_GetPropertyStr(ctx, argv[2], "dsaEncoding");
        if (JS_IsString(dv)) {
            const char* ds = JS_ToCString(ctx, dv);
            if (ds) {
                dsa_enc = ds;
                JS_FreeCString(ctx, ds);
            }
        }
        JS_FreeValue(ctx, dv);
    }

    unsigned char sig[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t sig_len = 0;
    const mbedtls_pk_type_t pk_type = mbedtls_pk_get_type(&key.pk);
    int rc = 0;
    if (pk_type == MBEDTLS_PK_RSA || pk_type == MBEDTLS_PK_RSASSA_PSS) {
        // RA-P1-3: Reject unsupported RSA signing padding (never downgrade to PKCS#1 v1.5).
        if (padding != 1 && padding != 6) {
            return throw_coded(ctx, "ERR_INVALID_ARG_VALUE", "Unsupported RSA signing padding");
        }
        if (padding == 6) {
            if (salt_len < -2) {
                return throw_coded(ctx, "ERR_OUT_OF_RANGE", "Invalid RSA-PSS saltLength", true);
            }
            mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
            mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, hspec.md_type);
            const size_t mod_bits = mbedtls_mpi_bitlen(&rsa->MBEDTLS_PRIVATE(N));
            const size_t em_len = (mod_bits > 0) ? ((mod_bits - 1u + 7u) / 8u) : 0u;
            if (em_len < hspec.digest_len + 2u) {
                return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                         "RSA key too small for PSS digest");
            }
            const int max_salt = static_cast<int>(em_len - hspec.digest_len - 2u);
            int slen = 0;
            if (salt_len == -2) {
                // RSA_PSS_SALTLEN_MAX_SIGN: maximum salt length permitted by modulus & digest.
                slen = max_salt;
            } else if (salt_len == -1) {
                // RSA_PSS_SALTLEN_DIGEST
                slen = static_cast<int>(hspec.digest_len);
            } else {
                if (salt_len > max_salt) {
                    return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                             "RSA-PSS saltLength exceeds modulus limit");
                }
                slen = salt_len;
            }
            rc = mbedtls_rsa_rsassa_pss_sign_ext(rsa, mbedtls_os_rng, nullptr, hspec.md_type,
                                                 static_cast<unsigned int>(hspec.digest_len),
                                                 digest, slen, sig);
            sig_len = mbedtls_rsa_get_len(rsa);
        } else {
            mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
            mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
            rc = mbedtls_pk_sign(&key.pk, hspec.md_type, digest, hspec.digest_len, sig, sizeof(sig),
                                 &sig_len, mbedtls_os_rng, nullptr);
        }
    } else {
        rc = mbedtls_pk_sign(&key.pk, hspec.md_type, digest, hspec.digest_len, sig, sizeof(sig),
                             &sig_len, mbedtls_os_rng, nullptr);
    }
    if (rc != 0) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Signing failed");
    }

    if ((pk_type == MBEDTLS_PK_ECKEY || pk_type == MBEDTLS_PK_ECDSA) && dsa_enc == "ieee-p1363") {
        const size_t coord_len = (mbedtls_pk_get_bitlen(&key.pk) + 7u) / 8u;
        std::vector<uint8_t> p1363;
        if (!ecdsa_der_to_p1363(sig, sig_len, coord_len, &p1363)) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                     "Failed to convert ECDSA signature to ieee-p1363");
        }
        return make_ab(ctx, p1363.data(), p1363.size());
    }
    return make_ab(ctx, sig, sig_len);
}

JSValue js_verify(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 4)
        return JS_ThrowTypeError(ctx, "verify requires algorithm, data, key, signature");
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
        return JS_ThrowTypeError(ctx, "verify data and signature must be byte views");
    }

    NativeKeyObject key;
    std::string key_err;
    if (!parse_key_input_into(ctx, argv[2], false, &key, &key_err)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE", key_err.c_str());
    }

    if (key.family == KeyFamily::kEd25519) {
        if (!algo.empty()) {
            return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST",
                               "Ed25519 verify requires null/empty digest algorithm");
        }
        if (sig_len != crypto_sign_ed25519_BYTES || !sig)
            return JS_FALSE;
        std::vector<uint8_t> sm(crypto_sign_ed25519_BYTES + data_len);
        std::memcpy(sm.data(), sig, crypto_sign_ed25519_BYTES);
        if (data_len > 0 && data)
            std::memcpy(sm.data() + crypto_sign_ed25519_BYTES, data, data_len);
        std::vector<uint8_t> m(sm.size());
        unsigned long long mlen = 0;
        const int ok = crypto_sign_ed25519_open(
            m.data(), &mlen, sm.data(), static_cast<unsigned long long>(sm.size()), key.ed_pk);
        return JS_NewBool(ctx, ok == 0);
    }

    const HashAlgoSpec hspec = lookup_hash_algo(algo);
    if (hspec.kind != HashAlgoKind::kMbedMd) {
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest algorithm");
    }
    uint8_t digest[64];
    if (!compute_oneshot_hash(hspec, data, data_len, digest)) {
        return JS_FALSE;
    }

    int32_t padding = 1;
    int32_t salt_len = -2;
    std::string dsa_enc = "der";
    if (JS_IsObject(argv[2])) {
        JSValue pv = JS_GetPropertyStr(ctx, argv[2], "padding");
        if (JS_IsNumber(pv))
            (void)JS_ToInt32(ctx, &padding, pv);
        JS_FreeValue(ctx, pv);
        JSValue sv = JS_GetPropertyStr(ctx, argv[2], "saltLength");
        if (JS_IsNumber(sv))
            (void)JS_ToInt32(ctx, &salt_len, sv);
        JS_FreeValue(ctx, sv);
        JSValue dv = JS_GetPropertyStr(ctx, argv[2], "dsaEncoding");
        if (JS_IsString(dv)) {
            const char* ds = JS_ToCString(ctx, dv);
            if (ds) {
                dsa_enc = ds;
                JS_FreeCString(ctx, ds);
            }
        }
        JS_FreeValue(ctx, dv);
    }

    const mbedtls_pk_type_t pk_type = mbedtls_pk_get_type(&key.pk);
    std::vector<uint8_t> sig_der;
    const uint8_t* verify_sig = sig;
    size_t verify_sig_len = sig_len;
    if ((pk_type == MBEDTLS_PK_ECKEY || pk_type == MBEDTLS_PK_ECDSA) && dsa_enc == "ieee-p1363") {
        const size_t coord_len = (mbedtls_pk_get_bitlen(&key.pk) + 7u) / 8u;
        if (!ecdsa_p1363_to_der(sig, sig_len, coord_len, &sig_der)) {
            return JS_FALSE;
        }
        verify_sig = sig_der.data();
        verify_sig_len = sig_der.size();
    }

    int rc = 0;
    if (pk_type == MBEDTLS_PK_RSA || pk_type == MBEDTLS_PK_RSASSA_PSS) {
        // RA-P1-3: Reject unsupported RSA verification padding (never downgrade to PKCS#1 v1.5).
        if (padding != 1 && padding != 6) {
            return throw_coded(ctx, "ERR_INVALID_ARG_VALUE",
                               "Unsupported RSA verification padding");
        }
        if (padding == 6) {
            if (salt_len < -2) {
                return throw_coded(ctx, "ERR_OUT_OF_RANGE", "Invalid RSA-PSS saltLength", true);
            }
            mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
            // RA-P0-1: mbedtls_rsa_rsassa_pss_verify_ext takes no length and reads rsa_len bytes;
            // enforce exact modulus byte length to prevent heap-buffer-overflow, NULL deref,
            // and trailing-byte signature malleability.
            const size_t rsa_len = mbedtls_rsa_get_len(rsa);
            if (!verify_sig || verify_sig_len != rsa_len) {
                return JS_FALSE;
            }
            mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, hspec.md_type);
            const int slen = (salt_len == -1)
                                 ? static_cast<int>(hspec.digest_len)
                                 : (salt_len >= 0 ? salt_len : MBEDTLS_RSA_SALT_LEN_ANY);
            rc = mbedtls_rsa_rsassa_pss_verify_ext(rsa, hspec.md_type,
                                                   static_cast<unsigned int>(hspec.digest_len),
                                                   digest, hspec.md_type, slen, verify_sig);
        } else {
            mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
            mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
            rc = mbedtls_pk_verify(&key.pk, hspec.md_type, digest, hspec.digest_len, verify_sig,
                                   verify_sig_len);
        }
    } else {
        rc = mbedtls_pk_verify(&key.pk, hspec.md_type, digest, hspec.digest_len, verify_sig,
                               verify_sig_len);
    }
    return JS_NewBool(ctx, rc == 0);
}

// ---- Random & timingSafeEqual ----
JSValue js_random_bytes(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "randomBytes requires size");
    uint32_t size = 0;
    if (JS_ToUint32(ctx, &size, argv[0]) < 0 || size > 64u * 1024u * 1024u) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "randomBytes size out of range", true);
    }
    if (size == 0)
        return make_ab(ctx, nullptr, 0);
    std::vector<uint8_t> buf(size);
    if (!os_random_bytes(buf.data(), buf.size())) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "CSPRNG failed");
    }
    return make_ab(ctx, buf.data(), buf.size());
}

JSValue js_random_int(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "randomInt requires min and max");
    int64_t min_v = 0, max_v = 0;
    if (JS_ToInt64(ctx, &min_v, argv[0]) < 0 || JS_ToInt64(ctx, &max_v, argv[1]) < 0) {
        return JS_EXCEPTION;
    }
    if (max_v <= min_v) {
        return throw_coded(ctx, "ERR_OUT_OF_RANGE", "max must be greater than min", true);
    }
    const uint64_t range = static_cast<uint64_t>(max_v - min_v);
    const uint64_t limit =
        std::numeric_limits<uint64_t>::max() - (std::numeric_limits<uint64_t>::max() % range);
    uint64_t r = 0;
    do {
        if (!os_random_bytes(reinterpret_cast<uint8_t*>(&r), sizeof(r))) {
            return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "CSPRNG failed");
        }
    } while (r >= limit);
    return JS_NewInt64(ctx, min_v + static_cast<int64_t>(r % range));
}

JSValue js_timing_safe_equal(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "timingSafeEqual requires two buffers");
    const uint8_t* a = nullptr;
    size_t alen = 0;
    const uint8_t* b = nullptr;
    size_t blen = 0;
    if (!read_bytes_view(ctx, argv[0], &a, &alen) || !read_bytes_view(ctx, argv[1], &b, &blen)) {
        return JS_ThrowTypeError(ctx, "timingSafeEqual arguments must be byte views");
    }
    if (alen != blen) {
        return throw_coded(ctx, "ERR_CRYPTO_TIMING_SAFE_EQUAL_LENGTH",
                           "Input buffers must have the same byte length", true);
    }
    if (alen == 0)
        return JS_TRUE;
    return JS_NewBool(ctx, ct_memcmp_const_time(a, b, alen) == 0);
}

// ---- CRYPTO-QUOTA-01 KDF Quota & Parameter Validation (NC-P1-1.4) ----
bool validate_scrypt_params(uint64_t N, uint64_t r, uint64_t p, uint64_t maxmem, uint32_t keylen,
                            uint64_t* needed_out, const char** err_msg) {
    if (N < 2 || (N & (N - 1)) != 0 || N > NodeCryptoQuotaState::kMaxScryptN) {
        *err_msg = "scrypt N must be a power of 2 <= 2^20";
        return false;
    }
    if (r == 0 || p == 0) {
        *err_msg = "scrypt r and p must be positive";
        return false;
    }
    if (keylen > NodeCryptoQuotaState::kMaxKdfKeylen) {
        *err_msg = "scrypt keylen exceeds maximum";
        return false;
    }
    if (maxmem > NodeCryptoQuotaState::kMaxScryptMaxMem) {
        *err_msg = "scrypt maxmem exceeds 32 MiB hard ceiling";
        return false;
    }
    // NC-P1-1.4: Account for BOTH V array (128 * N * r) AND B array (128 * r * p)!
    if (N > std::numeric_limits<uint64_t>::max() / 128ULL ||
        r > std::numeric_limits<uint64_t>::max() / (128ULL * N)) {
        *err_msg = "scrypt memory calculation overflow";
        return false;
    }
    const uint64_t v_bytes = 128ULL * N * r;
    if (r > std::numeric_limits<uint64_t>::max() / 128ULL ||
        p > std::numeric_limits<uint64_t>::max() / (128ULL * r)) {
        *err_msg = "scrypt memory calculation overflow";
        return false;
    }
    const uint64_t b_bytes = 128ULL * r * p;
    if (v_bytes > std::numeric_limits<uint64_t>::max() - b_bytes) {
        *err_msg = "scrypt memory calculation overflow";
        return false;
    }
    const uint64_t needed = v_bytes + b_bytes;
    if (needed > maxmem || needed > NodeCryptoQuotaState::kMaxScryptMaxMem) {
        *err_msg = "scrypt memory limit exceeded";
        return false;
    }
    *needed_out = needed;
    return true;
}

bool try_acquire_kdf_quota(NodeCryptoQuotaState* q, uint64_t bytes) {
    if (!q)
        return true;
    uint32_t cur_jobs = q->inflight_kdf_jobs.load(std::memory_order_relaxed);
    while (true) {
        if (cur_jobs >= NodeCryptoQuotaState::kMaxInflightKdfJobs)
            return false;
        if (q->inflight_kdf_jobs.compare_exchange_weak(cur_jobs, cur_jobs + 1,
                                                       std::memory_order_acq_rel)) {
            break;
        }
    }
    uint64_t cur_bytes = q->inflight_kdf_bytes.load(std::memory_order_relaxed);
    while (true) {
        if (bytes > NodeCryptoQuotaState::kMaxInflightKdfBytes ||
            cur_bytes > NodeCryptoQuotaState::kMaxInflightKdfBytes - bytes) {
            q->inflight_kdf_jobs.fetch_sub(1, std::memory_order_acq_rel);
            return false;
        }
        if (q->inflight_kdf_bytes.compare_exchange_weak(cur_bytes, cur_bytes + bytes,
                                                        std::memory_order_acq_rel)) {
            return true;
        }
    }
}

void release_kdf_quota(NodeCryptoQuotaState* q, uint64_t bytes) {
    if (!q)
        return;
    q->inflight_kdf_bytes.fetch_sub(bytes, std::memory_order_acq_rel);
    q->inflight_kdf_jobs.fetch_sub(1, std::memory_order_acq_rel);
}

bool run_pbkdf2_impl(const HashAlgoSpec& spec, const uint8_t* pass, size_t pass_len,
                     const uint8_t* salt, size_t salt_len, uint32_t iterations, uint32_t keylen,
                     std::vector<uint8_t>* out) {
    out->resize(keylen);
    if (keylen == 0)
        return true;
    static const uint8_t kEmpty = 0;
    const uint8_t* pp = pass_len > 0 && pass ? pass : &kEmpty;
    const uint8_t* sp = salt_len > 0 && salt ? salt : &kEmpty;
    if (spec.kind == HashAlgoKind::kMbedMd) {
        return mbedtls_pkcs5_pbkdf2_hmac_ext(spec.md_type, pp, pass_len, sp, salt_len, iterations,
                                             keylen, out->data()) == 0;
    }
    // RFC 2898 PBKDF2 fallback for BLAKE2
    const size_t hlen = spec.digest_len;
    const uint32_t blocks = static_cast<uint32_t>((keylen + hlen - 1) / hlen);
    std::vector<uint8_t> salt_idx(salt_len + 4);
    if (salt_len > 0)
        std::memcpy(salt_idx.data(), sp, salt_len);
    uint8_t u[64], t[64];
    size_t pos = 0;
    for (uint32_t bi = 1; bi <= blocks; ++bi) {
        salt_idx[salt_len] = static_cast<uint8_t>((bi >> 24) & 0xffu);
        salt_idx[salt_len + 1] = static_cast<uint8_t>((bi >> 16) & 0xffu);
        salt_idx[salt_len + 2] = static_cast<uint8_t>((bi >> 8) & 0xffu);
        salt_idx[salt_len + 3] = static_cast<uint8_t>(bi & 0xffu);
        if (!compute_hmac_generic(spec, pp, pass_len, salt_idx.data(), salt_idx.size(), u))
            return false;
        std::memcpy(t, u, hlen);
        for (uint32_t iter = 1; iter < iterations; ++iter) {
            if (!compute_hmac_generic(spec, pp, pass_len, u, hlen, u))
                return false;
            for (size_t k = 0; k < hlen; ++k)
                t[k] ^= u[k];
        }
        const size_t take = std::min<size_t>(hlen, keylen - pos);
        std::memcpy(out->data() + pos, t, take);
        pos += take;
    }
    return true;
}

bool run_hkdf_impl(const HashAlgoSpec& spec, const std::vector<uint8_t>& ikm,
                   const std::vector<uint8_t>& salt, const std::vector<uint8_t>& info,
                   uint32_t keylen, std::vector<uint8_t>* out) {
    out->resize(keylen);
    if (keylen == 0)
        return true;
    static const uint8_t kEmpty = 0;
    const uint8_t* ikm_p = ikm.empty() ? &kEmpty : ikm.data();
    const uint8_t* salt_p = salt.empty() ? &kEmpty : salt.data();
    const uint8_t* info_p = info.empty() ? &kEmpty : info.data();
    if (spec.kind == HashAlgoKind::kMbedMd) {
        const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(spec.md_type);
        if (!md_info)
            return false;
        return mbedtls_hkdf(md_info, salt_p, salt.size(), ikm_p, ikm.size(), info_p, info.size(),
                            out->data(), keylen) == 0;
    }
    // RFC 5869 HKDF for BLAKE2
    if (keylen > 255u * spec.digest_len)
        return false;
    uint8_t prk[64];
    std::vector<uint8_t> zero_salt;
    const uint8_t* eff_salt = salt_p;
    size_t eff_salt_len = salt.size();
    if (eff_salt_len == 0) {
        zero_salt.assign(spec.digest_len, 0);
        eff_salt = zero_salt.data();
        eff_salt_len = zero_salt.size();
    }
    if (!compute_hmac_generic(spec, eff_salt, eff_salt_len, ikm_p, ikm.size(), prk))
        return false;
    uint8_t prev[64];
    size_t prev_len = 0;
    size_t pos = 0;
    uint8_t counter = 1;
    std::vector<uint8_t> buf;
    while (pos < keylen) {
        buf.clear();
        buf.insert(buf.end(), prev, prev + prev_len);
        buf.insert(buf.end(), info.begin(), info.end());
        buf.push_back(counter++);
        if (!compute_hmac_generic(spec, prk, spec.digest_len, buf.data(), buf.size(), prev))
            return false;
        prev_len = spec.digest_len;
        const size_t take = std::min<size_t>(prev_len, keylen - pos);
        std::memcpy(out->data() + pos, prev, take);
        pos += take;
    }
    mbedtls_platform_zeroize(prk, sizeof(prk));
    return true;
}

// ---- Sync KDFs ----
JSValue js_pbkdf2_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "pbkdf2Sync requires 5 arguments");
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
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (spec.kind == HashAlgoKind::kInvalid)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");
    std::vector<uint8_t> out;
    if (!run_pbkdf2_impl(spec, pass, pass_len, salt, salt_len, iterations, keylen, &out)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "PBKDF2 failed");
    }
    return make_ab(ctx, out.data(), out.size());
}

JSValue js_scrypt_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                       JSValue* func_data) {
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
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
    // NC-P1-1.4: Meter scryptSync against the exact same 64 MiB worker KDF fence!
    NodeCryptoQuotaState* quota = b ? b->quota.get() : nullptr;
    if (!try_acquire_kdf_quota(quota, needed)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                 "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    std::vector<uint8_t> out(keylen);
    const bool ok = run_scrypt_rfc7914(pass, pass_len, salt, salt_len, static_cast<uint64_t>(N),
                                       static_cast<uint64_t>(r), static_cast<uint64_t>(p),
                                       out.data(), out.size(), nullptr);
    release_kdf_quota(quota, needed);
    if (!ok) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "scrypt failed");
    }
    return make_ab(ctx, out.data(), out.size());
}

JSValue js_hkdf_sync(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 5)
        return JS_ThrowTypeError(ctx, "hkdfSync requires 5 arguments");
    const char* raw_digest = JS_ToCString(ctx, argv[0]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (spec.kind == HashAlgoKind::kInvalid)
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
    std::vector<uint8_t> v_ikm(ikm, ikm + ikm_len);
    std::vector<uint8_t> v_salt(salt, salt + salt_len);
    std::vector<uint8_t> v_info(info, info + info_len);
    std::vector<uint8_t> out;
    if (!run_hkdf_impl(spec, v_ikm, v_salt, v_info, keylen, &out)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "HKDF failed");
    }
    return make_ab(ctx, out.data(), out.size());
}

// ---- Async KDF jobs on libuv threadpool (NC-P0-2 & NC-P1-2 hardened) ----
void async_kdf_work_cb(uv_work_t* req) {
    auto* job = static_cast<AsyncKdfWork*>(req->data);
    if (job->quota && job->quota->shutting_down.load(std::memory_order_acquire)) {
        job->ok = false;
        job->error = "worker shutting down";
        return;
    }
    if (job->kind == AsyncKdfKind::kPbkdf2) {
        job->ok = run_pbkdf2_impl(job->hash_spec, job->a.data(), job->a.size(), job->b.data(),
                                  job->b.size(), job->iterations, job->keylen, &job->out);
        if (!job->ok)
            job->error = "PBKDF2 failed";
    } else if (job->kind == AsyncKdfKind::kScrypt) {
        job->out.resize(job->keylen);
        job->ok = run_scrypt_rfc7914(job->a.data(), job->a.size(), job->b.data(), job->b.size(),
                                     job->N, job->r, job->p, job->out.data(), job->out.size(),
                                     job->quota ? &job->quota->shutting_down : nullptr);
        if (!job->ok)
            job->error = "scrypt failed";
    } else {
        job->ok = run_hkdf_impl(job->hash_spec, job->a, job->b, job->c, job->keylen, &job->out);
        if (!job->ok)
            job->error = "HKDF failed";
    }
}

void unregister_active_job(NodeCryptoQuotaState* quota, AsyncKdfWork* job) {
    if (!quota)
        return;
    auto& jobs = quota->active_jobs;
    for (size_t i = 0; i < jobs.size(); ++i) {
        if (jobs[i] == job) {
            jobs[i] = jobs.back();
            jobs.pop_back();
            break;
        }
    }
}

void async_kdf_after_cb(uv_work_t* req, int status) {
    auto* job = static_cast<AsyncKdfWork*>(req->data);
    NodeCryptoQuotaState* quota_raw = job->quota.get();
    unregister_active_job(quota_raw, job);
    release_kdf_quota(quota_raw, job->reserved_bytes);
    JSContext* ctx = job->ctx;
    if (quota_raw && !quota_raw->shutting_down.load(std::memory_order_acquire) && ctx) {
        JSValue prev_als = JS_SwapAsyncLocalSnapshot(ctx, job->als_snapshot);
        job->als_snapshot = JS_UNDEFINED;
        JSValue argv[2] = {JS_NULL, JS_UNDEFINED};
        if (status != 0 || !job->ok) {
            argv[0] = make_coded_error(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                       job->error.empty() ? "KDF cancelled" : job->error.c_str());
        } else {
            argv[1] = make_ab(ctx, job->out.data(), job->out.size());
        }
        // NC-P1-2: Use tjs_call_timer_handler_ctx so catchable exceptions thrown inside a user
        // KDF callback route through scoped_timer_exception instead of stopping the entire Worker.
        tjs_call_timer_handler_ctx(ctx, job->ctx_data, job->callback, 2, argv);
        JS_FreeValue(ctx, argv[0]);
        JS_FreeValue(ctx, argv[1]);
        JS_FreeValue(ctx, JS_SwapAsyncLocalSnapshot(ctx, prev_als));
    }
    if (job->ctx_data && ctx) {
        tjs_release_ctx(ctx, job->ctx_data);
        job->ctx_data = nullptr;
    }
    if (ctx) {
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
    }
    job->als_snapshot = JS_UNDEFINED;
    job->callback = JS_UNDEFINED;
    delete job;
}

void bridge_holder_finalizer(JSRuntime*, JSValue val) {
    auto* b = static_cast<CryptoBridgeContext*>(JS_GetOpaque(val, g_bridge_holder_class_id));
    delete b;
}

JSValue js_pbkdf2_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                        JSValue* func_data) {
    if (tjs_top_level_timer_denied(ctx)) {
        return JS_ThrowTypeError(
            ctx,
            "WORKERLET_TOP_LEVEL_IO_DENIED: Async crypto operations are not allowed during top-level module evaluation");
    }
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || !b->quota || b->quota->shutting_down.load(std::memory_order_acquire) ||
        argc < 6 || !JS_IsFunction(ctx, argv[5])) {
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
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (spec.kind == HashAlgoKind::kInvalid)
        return throw_coded(ctx, "ERR_CRYPTO_INVALID_DIGEST", "Invalid digest");

    const uint64_t reserved = 4096ULL;
    if (!try_acquire_kdf_quota(b->quota.get(), reserved)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                 "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota.get(), reserved);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kPbkdf2;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = reserved;
    job->callback = JS_DupValue(ctx, argv[5]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota.get(), reserved);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return JS_EXCEPTION;
    }
    if (pass && pass_len > 0)
        job->a.assign(pass, pass + pass_len);
    if (salt && salt_len > 0)
        job->b.assign(salt, salt + salt_len);
    job->hash_spec = spec;
    job->iterations = iterations;
    job->keylen = keylen;
    job->req.data = job;
    b->quota->active_jobs.push_back(job);
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        unregister_active_job(b->quota.get(), job);
        release_kdf_quota(b->quota.get(), reserved);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue PBKDF2 work");
    }
    return JS_UNDEFINED;
}

JSValue js_scrypt_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                        JSValue* func_data) {
    if (tjs_top_level_timer_denied(ctx)) {
        return JS_ThrowTypeError(
            ctx,
            "WORKERLET_TOP_LEVEL_IO_DENIED: Async crypto operations are not allowed during top-level module evaluation");
    }
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || !b->quota || b->quota->shutting_down.load(std::memory_order_acquire) ||
        argc < 8 || !JS_IsFunction(ctx, argv[7])) {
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
    if (!try_acquire_kdf_quota(b->quota.get(), needed)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                 "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota.get(), needed);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kScrypt;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = needed;
    job->callback = JS_DupValue(ctx, argv[7]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota.get(), needed);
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
    b->quota->active_jobs.push_back(job);
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        unregister_active_job(b->quota.get(), job);
        release_kdf_quota(b->quota.get(), needed);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue scrypt work");
    }
    return JS_UNDEFINED;
}

JSValue js_hkdf_async(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                      JSValue* func_data) {
    if (tjs_top_level_timer_denied(ctx)) {
        return JS_ThrowTypeError(
            ctx,
            "WORKERLET_TOP_LEVEL_IO_DENIED: Async crypto operations are not allowed during top-level module evaluation");
    }
    auto* b =
        static_cast<CryptoBridgeContext*>(JS_GetOpaque(func_data[0], g_bridge_holder_class_id));
    if (!b || !b->loop || !b->quota || b->quota->shutting_down.load(std::memory_order_acquire) ||
        argc < 6 || !JS_IsFunction(ctx, argv[5])) {
        return JS_ThrowTypeError(ctx, "invalid hkdf arguments");
    }
    const char* raw_digest = JS_ToCString(ctx, argv[0]);
    if (!raw_digest)
        return JS_EXCEPTION;
    const HashAlgoSpec spec = lookup_hash_algo(normalize_algo_name(raw_digest));
    JS_FreeCString(ctx, raw_digest);
    if (spec.kind == HashAlgoKind::kInvalid)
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
    if (!try_acquire_kdf_quota(b->quota.get(), reserved)) {
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED",
                                 "Concurrent KDF quota exceeded (max 4 in-flight jobs / 64 MiB)");
    }
    auto* job = new (std::nothrow) AsyncKdfWork();
    if (!job) {
        release_kdf_quota(b->quota.get(), reserved);
        return JS_ThrowOutOfMemory(ctx);
    }
    job->kind = AsyncKdfKind::kHkdf;
    job->ctx = ctx;
    job->quota = b->quota;
    job->reserved_bytes = reserved;
    job->callback = JS_DupValue(ctx, argv[5]);
    job->als_snapshot = JS_GetAsyncLocalSnapshot(ctx);
    if (tjs_capture_ctx(ctx, &job->ctx_data) < 0) {
        release_kdf_quota(b->quota.get(), reserved);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return JS_EXCEPTION;
    }
    job->hash_spec = spec;
    if (ikm && ikm_len > 0)
        job->a.assign(ikm, ikm + ikm_len);
    if (salt && salt_len > 0)
        job->b.assign(salt, salt + salt_len);
    if (info && info_len > 0)
        job->c.assign(info, info + info_len);
    job->keylen = keylen;
    job->req.data = job;
    b->quota->active_jobs.push_back(job);
    if (uv_queue_work(b->loop, &job->req, async_kdf_work_cb, async_kdf_after_cb) != 0) {
        unregister_active_job(b->quota.get(), job);
        release_kdf_quota(b->quota.get(), reserved);
        tjs_release_ctx(ctx, job->ctx_data);
        JS_FreeValue(ctx, job->als_snapshot);
        JS_FreeValue(ctx, job->callback);
        delete job;
        return throw_error_coded(ctx, "ERR_CRYPTO_OPERATION_FAILED", "Failed to queue HKDF work");
    }
    return JS_UNDEFINED;
}

JSValue js_get_hashes(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    static constexpr const char* kHashes[] = {
        "md5",      "sha1",     "sha224",   "sha256",   "sha384",     "sha512",
        "sha3-224", "sha3-256", "sha3-384", "sha3-512", "blake2b512", "blake2s256",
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

void shutdown_node_crypto(JSContext* ctx, const std::shared_ptr<NodeCryptoQuotaState>& quota) {
    if (!quota)
        return;
    quota->shutting_down.store(true, std::memory_order_release);
    // Detach RequestToken and JSValue references on the main thread (T0) BEFORE
    // WorkerRuntime::run() performs JS_RunGC and the clean-exit token leak check.
    for (size_t i = 0; i < quota->active_jobs.size(); ++i) {
        AsyncKdfWork* job = quota->active_jobs[i];
        (void)uv_cancel(reinterpret_cast<uv_req_t*>(&job->req));
        if (job->ctx_data && ctx) {
            tjs_release_ctx(ctx, job->ctx_data);
            job->ctx_data = nullptr;
        }
        if (ctx) {
            JS_FreeValue(ctx, job->als_snapshot);
            JS_FreeValue(ctx, job->callback);
        }
        job->als_snapshot = JS_UNDEFINED;
        job->callback = JS_UNDEFINED;
        job->ctx = nullptr;
    }
}

bool install_node_crypto_natives(JSContext* ctx, uv_loop_t* loop, JSValue native_obj,
                                 const std::shared_ptr<NodeCryptoQuotaState>& quota) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    ensure_class_registered(rt, &g_hash_class_id, "NodeCryptoHash", hash_finalizer);
    ensure_class_registered(rt, &g_hmac_class_id, "NodeCryptoHmac", hmac_finalizer);
    ensure_class_registered(rt, &g_cipher_class_id, "NodeCryptoCipher", cipher_finalizer);
    ensure_class_registered(rt, &g_key_class_id, "NodeCryptoKeyObject", key_finalizer);
    ensure_class_registered(rt, &g_bridge_holder_class_id, "NodeCryptoBridge",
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

    struct Entry {
        const char* name;
        JSCFunction* fn;
        int argc;
    };
    const Entry entries[] = {
        {"cryptoHashCreate", js_hash_create, 2},
        {"cryptoHashUpdate", js_hash_update, 2},
        {"cryptoHashDigest", js_hash_digest, 1},
        {"cryptoHashCopy", js_hash_copy, 2},
        {"cryptoHmacCreate", js_hmac_create, 2},
        {"cryptoHmacUpdate", js_hmac_update, 2},
        {"cryptoHmacDigest", js_hmac_digest, 1},
        {"cryptoCipherCreate", js_cipher_create, 5},
        {"cryptoCipherSetAAD", js_cipher_set_aad, 3},
        {"cryptoCipherSetAuthTag", js_cipher_set_auth_tag, 2},
        {"cryptoCipherSetAutoPadding", js_cipher_set_auto_padding, 2},
        {"cryptoCipherUpdate", js_cipher_update, 2},
        {"cryptoCipherFinal", js_cipher_final, 1},
        {"cryptoCipherGetAuthTag", js_cipher_get_auth_tag, 1},
        {"cryptoCreateSecretKey", js_create_secret_key, 1},
        {"cryptoCreatePublicKey", js_create_public_key, 1},
        {"cryptoCreatePrivateKey", js_create_private_key, 1},
        {"cryptoKeyType", js_key_type, 1},
        {"cryptoKeyAsymmetricType", js_key_asymmetric_type, 1},
        {"cryptoKeySymmetricSize", js_key_symmetric_size, 1},
        {"cryptoKeyExport", js_key_export, 2},
        {"cryptoSign", js_sign, 3},
        {"cryptoVerify", js_verify, 4},
        {"cryptoRandomBytes", js_random_bytes, 1},
        {"cryptoRandomInt", js_random_int, 2},
        {"cryptoTimingSafeEqual", js_timing_safe_equal, 2},
        {"cryptoPbkdf2Sync", js_pbkdf2_sync, 5},
        {"cryptoHkdfSync", js_hkdf_sync, 5},
        {"cryptoGetHashes", js_get_hashes, 0},
        {"cryptoGetCiphers", js_get_ciphers, 0},
    };
    for (const auto& e : entries) {
        if (JS_DefinePropertyValueStr(ctx, native_obj, e.name,
                                      JS_NewCFunction(ctx, e.fn, e.name, e.argc), 0) < 0) {
            JS_FreeValue(ctx, holder);
            return false;
        }
    }
    JSValue scrypt_sync_fn = JS_NewCFunctionData(ctx, js_scrypt_sync, 7, 0, 1, &holder);
    JSValue pbkdf2_async_fn = JS_NewCFunctionData(ctx, js_pbkdf2_async, 6, 0, 1, &holder);
    JSValue scrypt_async_fn = JS_NewCFunctionData(ctx, js_scrypt_async, 8, 0, 1, &holder);
    JSValue hkdf_async_fn = JS_NewCFunctionData(ctx, js_hkdf_async, 6, 0, 1, &holder);
    JS_FreeValue(ctx, holder);
    if (JS_DefinePropertyValueStr(ctx, native_obj, "cryptoScryptSync", scrypt_sync_fn, 0) < 0 ||
        JS_DefinePropertyValueStr(ctx, native_obj, "cryptoPbkdf2Async", pbkdf2_async_fn, 0) < 0 ||
        JS_DefinePropertyValueStr(ctx, native_obj, "cryptoScryptAsync", scrypt_async_fn, 0) < 0 ||
        JS_DefinePropertyValueStr(ctx, native_obj, "cryptoHkdfAsync", hkdf_async_fn, 0) < 0) {
        return false;
    }
    return true;
}

} // namespace worker
} // namespace workerlet
