#include "host/json_codec.h"

#include "common/protocol.h"

#include <openssl/evp.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace workerlet::host {

bool is_valid_utf8(std::string_view text) {
    return workerlet::protocol::is_valid_utf8(reinterpret_cast<const uint8_t*>(text.data()),
                                              text.size());
}

namespace {

bool check_nesting_before_dom(std::string_view json, std::size_t max_nesting) {
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char ch : json) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
            continue;
        }
        if (ch == '{' || ch == '[') {
            ++depth;
            if (depth > max_nesting) {
                return false;
            }
        } else if (ch == '}' || ch == ']') {
            if (depth > 0) {
                --depth;
            }
        }
    }
    return true;
}

} // namespace

StrictJsonResult parse_strict_json(std::string_view json, std::size_t max_bytes,
                                   std::size_t max_nesting, bool allow_nul) {
    StrictJsonResult result;
    if (json.size() > max_bytes) {
        result.error = StrictJsonError::kTooLarge;
        result.message = "JSON document exceeds maximum byte limit";
        return result;
    }
    if (!is_valid_utf8(json)) {
        result.error = StrictJsonError::kInvalidUtf8;
        result.message = "JSON document is not valid UTF-8";
        return result;
    }
    if (!check_nesting_before_dom(json, max_nesting)) {
        result.error = StrictJsonError::kTooDeep;
        result.message = "JSON document exceeds maximum nesting depth";
        return result;
    }

    const std::size_t flags = static_cast<std::size_t>(JSON_REJECT_DUPLICATES) |
                              (allow_nul ? static_cast<std::size_t>(JSON_ALLOW_NUL) : 0U);
    json_error_t parse_error;
    UniqueJson root(json_loadb(json.data(), json.size(), flags, &parse_error));
    if (!root) {
        const enum json_error_code code = json_error_code(&parse_error);
        result.error = code == json_error_duplicate_key ? StrictJsonError::kDuplicateKey
                                                        : StrictJsonError::kInvalidSyntax;
        result.message = parse_error.text[0] != '\0' ? parse_error.text : "invalid JSON document";
        return result;
    }
    result.ok = true;
    result.root = std::move(root);
    return result;
}

std::string sha256_raw_hex(std::span<const std::uint8_t> bytes) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest, &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned int i = 0; i < digest_size; ++i) {
        result.push_back(kHex[digest[i] >> 4]);
        result.push_back(kHex[digest[i] & 0x0f]);
    }
    return result;
}

std::string sha256_hex(std::span<const std::uint8_t> bytes) {
    const std::string hex = sha256_raw_hex(bytes);
    if (hex.empty()) {
        return {};
    }
    return "sha256:" + hex;
}

} // namespace workerlet::host
