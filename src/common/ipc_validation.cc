#include "common/win32_compat.h"

#include "common/ipc_validation.h"

#include "workerlet/runtime.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <limits>
#include <map>
#include <set>

#if defined(__linux__)
#include "common/linux_uapi_compat.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

bool reject(std::string* error, const char* message) {
    if (error) {
        *error = message;
    }
    return false;
}

bool contains_nul(const std::string& value) { return value.find('\0') != std::string::npos; }

void secure_wipe_bytes(std::vector<uint8_t>* buf) {
    if (!buf) {
        return;
    }
    for (size_t i = 0; i < buf->size(); ++i) {
        volatile uint8_t* p = &(*buf)[i];
        *p = 0;
    }
    std::vector<uint8_t>().swap(*buf);
}

void secure_wipe_binding_secrets(std::vector<workerlet::WorkerBindingSecret>* secrets) {
    if (!secrets) {
        return;
    }
    for (size_t i = 0; i < secrets->size(); ++i) {
        secure_wipe_bytes(&(*secrets)[i].value);
    }
    std::vector<workerlet::WorkerBindingSecret>().swap(*secrets);
}

struct BindingSecretsWipeGuard {
    explicit BindingSecretsWipeGuard(std::vector<workerlet::WorkerBindingSecret>* target)
        : secrets(target) {}
    ~BindingSecretsWipeGuard() {
        if (secrets) {
            secure_wipe_binding_secrets(secrets);
        }
    }
    void disarm() { secrets = NULL; }
    std::vector<workerlet::WorkerBindingSecret>* secrets;
};

// --- Binding v1 wire grammars (docs/design/bindings-v1.md §2/§4) ---

// Defined below; the binding blob parser precedes them in this file.
using workerlet::protocol::read_string16;
using workerlet::protocol::read_string32;
//
// The worker validates every LOAD_BINDING descriptor defensively even
// though the Host config layer (host/config.cc) already rejected it: the
// wire is the last trust boundary before Binding code. These grammars must
// stay in sync with the Host schema authority.

const size_t kMaxBindingDescriptorBytes = workerlet::kMaxBindingDescriptorBytes;
const size_t kMaxBindingSourceBytes = workerlet::kMaxBindingSourceBytes;
const size_t kMaxBindingConfigBytes = workerlet::kMaxBindingConfigBytes;
const size_t kMaxBindingSecrets = workerlet::kMaxBindingSecrets;
const size_t kMaxBindingSecretValueBytes = workerlet::kMaxBindingSecretValueBytes;
const size_t kMaxBindingModules = workerlet::kMaxBindingModules;
const size_t kMaxBindingEnvEntries = workerlet::kMaxBindingEnvEntries;
const size_t kMaxBindingStdioEntries = workerlet::kMaxBindingStdioEntries;
const size_t kMaxBindingPathBytes = workerlet::kMaxBindingPathBytes;

using workerlet::valid_binding_name;
using workerlet::valid_binding_secret_key;

bool valid_binding_path(const std::string& value) {
    if (value.empty() || value.size() > kMaxBindingPathBytes) {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x20 || ch == 0x7f) {
            return false;
        }
    }
    size_t start = 0;
#if defined(_WIN32)
    if (value[0] == '/') {
        if (value.size() == 1) {
            return true;
        }
        start = 1;
    } else if (value.size() >= 3 && value[0] >= 'A' && value[0] <= 'Z' && value[1] == ':' &&
               value[2] == '/') {
        if (value.find('\\') != std::string::npos) {
            return false;
        }
        if (value.size() == 3) {
            return true;
        }
        start = 3;
    } else {
        return false;
    }
#else
    if (value[0] != '/') {
        return false;
    }
    if (value.size() == 1) {
        return true;
    }
    start = 1;
#endif
    if (value[value.size() - 1] == '/') {
        return false;
    }
    while (start < value.size()) {
        const size_t slash = value.find('/', start);
        const size_t end = (slash == std::string::npos) ? value.size() : slash;
        const size_t len = end - start;
        if (len == 0 || (len == 1 && value[start] == '.') ||
            (len == 2 && value[start] == '.' && value[start + 1] == '.')) {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

bool valid_binding_env_name(const std::string& value) {
    if (value.empty() || value.size() > 256 || value.find('*') != std::string::npos) {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(value[0]);
    if (!(std::isalpha(first) || first == '_')) {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (!(std::isalnum(ch) || ch == '_')) {
            return false;
        }
    }
    return true;
}

bool valid_binding_stdio(const std::string& value) {
    return value == "stdin" || value == "stdout" || value == "stderr";
}

bool valid_binding_port(const std::string& port) {
    if (port.empty() || port.size() > 5 || port[0] == '0') {
        return false;
    }
    unsigned int value = 0;
    for (size_t i = 0; i < port.size(); ++i) {
        const char c = port[i];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<unsigned int>(c - '0');
    }
    return value >= 1 && value <= 65535;
}

bool valid_binding_hostname(const std::string& host) {
    size_t start = 0;
    if (host.size() >= 2 && host[0] == '*' && host[1] == '.') {
        start = 2;
    } else if (host.find('*') != std::string::npos) {
        return false;
    }
    if (start == host.size() || host.size() > 253) {
        return false;
    }
    for (size_t index = start; index <= host.size(); ++index) {
        if (index < host.size() && host[index] != '.') {
            continue;
        }
        const size_t label_size = index - start;
        if (label_size == 0 || label_size > 63 || host[start] == '-' || host[index - 1] == '-') {
            return false;
        }
        for (size_t label_index = start; label_index < index; ++label_index) {
            const unsigned char ch = static_cast<unsigned char>(host[label_index]);
            if (!(std::isalnum(ch) || ch == '-')) {
                return false;
            }
        }
        start = index + 1;
    }
    return true;
}

bool valid_binding_numeric_host(const std::string& host) {
    const size_t slash = host.find('/');
    const std::string address = host.substr(0, slash);
    if (slash != std::string::npos) {
        unsigned int prefix = 0;
        const std::string prefix_text = host.substr(slash + 1);
        if (prefix_text.empty()) {
            return false;
        }
        for (size_t i = 0; i < prefix_text.size(); ++i) {
            const char c = prefix_text[i];
            if (c < '0' || c > '9') {
                return false;
            }
            prefix = prefix * 10 + static_cast<unsigned int>(c - '0');
            if (prefix > 32) {
                return false;
            }
        }
    }
    struct in_addr parsed;
    return inet_pton(AF_INET, address.c_str(), &parsed) == 1;
}

bool valid_binding_host(const std::string& host) {
    if (host.empty()) {
        return false;
    }
    if (host == "*") {
        return true;
    }
    bool numeric = true;
    for (size_t i = 0; i < host.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(host[i]);
        if (!(std::isdigit(ch) || ch == '.' || ch == '/')) {
            numeric = false;
            break;
        }
    }
    if (numeric) {
        return valid_binding_numeric_host(host);
    }
    return valid_binding_hostname(host);
}

bool valid_binding_net_target(const std::string& target) {
    if (target.empty()) {
        return false;
    }
    if (target[0] == '[') {
        const size_t close = target.find(']');
        if (close == std::string::npos || close + 1 >= target.size() || target[close + 1] != ':') {
            return false;
        }
        const std::string inner = target.substr(1, close - 1);
        const size_t slash = inner.find('/');
        struct in6_addr parsed;
        if (inet_pton(AF_INET6, inner.substr(0, slash).c_str(), &parsed) != 1) {
            return false;
        }
        if (slash != std::string::npos) {
            if (slash + 1 == inner.size()) {
                return false;
            }
            unsigned int prefix = 0;
            for (size_t i = slash + 1; i < inner.size(); ++i) {
                const char c = inner[i];
                if (c < '0' || c > '9') {
                    return false;
                }
                prefix = prefix * 10 + static_cast<unsigned int>(c - '0');
                if (prefix > 128) {
                    return false;
                }
            }
        }
        return valid_binding_port(target.substr(close + 2));
    }
    const size_t colon = target.find(':');
    if (colon == std::string::npos || target.find(':', colon + 1) != std::string::npos) {
        return false;
    }
    return valid_binding_host(target.substr(0, colon)) &&
           valid_binding_port(target.substr(colon + 1));
}

// u32 count followed by count x string16 items, each validated, non-empty
// of duplicates. Error text is static and never contains item content.
typedef bool (*BindingItemCheck)(const std::string&);

bool read_binding_list(const uint8_t** cursor, const uint8_t* end, std::vector<std::string>* out,
                       size_t max_items, BindingItemCheck check, const char* error_label,
                       std::string* error) {
    uint32_t count = 0;
    if (!workerlet::protocol::read_u32(cursor, end, &count) || count > max_items) {
        return reject(error, "invalid binding list count");
    }
    out->clear();
    for (uint32_t i = 0; i < count; ++i) {
        std::string item;
        if (!read_string16(cursor, end, &item) || contains_nul(item) || !check(item) ||
            std::find(out->begin(), out->end(), item) != out->end()) {
            return reject(error, (std::string("invalid binding ") + error_label).c_str());
        }
        out->push_back(item);
    }
    return true;
}

struct BindingConfigJsonParser {
    const std::string& s;
    size_t pos;
    size_t depth;

    explicit BindingConfigJsonParser(const std::string& input) : s(input), pos(0), depth(0) {}

    void skip_ws() {
        while (pos < s.size()) {
            const char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos;
            } else {
                break;
            }
        }
    }

    static bool hex4(const char* p, uint16_t* out) {
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = p[i];
            int d = -1;
            if (c >= '0' && c <= '9')
                d = c - '0';
            else if (c >= 'a' && c <= 'f')
                d = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F')
                d = 10 + (c - 'A');
            else
                return false;
            v = static_cast<uint16_t>((v << 4) | static_cast<uint16_t>(d));
        }
        *out = v;
        return true;
    }

    bool parse_string() {
        if (pos >= s.size() || s[pos] != '"') {
            return false;
        }
        ++pos;
        while (pos < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[pos++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20u) {
                return false;
            }
            if (c == '\\') {
                if (pos >= s.size()) {
                    return false;
                }
                const char esc = s[pos++];
                switch (esc) {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u': {
                    if (s.size() - pos < 4) {
                        return false;
                    }
                    uint16_t cp = 0;
                    if (!hex4(&s[pos], &cp) || cp == 0) {
                        return false;
                    }
                    pos += 4;
                    if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        return false; // unpaired low surrogate
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (s.size() - pos < 6 || s[pos] != '\\' || s[pos + 1] != 'u') {
                            return false; // unpaired high surrogate
                        }
                        uint16_t low = 0;
                        if (!hex4(&s[pos + 2], &low) || low < 0xDC00u || low > 0xDFFFu) {
                            return false;
                        }
                        pos += 6;
                    }
                    break;
                }
                default:
                    return false;
                }
            }
        }
        return false;
    }

    bool parse_number() {
        const size_t start = pos;
        bool negative = false;
        if (pos < s.size() && s[pos] == '-') {
            negative = true;
            ++pos;
        }
        if (pos >= s.size()) {
            return false;
        }
        const size_t int_start = pos;
        if (s[pos] == '0') {
            ++pos;
            if (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                return false;
            }
        } else if (s[pos] >= '1' && s[pos] <= '9') {
            ++pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                ++pos;
            }
        } else {
            return false;
        }
        const size_t int_end = pos;
        bool is_float = false;
        if (pos < s.size() && s[pos] == '.') {
            is_float = true;
            ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') {
                return false;
            }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                ++pos;
            }
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            is_float = true;
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
                ++pos;
            }
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') {
                return false;
            }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                ++pos;
            }
        }
        if (pos == start) {
            return false;
        }
        if (!is_float) {
            (void)negative;
            static const uint64_t kMaxSafeInt = UINT64_C(9007199254740991);
            uint64_t mag = 0;
            for (size_t i = int_start; i < int_end; ++i) {
                const uint64_t d = static_cast<uint64_t>(s[i] - '0');
                if (mag > (kMaxSafeInt - d) / UINT64_C(10)) {
                    return false;
                }
                mag = mag * UINT64_C(10) + d;
            }
        }
        return true;
    }

    bool parse_value() {
        skip_ws();
        if (pos >= s.size()) {
            return false;
        }
        const char c = s[pos];
        if (c == '{') {
            if (++depth > 64) {
                return false;
            }
            ++pos;
            skip_ws();
            if (pos < s.size() && s[pos] == '}') {
                ++pos;
                --depth;
                return true;
            }
            for (;;) {
                skip_ws();
                if (!parse_string()) {
                    return false;
                }
                skip_ws();
                if (pos >= s.size() || s[pos] != ':') {
                    return false;
                }
                ++pos;
                if (!parse_value()) {
                    return false;
                }
                skip_ws();
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    --depth;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            if (++depth > 64) {
                return false;
            }
            ++pos;
            skip_ws();
            if (pos < s.size() && s[pos] == ']') {
                ++pos;
                --depth;
                return true;
            }
            for (;;) {
                if (!parse_value()) {
                    return false;
                }
                skip_ws();
                if (pos < s.size() && s[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    --depth;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            return parse_string();
        }
        if (c == 't') {
            if (s.size() - pos >= 4 && s.compare(pos, 4, "true") == 0) {
                pos += 4;
                return true;
            }
            return false;
        }
        if (c == 'f') {
            if (s.size() - pos >= 5 && s.compare(pos, 5, "false") == 0) {
                pos += 5;
                return true;
            }
            return false;
        }
        if (c == 'n') {
            if (s.size() - pos >= 4 && s.compare(pos, 4, "null") == 0) {
                pos += 4;
                return true;
            }
            return false;
        }
        return parse_number();
    }
};

bool valid_binding_config_json(const std::string& json) {
    if (json.empty() || !workerlet::protocol::is_valid_utf8(
                            reinterpret_cast<const uint8_t*>(json.data()), json.size())) {
        return false;
    }
    BindingConfigJsonParser parser(json);
    if (!parser.parse_value()) {
        return false;
    }
    parser.skip_ws();
    return parser.pos == json.size();
}

bool parse_binding_blob(const std::vector<uint8_t>& blob, workerlet::WorkerBindingDescriptor* out,
                        std::string* error) {
    if (blob.size() < sizeof(uint32_t)) {
        return reject(error, "invalid binding descriptor length");
    }
    const uint8_t* cursor = &blob[0];
    const uint8_t* end = cursor + blob.size();
    uint32_t descriptor_size = 0;
    if (!workerlet::protocol::read_u32(&cursor, end, &descriptor_size) || descriptor_size == 0 ||
        descriptor_size > kMaxBindingDescriptorBytes ||
        static_cast<uint64_t>(descriptor_size) > static_cast<uint64_t>(end - cursor)) {
        return reject(error, "invalid binding descriptor length");
    }
    const uint8_t* descriptor_end = cursor + descriptor_size;
    const uint8_t* source_begin = descriptor_end;

    workerlet::WorkerBindingDescriptor decoded;
    BindingSecretsWipeGuard wipe_guard(&decoded.secrets);
    if (!read_string16(&cursor, descriptor_end, &decoded.name) || contains_nul(decoded.name) ||
        !valid_binding_name(decoded.name)) {
        return reject(error, "invalid binding name");
    }
    if (!read_string32(&cursor, descriptor_end, &decoded.config_json) ||
        contains_nul(decoded.config_json) || decoded.config_json.size() > kMaxBindingConfigBytes ||
        !valid_binding_config_json(decoded.config_json)) {
        return reject(error, "invalid binding config");
    }

    uint32_t secret_count = 0;
    if (!workerlet::protocol::read_u32(&cursor, descriptor_end, &secret_count) ||
        secret_count > kMaxBindingSecrets) {
        return reject(error, "invalid binding secret count");
    }
    for (uint32_t i = 0; i < secret_count; ++i) {
        workerlet::WorkerBindingSecret secret;
        if (!read_string16(&cursor, descriptor_end, &secret.key) || contains_nul(secret.key) ||
            !valid_binding_secret_key(secret.key) ||
            std::any_of(decoded.secrets.begin(), decoded.secrets.end(),
                        [&secret](const workerlet::WorkerBindingSecret& existing) {
                            return existing.key == secret.key;
                        })) {
            return reject(error, "invalid binding secret key");
        }
        uint32_t value_size = 0;
        if (!workerlet::protocol::read_u32(&cursor, descriptor_end, &value_size) ||
            value_size > kMaxBindingSecretValueBytes ||
            static_cast<uint64_t>(value_size) > static_cast<uint64_t>(descriptor_end - cursor)) {
            return reject(error, "invalid binding secret value");
        }
        secret.value.assign(cursor, cursor + value_size);
        cursor += value_size;
        decoded.secrets.push_back(std::move(secret));
    }

    if (!read_binding_list(&cursor, descriptor_end, &decoded.profiles, 6,
                           workerlet::binding_profile_known, "sandbox profile", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.modules, kMaxBindingModules,
                           workerlet::binding_module_known, "module", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.net_rules, workerlet::kMaxBindingRules,
                           valid_binding_net_target, "net target", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.fs_read, workerlet::kMaxBindingRules,
                           valid_binding_path, "fs read path", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.fs_write, workerlet::kMaxBindingRules,
                           valid_binding_path, "fs write path", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.env, kMaxBindingEnvEntries,
                           valid_binding_env_name, "environment name", error) ||
        !read_binding_list(&cursor, descriptor_end, &decoded.stdio, kMaxBindingStdioEntries,
                           valid_binding_stdio, "stdio stream", error)) {
        return false;
    }
    if (cursor != descriptor_end) {
        return reject(error, "binding descriptor has trailing bytes");
    }

    const size_t source_size = static_cast<size_t>(end - source_begin);
    if (source_size > kMaxBindingSourceBytes) {
        return reject(error, "binding source exceeds the size limit");
    }
    decoded.source.assign(source_begin, end);
    wipe_guard.disarm();
    *out = std::move(decoded);
    return true;
}

struct WireEgressPolicy {
    WireEgressPolicy() : default_action(WORKERLET_EGRESS_DENY) {}

    workerlet_egress_action default_action;
    std::vector<std::string> targets;
    std::vector<workerlet_egress_rule> rules;
};

bool decode_wire_egress(const uint8_t** cursor, const uint8_t* end, WireEgressPolicy* decoded,
                        std::string* error) {
    uint32_t default_action = 0;
    uint32_t rule_count = 0;
    if (!decoded || !workerlet::protocol::read_u32(cursor, end, &default_action) ||
        !workerlet::protocol::read_u32(cursor, end, &rule_count) ||
        default_action > WORKERLET_EGRESS_ALLOW || rule_count > 256) {
        return reject(error, "invalid HELLO egress header");
    }

    WireEgressPolicy candidate;
    candidate.default_action = static_cast<workerlet_egress_action>(default_action);
    candidate.targets.resize(rule_count);
    candidate.rules.resize(rule_count);
    for (uint32_t index = 0; index < rule_count; ++index) {
        uint32_t action = 0;
        workerlet_egress_rule_init(&candidate.rules[index]);
        if (!workerlet::protocol::read_u32(cursor, end, &action) ||
            !workerlet::protocol::read_u16(cursor, end, &candidate.rules[index].port_start) ||
            !workerlet::protocol::read_u16(cursor, end, &candidate.rules[index].port_end) ||
            !workerlet::protocol::read_u32(cursor, end, &candidate.rules[index].rule_id) ||
            !read_string16(cursor, end, &candidate.targets[index]) ||
            action > WORKERLET_EGRESS_ALLOW || contains_nul(candidate.targets[index])) {
            return reject(error, "invalid HELLO egress rule");
        }
        candidate.rules[index].action = static_cast<workerlet_egress_action>(action);
        candidate.rules[index].target = candidate.targets[index].c_str();
    }
    *decoded = candidate;
    /*
     * std::vector copy above preserves strings but not their c_str pointers.
     * Rebind every public descriptor to the committed storage.
     */
    for (uint32_t index = 0; index < rule_count; ++index) {
        decoded->rules[index].target = decoded->targets[index].c_str();
    }
    return true;
}

bool configure_wire_egress(const WireEgressPolicy& wire, workerlet::EgressPolicy* policy,
                           std::string* error) {
    workerlet_egress_policy descriptor;
    workerlet_egress_policy_init(&descriptor);
    descriptor.default_action = wire.default_action;
    descriptor.rules = wire.rules.empty() ? NULL : &wire.rules[0];
    descriptor.rule_count = static_cast<uint32_t>(wire.rules.size());
    if (!policy->configure(&descriptor, error)) {
        return reject(error, "invalid HELLO egress policy");
    }
    return true;
}

bool decode_wire_capability(const uint8_t** cursor, const uint8_t* end,
                            workerlet::CapabilityPolicy* output, bool allow_injected_env,
                            std::string* error) {
    uint32_t version = 0;
    std::string application_identity;
    uint16_t module_count = 0;
    if (!output || !workerlet::protocol::read_u32(cursor, end, &version) ||
        !read_string16(cursor, end, &application_identity) || contains_nul(application_identity) ||
        !workerlet::protocol::read_u16(cursor, end, &module_count) || module_count > 64) {
        return reject(error, "invalid HELLO capability header");
    }

    std::vector<std::string> modules(module_count);
    std::vector<const char*> module_pointers(module_count);
    for (uint16_t index = 0; index < module_count; ++index) {
        if (!read_string16(cursor, end, &modules[index]) || contains_nul(modules[index])) {
            return reject(error, "invalid HELLO allowed module");
        }
        module_pointers[index] = modules[index].c_str();
    }

    uint16_t rule_count = 0;
    if (!workerlet::protocol::read_u16(cursor, end, &rule_count) || rule_count > 256) {
        return reject(error, "invalid HELLO permission header");
    }
    std::vector<std::string> resources(rule_count);
    std::vector<workerlet_permission_rule> rules(rule_count);
    for (uint16_t index = 0; index < rule_count; ++index) {
        uint32_t action = 0;
        uint32_t permission = 0;
        workerlet_permission_rule_init(&rules[index]);
        if (!workerlet::protocol::read_u32(cursor, end, &action) ||
            !workerlet::protocol::read_u32(cursor, end, &permission) ||
            !workerlet::protocol::read_u32(cursor, end, &rules[index].rule_id) ||
            !read_string16(cursor, end, &resources[index]) || action > WORKERLET_PERMISSION_ALLOW ||
            permission < WORKERLET_PERMISSION_READ || permission > WORKERLET_PERMISSION_ENGINE ||
            permission == WORKERLET_PERMISSION_NET || contains_nul(resources[index])) {
            return reject(error, "invalid HELLO permission rule");
        }
        rules[index].action = static_cast<workerlet_permission_action>(action);
        rules[index].permission = static_cast<workerlet_permission_name>(permission);
        rules[index].resource = resources[index].empty() ? NULL : resources[index].c_str();
    }

    WireEgressPolicy net;
    if (!decode_wire_egress(cursor, end, &net, error)) {
        return false;
    }
    uint16_t env_entry_count = 0;
    if (!workerlet::protocol::read_u16(cursor, end, &env_entry_count) || env_entry_count > 256) {
        return reject(error, "invalid HELLO environment snapshot header");
    }
    std::vector<std::string> env_names(env_entry_count);
    std::vector<std::string> env_values(env_entry_count);
    std::vector<workerlet_env_entry> env_entries(env_entry_count);
    for (uint16_t index = 0; index < env_entry_count; ++index) {
        workerlet_env_entry_init(&env_entries[index]);
        if (!read_string16(cursor, end, &env_names[index]) ||
            !read_string16(cursor, end, &env_values[index]) || contains_nul(env_names[index]) ||
            contains_nul(env_values[index])) {
            return reject(error, "invalid HELLO environment snapshot entry");
        }
        env_entries[index].name = env_names[index].c_str();
        env_entries[index].value = env_values[index].c_str();
    }
    if (version == 0) {
        if (!application_identity.empty() || !modules.empty() || !rules.empty() ||
            net.default_action != WORKERLET_EGRESS_DENY || !net.rules.empty() ||
            !env_entries.empty()) {
            return reject(error, "disabled HELLO capability policy has data");
        }
        if (!output->configure(NULL, error)) {
            return reject(error, "invalid disabled HELLO capability policy");
        }
        return true;
    }
    if (version != WORKERLET_CAPABILITY_POLICY_VERSION) {
        return reject(error, "unknown HELLO capability policy version");
    }

    workerlet_egress_policy net_descriptor;
    workerlet_egress_policy_init(&net_descriptor);
    net_descriptor.default_action = net.default_action;
    net_descriptor.rules = net.rules.empty() ? NULL : &net.rules[0];
    net_descriptor.rule_count = static_cast<uint32_t>(net.rules.size());

    workerlet_capability_policy descriptor;
    workerlet_capability_policy_init(&descriptor);
    descriptor.version = version;
    descriptor.application_identity =
        application_identity.empty() ? NULL : application_identity.c_str();
    descriptor.allowed_modules = module_pointers.empty() ? NULL : &module_pointers[0];
    descriptor.allowed_module_count = module_count;
    descriptor.rules = rules.empty() ? NULL : &rules[0];
    descriptor.rule_count = rule_count;
    descriptor.net_policy = &net_descriptor;
    descriptor.env_entries = env_entries.empty() ? NULL : &env_entries[0];
    descriptor.env_entry_count = env_entry_count;
    if (!output->configure(&descriptor, error, allow_injected_env)) {
        return reject(error, "invalid HELLO capability policy");
    }
    return true;
}

} // namespace

namespace workerlet {

bool decode_hello(const workerlet::protocol::Frame& frame, workerlet::WorkerStartupConfig* output,
                  std::string* error) {
    if (!output || frame.type != workerlet::protocol::kHello ||
        frame.version != workerlet::protocol::kVersion || frame.flags != 0 ||
        frame.request_id != 0 ||
        frame.payload.size() < workerlet::protocol::kHelloFixedPayloadSize ||
        frame.payload.size() > workerlet::protocol::kMaxPayloadSize) {
        return reject(error, "invalid HELLO frame");
    }

    workerlet::WorkerStartupConfig decoded;
    const uint8_t* cursor = &frame.payload[0];
    const uint8_t* end = cursor + frame.payload.size();
    uint32_t abi = 0;
    uint8_t strict = 0;
    if (!workerlet::protocol::read_u32(&cursor, end, &abi) || abi != WORKERLET_ABI_VERSION ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.js_heap_limit) ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.process_memory_limit) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.file_descriptor_limit) ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.timeout_ms) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.js_stack_size) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.max_inflight) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.initial_window) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.max_header_bytes) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.max_queued_bytes) || cursor == end) {
        return reject(error, "truncated HELLO fixed fields");
    }
    strict = *cursor++;
    decoded.strict_sandbox = strict != 0;
    if (!workerlet::protocol::read_u32(&cursor, end, &decoded.sandbox_required_features) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.preinstalled_sandbox_features)) {
        return reject(error, "truncated HELLO sandbox fields");
    }

    uint16_t ca_size = 0;
    if (!workerlet::protocol::read_u16(&cursor, end, &ca_size) || ca_size > 4096 ||
        static_cast<size_t>(end - cursor) < static_cast<size_t>(ca_size) + 43) {
        return reject(error, "invalid HELLO CA path");
    }
    decoded.tls_ca_bundle_path.assign(reinterpret_cast<const char*>(cursor), ca_size);
    cursor += ca_size;
    if (contains_nul(decoded.tls_ca_bundle_path) ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.max_fetch_request_body_bytes) ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.max_fetch_response_body_bytes)) {
        return reject(error, "invalid HELLO Fetch controls");
    }

    WireEgressPolicy legacy_egress;
    if (!decode_wire_egress(&cursor, end, &legacy_egress, error) || cursor == end) {
        return reject(error, "invalid HELLO legacy egress state");
    }
    // Amended §1.2 (v4.1) & module-worker-runtime.md §5.2: the v4 Hello payload is
    // [startup fields][optional A2 limits extension (52 B)][optional Module Worker extension]
    // [8-byte capability tail]. Read the 8-byte tail first so capability-gated decoding
    // (such as allow_injected_env for kCapModuleWorker) runs against validated bits.
    if (static_cast<size_t>(end - cursor) < workerlet::protocol::kHelloV4TailSize) {
        return reject(error, "invalid hello capabilities");
    }
    const uint8_t* extensions_end = end - workerlet::protocol::kHelloV4TailSize;
    const uint8_t* tail = extensions_end;
    uint32_t capabilities = 0;
    uint32_t reserved = 0;
    if (!workerlet::protocol::read_u32(&tail, end, &capabilities) ||
        !workerlet::protocol::read_u32(&tail, end, &reserved) || reserved != 0 || tail != end ||
        (capabilities & ~workerlet::protocol::kCapabilitiesKnownMask) != 0 ||
        !workerlet::protocol::capabilities_satisfy_closure(capabilities)) {
        return reject(error, "invalid hello capabilities");
    }
    const bool allow_injected_env = (capabilities & (workerlet::protocol::kCapModuleWorker |
                                                     workerlet::protocol::kCapNodejsCompat)) != 0;

    const uint8_t legacy_egress_configured = *cursor++;
    if (legacy_egress_configured > 1 ||
        (!legacy_egress_configured &&
         (legacy_egress.default_action != WORKERLET_EGRESS_DENY || !legacy_egress.rules.empty())) ||
        !configure_wire_egress(legacy_egress, &decoded.egress_policy, error) ||
        !decode_wire_capability(&cursor, extensions_end, &decoded.capability_policy,
                                allow_injected_env, error)) {
        return false;
    }
    decoded.legacy_egress_configured = legacy_egress_configured != 0;

    if ((capabilities & workerlet::protocol::kCapChannelLayoutA2) != 0) {
        if (static_cast<size_t>(extensions_end - cursor) <
                workerlet::protocol::kHelloA2ExtensionTotalSize ||
            !workerlet::protocol::decode_hello_a2_extension(
                cursor, workerlet::protocol::kHelloA2ExtensionTotalSize, &decoded.channel_limits,
                error)) {
            return reject(error, "invalid hello extension");
        }
        cursor += workerlet::protocol::kHelloA2ExtensionTotalSize;
        decoded.channel_limits_present = true;
    }
    if ((capabilities & workerlet::protocol::kCapModuleWorker) != 0) {
        size_t consumed = 0;
        if (extensions_end <= cursor || !workerlet::protocol::decode_hello_module_worker_extension(
                                            cursor, static_cast<size_t>(extensions_end - cursor),
                                            &decoded.module_worker, &consumed, error)) {
            return reject(error, "invalid module worker hello extension");
        }
        cursor += consumed;
        decoded.module_worker_present = true;
    }
    if ((capabilities & workerlet::protocol::kCapWorkerMemory) != 0 &&
        (!workerlet::protocol::read_u64(&cursor, extensions_end, &decoded.worker_memory_budget) ||
         decoded.worker_memory_budget == UINT64_MAX)) {
        return reject(error, "invalid worker memory budget");
    }
    decoded.host_capabilities = capabilities;
    decoded.nodejs_compat_enabled = (capabilities & workerlet::protocol::kCapNodejsCompat) != 0;
    decoded.service_worker_syntax_enabled =
        (capabilities & workerlet::protocol::kCapServiceWorker) != 0;
    if (cursor == extensions_end) {
        cursor = end;
    }
    if (cursor != end) {
        return reject(error, "trailing HELLO payload");
    }

    const uint64_t max_safe_js_integer = UINT64_C(9007199254740991);
    const bool valid =
        strict <= 1 &&
        decoded.js_heap_limit <= static_cast<uint64_t>(std::numeric_limits<int>::max()) &&
        decoded.timeout_ms != 0 && decoded.js_stack_size != 0 && decoded.max_inflight != 0 &&
        decoded.initial_window != 0 && decoded.max_header_bytes >= 8 &&
        decoded.max_header_bytes <= workerlet::protocol::kMaxPayloadSize &&
        decoded.max_queued_bytes >=
            (decoded.module_worker_present
                 ? static_cast<uint32_t>(4096u)
                 : static_cast<uint32_t>(workerlet::protocol::kHeaderSize +
                                         workerlet::protocol::kHelloFixedPayloadSize)) &&
        decoded.max_queued_bytes <= workerlet::protocol::kMaxBufferedBytes &&
        frame.payload.size() <= decoded.max_queued_bytes - workerlet::protocol::kHeaderSize &&
        decoded.file_descriptor_limit >= 4 &&
        decoded.max_fetch_request_body_bytes <= max_safe_js_integer &&
        decoded.max_fetch_response_body_bytes <= max_safe_js_integer &&
        (decoded.sandbox_required_features & ~platform_valid_sandbox_feature_mask()) == 0 &&
        (decoded.preinstalled_sandbox_features & ~platform_preinstalled_sandbox_feature_mask()) ==
            0 &&
        (decoded.preinstalled_sandbox_features & ~decoded.sandbox_required_features) == 0 &&
        (decoded.strict_sandbox ||
         (decoded.sandbox_required_features == 0 && decoded.preinstalled_sandbox_features == 0)) &&
        (!decoded.strict_sandbox ||
         (decoded.sandbox_required_features &
          platform_strict_base_features(
              (decoded.host_capabilities & workerlet::protocol::kCapInspector) != 0)) ==
             platform_strict_base_features(
                 (decoded.host_capabilities & workerlet::protocol::kCapInspector) != 0)) &&
        (!decoded.process_memory_limit || decoded.process_memory_limit >= decoded.js_heap_limit);
    if (!valid) {
        return reject(error, "invalid HELLO configuration");
    }
    *output = decoded;
    return true;
}

} // namespace workerlet

namespace workerlet {

// [a-z][a-z0-9-]{0,62}, 1..63 bytes.
bool valid_binding_name(const std::string& value) {
    if (value.empty() || value.size() > 63 || value[0] < 'a' || value[0] > 'z') {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) {
            return false;
        }
    }
    return true;
}

// [A-Za-z0-9._-], no empty component, 1..256 bytes (pure ASCII).
bool valid_binding_secret_key(const std::string& value) {
    if (value.empty() || value.size() > 256 || value[0] == '.' || value[value.size() - 1] == '.' ||
        value.find("..") != std::string::npos) {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        const bool alnum =
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        if (!(alnum || ch == '.' || ch == '_' || ch == '-')) {
            return false;
        }
    }
    return true;
}

WorkerStartupConfig::WorkerStartupConfig()
    : js_stack_size(1024u * 1024u), max_inflight(128), initial_window(256u * 1024u),
      max_header_bytes(64u * 1024u), max_queued_bytes(4u * 1024u * 1024u),
      file_descriptor_limit(64), timeout_ms(30000), strict_sandbox(false),
      sandbox_required_features(0), preinstalled_sandbox_features(0),
      js_heap_limit(64u * 1024u * 1024u), process_memory_limit(256u * 1024u * 1024u),
      max_fetch_request_body_bytes(0), max_fetch_response_body_bytes(0),
      legacy_egress_configured(false) {}

WorkerStartupState::WorkerStartupState()
    : hello_received_(false), bundle_started_(false), bundle_complete_(false),
      bundle_is_trusted_bytecode_(false), bundle_name_("workerlet:app/main") {}

WorkerStartupState::~WorkerStartupState() { clear_sensitive_and_release(); }

bool WorkerStartupState::consume(const protocol::Frame& frame, std::string* error) {
    if (error) {
        error->clear();
    }
    if (!hello_received_) {
        WorkerStartupConfig decoded;
        if (!decode_hello(frame, &decoded, error)) {
            return false;
        }
        config_ = decoded;
        hello_received_ = true;
        return true;
    }
    const bool inspector_negotiated = (config_.host_capabilities & protocol::kCapInspector) != 0;
    if (frame.type == protocol::kInspectorConfig) {
        if (!inspector_negotiated || inspector_config_received_ || binding_inflight_ ||
            !bindings_.empty() || bundle_started_ || frame.request_id != 0 || frame.flags != 0) {
            return reject(error, "invalid inspector config frame sequence");
        }
        protocol::InspectorConfigPayload cfg;
        if (!protocol::decode_inspector_config(frame.payload.empty() ? nullptr
                                                                     : frame.payload.data(),
                                               frame.payload.size(), &cfg, error)) {
            return false;
        }
        inspector_config_ = cfg;
        inspector_config_received_ = true;
        return true;
    }
    if (inspector_negotiated && !inspector_config_received_) {
        return reject(error, "inspector config required before loading bindings or bundle");
    }
    if (frame.type == protocol::kLoadBinding) {
        return consume_load_binding(frame, error);
    }
    if (frame.type != protocol::kLoadBundle || frame.request_id != 0 ||
        (frame.flags & ~(protocol::kFlagStart | protocol::kFlagEnd | protocol::kFlagBundleName |
                         protocol::kFlagTrustedBytecode)) != 0 ||
        ((frame.flags & protocol::kFlagBundleName) != 0 &&
         (frame.flags & protocol::kFlagStart) == 0) ||
        ((frame.flags & protocol::kFlagTrustedBytecode) != 0 &&
         (frame.flags & protocol::kFlagStart) == 0) ||
        bundle_complete_ ||
        // The bundle seals the binding list; it also cannot interleave a
        // binding sequence in flight.
        binding_inflight_) {
        if (binding_inflight_) {
            secure_wipe_bytes(&binding_blob_);
            binding_inflight_ = false;
        }
        return reject(error, "invalid startup frame sequence");
    }

    const bool starts = (frame.flags & protocol::kFlagStart) != 0;
    if ((starts && bundle_started_) || (!starts && !bundle_started_)) {
        return reject(error, "invalid bundle start sequence");
    }
    size_t payload_offset = 0;
    std::string new_name = bundle_name_;
    if ((frame.flags & protocol::kFlagBundleName) != 0) {
        if (frame.payload.size() < sizeof(uint16_t)) {
            return reject(error, "truncated bundle name");
        }
        const uint8_t* cursor = &frame.payload[0];
        const uint8_t* end = cursor + frame.payload.size();
        uint16_t name_size = 0;
        if (!protocol::read_u16(&cursor, end, &name_size) || name_size == 0 || name_size > 4096 ||
            static_cast<size_t>(end - cursor) < name_size) {
            return reject(error, "invalid bundle name");
        }
        new_name.assign(reinterpret_cast<const char*>(cursor), name_size);
        if (contains_nul(new_name)) {
            return reject(error, "NUL in bundle name");
        }
        cursor += name_size;
        payload_offset = static_cast<size_t>(cursor - &frame.payload[0]);
    }
    const size_t payload_size = frame.payload.size() - payload_offset;
    if (bundle_.size() > kMaxStartupBundleBytes ||
        payload_size > kMaxStartupBundleBytes - bundle_.size()) {
        return reject(error, "bundle buffer limit exceeded");
    }

    if (starts) {
        if (config_.module_worker_present) {
            std::set<std::string> loaded_binding_ids;
            for (const WorkerBindingDescriptor& desc : bindings_) {
                loaded_binding_ids.insert(desc.name);
            }
            std::map<std::string, std::string> alias_by_id;
            for (const std::pair<std::string, std::string>& entry :
                 config_.module_worker.binding_env_entries) {
                if (loaded_binding_ids.find(entry.first) == loaded_binding_ids.end()) {
                    return reject(error,
                                  "module worker binding env alias references unknown binding");
                }
                alias_by_id[entry.first] = entry.second;
            }
            std::set<std::string> used_env_names;
            for (const std::pair<std::string, std::string>& env_entry :
                 config_.capability_policy.env_entries()) {
                if (env_entry.first == "__proto__" ||
                    !used_env_names.insert(env_entry.first).second) {
                    const std::string msg = "env/binding name collision: " + env_entry.first;
                    return reject(error, msg.c_str());
                }
            }
            for (const WorkerBindingDescriptor& desc : bindings_) {
                const auto it = alias_by_id.find(desc.name);
                const std::string& effective_name =
                    it != alias_by_id.end() ? it->second : desc.name;
                if (effective_name == "__proto__" ||
                    !used_env_names.insert(effective_name).second) {
                    const std::string msg = "env/binding name collision: " + effective_name;
                    return reject(error, msg.c_str());
                }
            }
        }
        bundle_started_ = true;
        bundle_name_ = new_name;
        bundle_is_trusted_bytecode_ = (frame.flags & protocol::kFlagTrustedBytecode) != 0;
        if ((frame.flags & protocol::kFlagEnd) != 0 && !bundle_is_trusted_bytecode_) {
            bundle_.reserve(payload_size + 1);
        }
    }
    bundle_.insert(bundle_.end(), frame.payload.begin() + static_cast<ptrdiff_t>(payload_offset),
                   frame.payload.end());
    if ((frame.flags & protocol::kFlagEnd) != 0) {
        bundle_complete_ = true;
    }
    return true;
}

bool WorkerStartupState::consume_load_binding(const protocol::Frame& frame, std::string* error) {
    if (frame.request_id != 0 ||
        (frame.flags & ~(protocol::kFlagStart | protocol::kFlagEnd)) != 0) {
        secure_wipe_bytes(&binding_blob_);
        binding_inflight_ = false;
        return reject(error, "invalid binding frame flags");
    }
    const bool starts = (frame.flags & protocol::kFlagStart) != 0;
    if (starts) {
        if (bundle_started_ || binding_inflight_) {
            secure_wipe_bytes(&binding_blob_);
            binding_inflight_ = false;
            return reject(error, "invalid binding start sequence");
        }
    } else if (!binding_inflight_) {
        return reject(error, "invalid binding continuation sequence");
    }
    if (binding_blob_.size() > kMaxStartupBindingBytes ||
        frame.payload.size() > kMaxStartupBindingBytes - binding_blob_.size()) {
        secure_wipe_bytes(&binding_blob_);
        binding_inflight_ = false;
        return reject(error, "binding buffer limit exceeded");
    }
    if (starts) {
        binding_inflight_ = true;
    }
    const size_t required = binding_blob_.size() + frame.payload.size();
    if (required > binding_blob_.capacity()) {
        std::vector<uint8_t> grown;
        const size_t doubled = binding_blob_.capacity() <= kMaxStartupBindingBytes / 2
                                   ? binding_blob_.capacity() * 2
                                   : kMaxStartupBindingBytes;
        grown.reserve((starts && (frame.flags & protocol::kFlagEnd) != 0)
                          ? required
                          : std::max(required, doubled));
        grown.insert(grown.end(), binding_blob_.begin(), binding_blob_.end());
        secure_wipe_bytes(&binding_blob_);
        binding_blob_.swap(grown);
    }
    binding_blob_.insert(binding_blob_.end(), frame.payload.begin(), frame.payload.end());
    if ((frame.flags & protocol::kFlagEnd) != 0) {
        WorkerBindingDescriptor descriptor;
        if (!parse_binding_blob(binding_blob_, &descriptor, error)) {
            secure_wipe_bytes(&binding_blob_);
            binding_inflight_ = false;
            return false;
        }
        bindings_.push_back(std::move(descriptor));
        secure_wipe_bytes(&binding_blob_);
        binding_inflight_ = false;
    }
    return true;
}

static bool read_view16(const uint8_t** cursor, const uint8_t* end, WorkerSlice* value) {
    uint16_t size = 0;
    if (!workerlet::protocol::read_u16(cursor, end, &size) ||
        static_cast<size_t>(end - *cursor) < size) {
        return false;
    }
    *value = WorkerSlice(reinterpret_cast<const char*>(*cursor), size);
    *cursor += size;
    return true;
}

static bool read_view32(const uint8_t** cursor, const uint8_t* end, WorkerSlice* value) {
    uint32_t size = 0;
    if (!workerlet::protocol::read_u32(cursor, end, &size) ||
        static_cast<uint64_t>(end - *cursor) < size) {
        return false;
    }
    *value = WorkerSlice(reinterpret_cast<const char*>(*cursor), size);
    *cursor += size;
    return true;
}

bool decode_worker_request_head_views(const protocol::Frame& frame, uint32_t max_header_bytes,
                                      WorkerRequestHeadView* output,
                                      std::vector<WorkerRequestHeaderView>* headers_out,
                                      std::string* error) {
    if (error) {
        error->clear();
    }
    if (!output || !headers_out || frame.type != protocol::kRequestHead ||
        (frame.flags & ~(protocol::kFlagRequestEnd | protocol::kFlagRequestUpgrade)) != 0 ||
        ((frame.flags & protocol::kFlagRequestUpgrade) && frame.version != protocol::kVersion) ||
        frame.request_id == 0 || frame.payload.size() < 8 ||
        frame.payload.size() > max_header_bytes ||
        frame.payload.size() > protocol::kMaxPayloadSize) {
        return reject(error, "invalid request head frame");
    }
    const uint8_t* cursor = &frame.payload[0];
    const uint8_t* end = cursor + frame.payload.size();
    WorkerRequestHeadView decoded;
    decoded.bodyless = (frame.flags & workerlet::protocol::kFlagRequestEnd) != 0;
    uint16_t count = 0;
    if (!read_view16(&cursor, end, &decoded.method) || !read_view32(&cursor, end, &decoded.url) ||
        decoded.method.empty() || decoded.url.empty() ||
        !protocol::read_u16(&cursor, end, &count)) {
        return reject(error, "invalid request head fields");
    }
    headers_out->clear();
    headers_out->reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        WorkerRequestHeaderView header;
        if (!read_view16(&cursor, end, &header.name) || !read_view32(&cursor, end, &header.value) ||
            header.name.empty()) {
            headers_out->clear();
            return reject(error, "invalid request header");
        }
        headers_out->push_back(header);
    }
    if (frame.flags & protocol::kFlagRequestUpgrade) {
        protocol::UpgradeTail tail;
        if (!decoded.bodyless || !protocol::decode_upgrade_head(frame, &tail, error)) {
            headers_out->clear();
            return false;
        }
        decoded.upgrade_channel_id = tail.channel_id;
        decoded.upgrade_max_message_bytes = tail.max_message_bytes;
        cursor += 12;
    }
    if (cursor != end) {
        headers_out->clear();
        return reject(error, "trailing request head payload");
    }
    *output = decoded;
    return true;
}

bool decode_worker_request_head(const protocol::Frame& frame, uint32_t max_header_bytes,
                                WorkerRequestHead* output, std::string* error) {
    if (!output) {
        if (error) {
            error->clear();
        }
        return reject(error, "invalid request head frame");
    }
    WorkerRequestHeadView view;
    std::vector<WorkerRequestHeaderView> header_views;
    if (!decode_worker_request_head_views(frame, max_header_bytes, &view, &header_views, error)) {
        return false;
    }
    WorkerRequestHead decoded;
    decoded.method.assign(view.method.data(), view.method.size());
    decoded.url.assign(view.url.data(), view.url.size());
    decoded.bodyless = view.bodyless;
    decoded.upgrade_channel_id = view.upgrade_channel_id;
    decoded.upgrade_max_message_bytes = view.upgrade_max_message_bytes;
    decoded.headers.reserve(header_views.size());
    for (const auto& header_view : header_views) {
        WorkerRequestHeader header;
        header.name.assign(header_view.name.data(), header_view.name.size());
        header.value.assign(header_view.value.data(), header_view.value.size());
        decoded.headers.push_back(std::move(header));
    }
    *output = std::move(decoded);
    return true;
}

bool append_ready_proof(std::vector<uint8_t>* payload, uint32_t applied_feature_bits,
                        uint32_t seccomp_mode, uint32_t landlock_abi,
                        const std::string& network_namespace_identity,
                        const std::string& sandbox_profile_digest) {
    if (!payload ||
        (!sandbox_profile_digest.empty() && (sandbox_profile_digest.size() != 71 ||
                                             sandbox_profile_digest.rfind("sha256:", 0) != 0))) {
        return false;
    }
    if (sandbox_profile_digest.empty()) {
        return true; // zero-binding baseline stays byte-identical
    }
    if (network_namespace_identity.size() > 65535) {
        return false;
    }
    workerlet::protocol::append_u32(payload, applied_feature_bits);
    workerlet::protocol::append_u32(payload, seccomp_mode);
    workerlet::protocol::append_u32(payload, landlock_abi);
    workerlet::protocol::append_u16(payload,
                                    static_cast<uint16_t>(network_namespace_identity.size()));
    payload->insert(payload->end(), network_namespace_identity.begin(),
                    network_namespace_identity.end());
    payload->insert(payload->end(), sandbox_profile_digest.begin(), sandbox_profile_digest.end());
    return true;
}

bool parse_ready_proof(const std::vector<uint8_t>& payload, std::string* compatibility_id,
                       WorkerReadyProof* proof, std::string* error) {
    if (error) {
        error->clear();
    }
    if (!compatibility_id || !proof) {
        return false;
    }
    if (payload.size() < 71) {
        if (error) {
            *error = "truncated READY payload";
        }
        return false;
    }
    compatibility_id->assign(reinterpret_cast<const char*>(&payload[0]), 71);
    *proof = WorkerReadyProof();
    if (payload.size() == 71) {
        return true;
    }
    const uint8_t* cursor = &payload[71];
    const uint8_t* end = &payload[0] + payload.size();
    if (!workerlet::protocol::read_u32(&cursor, end, &proof->applied_feature_bits) ||
        !workerlet::protocol::read_u32(&cursor, end, &proof->seccomp_mode) ||
        !workerlet::protocol::read_u32(&cursor, end, &proof->landlock_abi)) {
        if (error) {
            *error = "truncated READY proof";
        }
        return false;
    }
    uint16_t namespace_size = 0;
    if (!workerlet::protocol::read_u16(&cursor, end, &namespace_size) ||
        static_cast<size_t>(end - cursor) < static_cast<size_t>(namespace_size) + 71) {
        if (error) {
            *error = "truncated READY namespace identity";
        }
        return false;
    }
    proof->network_namespace_identity.assign(reinterpret_cast<const char*>(cursor), namespace_size);
    cursor += namespace_size;
    if (static_cast<size_t>(end - cursor) != 71) {
        if (error) {
            *error = "invalid READY profile digest length";
        }
        return false;
    }
    proof->sandbox_profile_digest.assign(reinterpret_cast<const char*>(cursor), 71);
    if (proof->sandbox_profile_digest.rfind("sha256:", 0) != 0) {
        if (error) {
            *error = "invalid READY profile digest";
        }
        return false;
    }
    proof->extended = true;
    return true;
}

uint32_t query_landlock_abi() {
#if defined(__linux__) && defined(SYS_landlock_create_ruleset)
    const int abi = static_cast<int>(
        syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION));
    return abi > 0 ? static_cast<uint32_t>(abi) : 0;
#else
    return 0;
#endif
}

std::string network_namespace_identity(int descriptor) {
#if defined(__linux__)
    if (descriptor < 0) {
        return {};
    }
    struct stat status = {};
    if (fstat(descriptor, &status) != 0) {
        return {};
    }
    return "net:[" + std::to_string(static_cast<unsigned long long>(status.st_ino)) + "]";
#else
    (void)descriptor;
    return {};
#endif
}

uint32_t platform_valid_sandbox_feature_mask() {
#if defined(__linux__)
    return WORKERLET_SANDBOX_FEATURE_STRICT_BASE | WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE |
           WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE | WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE |
           WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE | WORKERLET_SANDBOX_FEATURE_CGROUP_V2 |
           WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE;
#elif defined(__APPLE__)
    return WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE;
#elif defined(_WIN32)
    return WORKERLET_SANDBOX_FEATURE_RLIMITS | WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE;
#else
    return WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
#endif
}

uint32_t platform_preinstalled_sandbox_feature_mask() {
#if defined(__linux__)
    return WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
#elif defined(_WIN32)
    return WORKERLET_SANDBOX_FEATURE_JOB_OBJECT | WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN;
#else
    return 0u;
#endif
}

uint32_t platform_strict_base_features(bool inspector_enabled) {
#if defined(__APPLE__)
    uint32_t base = WORKERLET_SANDBOX_FEATURE_RLIMITS | WORKERLET_SANDBOX_FEATURE_SEATBELT;
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_TSAN_BUILD) &&                            \
    !defined(WORKERLET_SANITIZER_SANDBOX)
    if (!inspector_enabled) {
        base |= WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS;
    }
#else
    (void)inspector_enabled;
#endif
    return base;
#elif defined(_WIN32)
    (void)inspector_enabled;
    return WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE;
#else
    (void)inspector_enabled;
    return WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
#endif
}

uint32_t compute_expected_sandbox_features(bool strict_sandbox, uint32_t required_features,
                                           uint64_t process_memory_limit, bool has_cgroup_path,
                                           bool inspector_enabled) {
#if defined(_WIN32)
#if defined(WORKERLET_ASAN_BUILD)
    (void)process_memory_limit;
    const uint32_t resource_features = 0u;
#else
    const uint32_t resource_features =
        process_memory_limit != 0 ? static_cast<uint32_t>(WORKERLET_SANDBOX_FEATURE_RLIMITS) : 0u;
#endif
#else
    (void)process_memory_limit;
    const uint32_t resource_features = WORKERLET_SANDBOX_FEATURE_RLIMITS;
#endif
    if (!strict_sandbox) {
        return resource_features;
    }
    uint32_t applied = platform_strict_base_features(inspector_enabled) | resource_features;
#if defined(__linux__)
    applied |=
        (required_features &
         (WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE | WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE |
          WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE | WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE |
          WORKERLET_SANDBOX_FEATURE_CGROUP_V2 | WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE));
    if (has_cgroup_path) {
        applied |= WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
    }
#else
    (void)required_features;
    (void)has_cgroup_path;
#endif
    return applied;
}

WorkerReadyProof compute_expected_ready_proof(const std::vector<std::string>& binding_profiles,
                                              bool has_bindings, bool strict_sandbox,
                                              uint32_t required_features,
                                              uint64_t process_memory_limit, bool has_cgroup_path,
                                              bool inspector_enabled,
                                              const std::string& netns_identity) {
    WorkerReadyProof expected;
    if (!has_bindings) {
        return expected;
    }
    expected.extended = true;
    expected.applied_feature_bits =
        compute_expected_sandbox_features(strict_sandbox, required_features, process_memory_limit,
                                          has_cgroup_path, inspector_enabled);
#if defined(__linux__)
    expected.seccomp_mode = strict_sandbox ? kSeccompModeFilter : 0u;
    expected.landlock_abi = strict_sandbox ? query_landlock_abi() : 0u;
#else
    expected.seccomp_mode = 0u;
    expected.landlock_abi = 0u;
#endif
    expected.network_namespace_identity = netns_identity;
    expected.sandbox_profile_digest =
        compute_binding_profile_digest(binding_profiles, has_bindings);
    return expected;
}

bool verify_worker_ready_proof(const std::vector<uint8_t>& payload,
                               const std::string& expected_compatibility_id,
                               const WorkerReadyProof& expected, std::string* error) {
    if (error != NULL) {
        error->clear();
    }
    WorkerReadyProof proof;
    std::string reported_compat;
    std::string proof_error;
    if (!parse_ready_proof(payload, &reported_compat, &proof, &proof_error)) {
        if (error != NULL) {
            *error = "worker READY payload is malformed: " + proof_error;
        }
        return false;
    }
    if (reported_compat != expected_compatibility_id) {
        if (error != NULL) {
            *error = "worker compatibility mismatch";
        }
        return false;
    }
    if (proof.extended != expected.extended) {
        if (error != NULL) {
            *error = expected.extended ? "binding worker READY lacks the sandbox proof"
                                       : "zero-binding worker reported an extended READY";
        }
        return false;
    }
    if (!expected.extended) {
        return true;
    }
    if (proof.applied_feature_bits != expected.applied_feature_bits) {
        if (error != NULL) {
            *error = "worker READY applied sandbox features mismatch";
        }
        return false;
    }
    if (proof.sandbox_profile_digest != expected.sandbox_profile_digest) {
        if (error != NULL) {
            *error = "worker READY profile digest mismatch";
        }
        return false;
    }
    if (proof.seccomp_mode != expected.seccomp_mode) {
        if (error != NULL) {
            *error = "worker READY seccomp mode mismatch";
        }
        return false;
    }
    if (proof.landlock_abi != expected.landlock_abi) {
        if (error != NULL) {
            *error = "worker READY Landlock ABI mismatch";
        }
        return false;
    }
    if (proof.network_namespace_identity != expected.network_namespace_identity) {
        if (error != NULL) {
            *error = "worker READY network namespace identity mismatch";
        }
        return false;
    }
    return true;
}

void clear_binding_descriptors(std::vector<WorkerBindingDescriptor>* bindings) {
    if (!bindings) {
        return;
    }
    for (size_t i = 0; i < bindings->size(); ++i) {
        secure_wipe_binding_secrets(&(*bindings)[i].secrets);
        std::vector<uint8_t>().swap((*bindings)[i].source);
        std::string().swap((*bindings)[i].config_json);
    }
    std::vector<WorkerBindingDescriptor>().swap(*bindings);
}

std::vector<WorkerBindingDescriptor> WorkerStartupState::take_bindings() {
    std::vector<WorkerBindingDescriptor> out;
    out.swap(bindings_);
    return out;
}

void WorkerStartupState::clear_sensitive_and_release() {
    clear_binding_descriptors(&bindings_);
    secure_wipe_bytes(&binding_blob_);
    binding_inflight_ = false;
    std::vector<uint8_t>().swap(bundle_);
    std::string().swap(bundle_name_);
    config_.tls_ca_bundle_path.clear();
}

} // namespace workerlet
