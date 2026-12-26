#ifndef WORKERLET_TESTS_ED25519_TEST_HELPERS_H
#define WORKERLET_TESTS_ED25519_TEST_HELPERS_H

#include <openssl/evp.h>

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace workerlet::test {

struct Ed25519Keypair {
    std::vector<std::uint8_t> private_key;
    std::vector<std::uint8_t> public_key;
};

inline bool ed25519_derive_keypair(std::span<const std::uint8_t> seed, Ed25519Keypair* out,
                                   std::string* error = nullptr) {
    if (out == nullptr || seed.size() != 32) {
        if (error != nullptr) {
            *error = "Ed25519 seed must be 32 bytes";
        }
        return false;
    }
    EVP_PKEY* pkey =
        EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    if (pkey == nullptr) {
        if (error != nullptr) {
            *error = "cannot create Ed25519 key";
        }
        return false;
    }
    std::vector<std::uint8_t> pub(32);
    std::size_t pub_size = pub.size();
    const bool ok = EVP_PKEY_get_raw_public_key(pkey, pub.data(), &pub_size) == 1 && pub_size == 32;
    EVP_PKEY_free(pkey);
    if (!ok) {
        if (error != nullptr) {
            *error = "cannot extract Ed25519 public key";
        }
        return false;
    }
    out->private_key.assign(seed.begin(), seed.end());
    out->public_key = std::move(pub);
    return true;
}

inline bool ed25519_sign(std::span<const std::uint8_t> private_key,
                         std::span<const std::uint8_t> message,
                         std::vector<std::uint8_t>* out_signature, std::string* error = nullptr) {
    if (out_signature == nullptr || private_key.size() != 32) {
        if (error != nullptr) {
            *error = "Ed25519 private key must be 32 bytes";
        }
        return false;
    }
    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, private_key.data(),
                                                  private_key.size());
    if (pkey == nullptr) {
        if (error != nullptr) {
            *error = "cannot recreate Ed25519 key";
        }
        return false;
    }
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr || EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, pkey) != 1) {
        if (ctx != nullptr) {
            EVP_MD_CTX_free(ctx);
        }
        EVP_PKEY_free(pkey);
        if (error != nullptr) {
            *error = "cannot init Ed25519 signing";
        }
        return false;
    }
    std::size_t sig_size = 64;
    if (EVP_DigestSign(ctx, nullptr, &sig_size, message.data(), message.size()) != 1) {
        EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(pkey);
        if (error != nullptr) {
            *error = "cannot size Ed25519 signature";
        }
        return false;
    }
    std::vector<std::uint8_t> sig(sig_size);
    if (EVP_DigestSign(ctx, sig.data(), &sig_size, message.data(), message.size()) != 1) {
        EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(pkey);
        if (error != nullptr) {
            *error = "cannot sign Ed25519 message";
        }
        return false;
    }
    sig.resize(sig_size);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    *out_signature = std::move(sig);
    return true;
}

} // namespace workerlet::test

#endif // WORKERLET_TESTS_ED25519_TEST_HELPERS_H
