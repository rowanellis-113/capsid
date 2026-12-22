// capsid-bytecode-compile: first-party QuickJS module-bytecode compiler for
// the trusted-bytecode deployment path (M1D-1).
//
// Frozen CLI:
//   --source <bundle.mjs>        input module source
//   --source-name <exact-name>   module name; must equal the worker's
//                                --source-name expectation
//   --application <AppId>        attestation claim
//   --version <VersionId>        attestation claim
//   --key-id <KeyId>             attestation claim (offline signing key id)
//   --bytecode-out <bundle.qjsb> compiled module bytecode
//   --attestation-out <bytecode.json>
//   --signing-message-out <message.bin>
//
// The compiler links the same QuickJS (the txiki overlay) as the worker, so
// the emitted bytecode is loadable by the release artifact's runtime. It
// never receives a private key and never signs: --signing-message-out is the
// exact frozen byte string the offline pipeline signs, and the host-side
// verifier (verify_bytecode_attestation) re-derives the same bytes.
//
// Output contract:
//   - normal failures roll back this invocation's partial outputs, and a
//     failed cleanup is reported; crash-atomic deployment needs a staging
//     generation directory around the three independent output paths;
//   - existing outputs are never overwritten;
//   - identical inputs produce identical bytecode, attestation and message.

#include "common/node_builtin_modules.h"

#include <jansson.h>
#include <openssl/evp.h>
#include <quickjs-turbo.h>

#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "common/win32_compat.h"
#if defined(_WIN32)
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include "build_identity.h"
#include "bytecode_publish.h"

namespace {

constexpr std::size_t kMaxSourceBytes = 16U * 1024U * 1024U;
constexpr const char* kAttestationSchema = "capsid-bytecode-v1";

void print_usage(std::FILE* out) {
    std::fputs(
        "usage: capsid-bytecode-compile\n"
        "  --source <bundle.mjs> --source-name <exact-name>\n"
        "  --application <AppId> --version <VersionId> --key-id <KeyId>\n"
        "  --bytecode-out <bundle.qjsb> --attestation-out <bytecode.json>\n"
        "  --signing-message-out <message.bin>\n"
        "  --print-compatibility-id   (alone; never mixed with the above)\n"
        "  -h, --help                 Show this help message and exit\n"
        "  -V, --version              Show version information and exit (when passed alone)\n",
        out);
}

void fail_usage() { print_usage(stderr); }

bool read_source(const char* path, std::vector<std::uint8_t>* out) {
    std::FILE* handle = std::fopen(path, "rb");
    if (handle == nullptr) {
        std::fprintf(stderr, "capsid-bytecode-compile: cannot open source: %s\n", path);
        return false;
    }
    out->clear();
    std::uint8_t buffer[64 * 1024];
    std::size_t total = 0;
    for (;;) {
        const std::size_t read_size = std::fread(buffer, 1, sizeof(buffer), handle);
        if (read_size == 0) {
            if (std::ferror(handle)) {
                std::fclose(handle);
                std::fprintf(stderr, "capsid-bytecode-compile: source read failed: %s\n", path);
                return false;
            }
            break;
        }
        total += read_size;
        if (total > kMaxSourceBytes) {
            std::fclose(handle);
            std::fprintf(stderr, "capsid-bytecode-compile: source exceeds %zu bytes\n",
                         kMaxSourceBytes);
            return false;
        }
        out->insert(out->end(), buffer, buffer + read_size);
    }
    std::fclose(handle);
    return true;
}

bool sha256_hex(const std::uint8_t* data, std::size_t size, std::string* out) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    if (EVP_Digest(data, size, digest, &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32) {
        return false;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    out->clear();
    out->reserve(64);
    for (unsigned int i = 0; i < digest_size; ++i) {
        out->push_back(kHex[digest[i] >> 4]);
        out->push_back(kHex[digest[i] & 0x0f]);
    }
    return true;
}

// Identity module normalizer: preserve raw import specifiers (including
// leading "./") so relative specifiers like "./crypto" are never rewritten to
// bare built-in names during offline compilation.
char* compile_module_normalize(JSContext* ctx, const char*, const char* module_name, void*) {
    if (module_name == nullptr) {
        return nullptr;
    }
    return js_strdup(ctx, module_name);
}

// Placeholder module loader for compile-only eval. Allows capsid:* modules,
// node:* modules, and standard bare Node.js built-in names so precompiled
// .qjsb bundles serialize raw import specifiers; the worker enforces module
// policy and nodejs_compat normalization authoritatively at load time.
JSModuleDef* compile_module_loader(JSContext* ctx, const char* module_name, void*) {
    if (module_name != nullptr && module_name[0] != '\0') {
        const std::string spec(module_name);
        if (spec.compare(0, 7, "capsid:") == 0 || spec.compare(0, 5, "node:") == 0 ||
            capsid::is_standard_node_builtin(spec)) {
            return JS_NewCModule(ctx, module_name, nullptr);
        }
    }
    JS_ThrowReferenceError(ctx, "module is unavailable: %s",
                           module_name ? module_name : "<unknown>");
    return nullptr;
}

// QuickJS compile: same module-compile path as the worker's trusted
// bytecode load (JS_Eval compile-only, then QBC v2 serialization). The
// source-name is the module filename, so the module name matches the
// worker's bundle-name check. JS_WRITE_OBJ_STRIP_SOURCE omits function
// source strings (matching tjsc -s) while keeping pc2line debug metadata
// intact for stack traces.
bool compile_module(const std::string& source_name, const std::vector<std::uint8_t>& source,
                    std::vector<std::uint8_t>* bytecode) {
    JSRuntime* runtime = JS_NewRuntime();
    if (runtime == nullptr) {
        return false;
    }
    JSContext* ctx = JS_NewContext(runtime);
    if (ctx == nullptr) {
        JS_FreeRuntime(runtime);
        return false;
    }
    JS_SetModuleLoaderFunc(runtime, compile_module_normalize, compile_module_loader, nullptr);
    // The lexer lookahead wants a readable NUL sentinel past input_len
    // (same as the worker's load path); the sentinel is not part of the
    // source length or the source hash.
    std::string source_with_sentinel(source.begin(), source.end());
    source_with_sentinel.push_back('\0');
    QJS_BeginStartupGCWindow(runtime, 0);
    JSValue module = JS_Eval(ctx, source_with_sentinel.data(), source.size(), source_name.c_str(),
                             JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    QJS_EndStartupGCWindow(runtime);
    if (JS_IsException(module)) {
        JS_FreeValue(ctx, module);
        JS_FreeContext(ctx);
        JS_FreeRuntime(runtime);
        std::fputs("capsid-bytecode-compile: module compile failed\n", stderr);
        return false;
    }
    std::size_t size = 0;
    std::uint8_t* data = QJS_WriteLazyBytecode(ctx, &size, module,
                                               JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_STRIP_SOURCE);
    JS_FreeValue(ctx, module);
    if (data == nullptr) {
        JS_FreeContext(ctx);
        JS_FreeRuntime(runtime);
        std::fputs("capsid-bytecode-compile: bytecode serialization failed\n", stderr);
        return false;
    }
    bytecode->assign(data, data + size);
    js_free(ctx, data);
    JS_FreeContext(ctx);
    JS_FreeRuntime(runtime);
    return true;
}

// Canonical single-line attestation with the frozen field order. The
// verifier's strict parser (parse_attestation_json) accepts exactly these
// keys in any order, but the compiler emits the canonical order so repeated
// compiles are byte-identical.
bool build_attestation(const std::string& application, const std::string& version,
                       const std::string& source_name, const std::string& source_sha256,
                       const std::string& bytecode_sha256, const std::string& key_id,
                       std::string* out) {
    json_t* root = json_object();
    if (root == nullptr) {
        return false;
    }
    // Digest claims carry the frozen "sha256:" prefix the verifier's strict
    // parser requires.
    const std::string source_digest = "sha256:" + source_sha256;
    const std::string bytecode_digest = "sha256:" + bytecode_sha256;
    bool ok =
        json_object_set_new(root, "schema", json_string(kAttestationSchema)) == 0 &&
        json_object_set_new(root, "application", json_string(application.c_str())) == 0 &&
        json_object_set_new(root, "version", json_string(version.c_str())) == 0 &&
        json_object_set_new(root, "sourceName", json_string(source_name.c_str())) == 0 &&
        json_object_set_new(root, "sourceSha256", json_string(source_digest.c_str())) == 0 &&
        json_object_set_new(root, "bytecodeSha256", json_string(bytecode_digest.c_str())) == 0 &&
        json_object_set_new(root, "compatibilityId", json_string(CAPSID_BUILD_COMPATIBILITY_ID)) ==
            0 &&
        json_object_set_new(root, "keyId", json_string(key_id.c_str())) == 0;
    if (!ok) {
        json_decref(root);
        return false;
    }
    char* dump = json_dumps(root, JSON_COMPACT | JSON_PRESERVE_ORDER);
    json_decref(root);
    if (dump == nullptr) {
        return false;
    }
    *out = dump;
    std::free(dump);
    return true;
}

// Frozen signed message: the domain string including its terminating NUL,
// then each claim as a 32-bit big-endian length and UTF-8 bytes, in the
// schema/application/version/sourceName/sourceSha256/bytecodeSha256/
// compatibilityId/keyId order. This is byte-identical to what
// verify_bytecode_attestation re-derives before signature verification.
bool build_signing_message(const std::string& application, const std::string& version,
                           const std::string& source_name, const std::string& source_sha256,
                           const std::string& bytecode_sha256, const std::string& key_id,
                           std::vector<std::uint8_t>* out) {
    static constexpr char kDomain[] = "capsid-bytecode-attestation-v1\0";
    out->assign(reinterpret_cast<const std::uint8_t*>(kDomain),
                reinterpret_cast<const std::uint8_t*>(kDomain) + sizeof(kDomain) - 1);
    const std::string fields[] = {
        kAttestationSchema,
        application,
        version,
        source_name,
        "sha256:" + source_sha256,
        "sha256:" + bytecode_sha256,
        CAPSID_BUILD_COMPATIBILITY_ID,
        key_id,
    };
    for (const std::string& field : fields) {
        const std::uint32_t size = static_cast<std::uint32_t>(field.size());
        out->push_back(static_cast<std::uint8_t>(size >> 24));
        out->push_back(static_cast<std::uint8_t>(size >> 16));
        out->push_back(static_cast<std::uint8_t>(size >> 8));
        out->push_back(static_cast<std::uint8_t>(size));
        out->insert(out->end(), field.begin(), field.end());
    }
    return true;
}

// Publish safety (M1D audit):
//   - temps are created in the target directory with O_CREAT|O_EXCL|
//     O_NOFOLLOW|O_CLOEXEC — a pre-placed temp symlink or concurrent
//     creation cannot be followed or truncated;
//   - the final publish is no-replace (renameat2 RENAME_NOREPLACE on
//     Linux, with a linkat+unlinkat fallback for unsupported filesystems):
//     an existing target is never overwritten, even by a concurrent creator;
//   - rollback unlinks only the targets THIS invocation actually created;
//     pre-existing or concurrently created files are never removed;
//   - three independent output paths cannot be power-loss atomic; that
//     atomicity belongs to the deploy pipeline's staging generation
//     directory. Normal failures remove this invocation's partial outputs;
//     a failed rollback is reported explicitly instead of claiming success.
struct OutputTarget {
    std::string dir;  // directory of the output path
    std::string name; // final basename
    std::string temp; // temp basename (name + ".tmp." + suffix)
    const void* data = nullptr;
    std::size_t size = 0;
};

bool split_output_path(const std::string& path, OutputTarget* target, const std::string& suffix) {
    const std::string::size_type slash = path.find_last_of("/\\");
    target->dir = slash == std::string::npos ? "." : path.substr(0, slash);
    target->name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (target->name.empty() || target->name == "." || target->name == ".." ||
        target->name.find('/') != std::string::npos ||
        target->name.find('\\') != std::string::npos) {
        return false;
    }
    target->temp = target->name + ".tmp." + suffix;
    return true;
}

#if defined(_WIN32)
std::string output_error(const char* operation, DWORD code) {
    return std::string(operation) + " (win32=" + std::to_string(code) + ")";
}
// Windows output pipeline. CREATE_NEW is the O_CREAT|O_EXCL equivalent;
// FILE_FLAG_OPEN_REPARSE_POINT rejects symlink temps; FlushFileBuffers is
// fsync; MoveFileEx without MOVEFILE_REPLACE_EXISTING is the
// rename-without-replace contract (ERROR_ALREADY_EXISTS on a present
// final name); DeleteFileW is unlink.
std::wstring widen_output_path(const std::string& value) {
    const int wide_size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
    if (wide_size <= 0) {
        return std::wstring();
    }
    std::wstring wide(static_cast<std::size_t>(wide_size - 1), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, &wide[0], wide_size) <= 0) {
        return std::wstring();
    }
    return wide;
}

std::wstring output_path(const OutputTarget& target, const std::string& name) {
    return widen_output_path(target.dir + (target.dir.empty() ? "" : "\\") + name);
}

bool write_temp_file(const OutputTarget& target, std::string* error, bool* created) {
    *created = false;
    const std::wstring temp_path = output_path(target, target.temp);
    const HANDLE handle =
        CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        *error = output_error("cannot create temporary output", GetLastError());
        return false;
    }
    *created = true;
    FILE_ATTRIBUTE_TAG_INFO attributes = {};
    if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                     sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(handle);
        *error = output_error("temporary output is a reparse point", ERROR_REPARSE_TAG_INVALID);
        return false;
    }
    const std::uint8_t* data = static_cast<const std::uint8_t*>(target.data);
    std::size_t offset = 0;
    DWORD failure = ERROR_SUCCESS;
    while (offset < target.size) {
        DWORD written = 0;
        const DWORD chunk =
            target.size - offset > MAXDWORD ? MAXDWORD : static_cast<DWORD>(target.size - offset);
        const BOOL succeeded = WriteFile(handle, data + offset, chunk, &written, nullptr);
        if (!succeeded || written == 0) {
            failure = succeeded ? ERROR_WRITE_FAULT : GetLastError();
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (failure == ERROR_SUCCESS && !FlushFileBuffers(handle)) {
        failure = GetLastError();
    }
    CloseHandle(handle);
    if (failure != ERROR_SUCCESS) {
        *error = output_error("cannot write/flush temporary output", failure);
        return false;
    }
    return true;
}

// No-replace publish: MoveFileEx refuses to replace an existing final
// name (MOVEFILE_REPLACE_EXISTING is intentionally absent).
bool publish_no_replace(const OutputTarget& target, std::string* error, bool* created) {
    *created = false;
    const std::wstring temp_path = output_path(target, target.temp);
    const std::wstring final_path = output_path(target, target.name);
    if (MoveFileExW(temp_path.c_str(), final_path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        *created = true;
        return true;
    }
    const DWORD saved = GetLastError();
    if (saved == ERROR_ALREADY_EXISTS || saved == ERROR_FILE_EXISTS) {
        *error = output_error("output already exists", saved);
    } else {
        *error = output_error("cannot publish output with MoveFileExW", saved);
    }
    return false;
}

bool remove_output_file(const OutputTarget& target, const std::string& name, std::string* error) {
    const std::wstring path = output_path(target, name);
    if (DeleteFileW(path.c_str()))
        return true;
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
        return true;
    *error = output_error("cannot remove invocation output", code);
    return false;
}
#else
std::string output_error(const char* operation, int code) {
    return std::string(operation) + " (errno=" + std::to_string(code) + ": " + std::strerror(code) +
           ")";
}
bool write_temp_file(const OutputTarget& target, std::string* error, bool* created) {
    *created = false;
    const int dir_fd = open(target.dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        *error = output_error("cannot open output directory", errno);
        return false;
    }
    // O_EXCL + O_NOFOLLOW: the temp must not pre-exist and must not be a
    // symlink; a concurrent creator loses the race cleanly.
    const int fd = openat(dir_fd, target.temp.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int code = errno;
        close(dir_fd);
        *error = output_error("cannot create temporary output", code);
        return false;
    }
    *created = true;
    const std::uint8_t* data = static_cast<const std::uint8_t*>(target.data);
    std::size_t offset = 0;
    int failure = 0;
    while (offset < target.size) {
        const ssize_t written = write(fd, data + offset, target.size - offset);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) {
                continue;
            }
            failure = written == 0 ? EIO : errno;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (!failure && fsync(fd) != 0) {
        failure = errno;
    }
    close(fd);
    if (failure) {
        close(dir_fd);
        *error = output_error("cannot write/flush temporary output", failure);
        return false;
    }
    close(dir_fd);
    return true;
}

// Linux prefers RENAME_NOREPLACE. Unsupported kernels/filesystems use an
// atomic link instead; neither path can replace an existing final name.
bool publish_no_replace(const OutputTarget& target, std::string* error, bool* created) {
    *created = false;
    const int dir_fd = open(target.dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        *error = output_error("cannot open output directory", errno);
        return false;
    }
    const auto result = capsid::tools::publish_no_replace(
        [&]() {
#if defined(__linux__) && defined(SYS_renameat2)
            return syscall(SYS_renameat2, dir_fd, target.temp.c_str(), dir_fd, target.name.c_str(),
                           1U /* RENAME_NOREPLACE */) == 0
                       ? 0
                       : errno;
#else
            return ENOSYS;
#endif
        },
        [&]() {
            return linkat(dir_fd, target.temp.c_str(), dir_fd, target.name.c_str(), 0) == 0 ? 0
                                                                                            : errno;
        },
        [&]() { return unlinkat(dir_fd, target.temp.c_str(), 0) == 0 ? 0 : errno; });
    *created = result.created_final;
    if (!result.complete) {
        *error = (result.error == EEXIST ? "output already exists; " : "") +
                 output_error(result.operation, result.error);
    }
    close(dir_fd);
    return result.complete;
}

bool remove_output_file(const OutputTarget& target, const std::string& name, std::string* error) {
    const int dir_fd = open(target.dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            return true;
        *error = output_error("cannot open invocation output directory for cleanup", errno);
        return false;
    }
    const bool removed = unlinkat(dir_fd, name.c_str(), 0) == 0;
    const int code = removed ? 0 : errno;
    close(dir_fd);
    if (removed || code == ENOENT)
        return true;
    *error = output_error("cannot remove invocation output", code);
    return false;
}
#endif

struct AtomicOutputs {
    OutputTarget bytecode;
    OutputTarget attestation;
    OutputTarget message;
};

bool commit_outputs(const AtomicOutputs& outputs) {
    std::string error;
    bool temporary_bytecode = false, temporary_attestation = false, temporary_message = false;
    bool ok = write_temp_file(outputs.bytecode, &error, &temporary_bytecode) &&
              write_temp_file(outputs.attestation, &error, &temporary_attestation) &&
              write_temp_file(outputs.message, &error, &temporary_message);
    // Publish all three; remember which finals THIS invocation created so
    // rollback never removes a pre-existing or concurrent file.
    bool published_bytecode = false;
    bool published_attestation = false;
    bool published_message = false;
    if (ok) {
        ok = publish_no_replace(outputs.bytecode, &error, &published_bytecode);
    }
    if (ok) {
        ok = publish_no_replace(outputs.attestation, &error, &published_attestation);
    }
    if (ok) {
        ok = publish_no_replace(outputs.message, &error, &published_message);
    }
    bool cleanup_ok = true;
    const auto remove = [&](const OutputTarget& target, const std::string& name) {
        std::string detail;
        if (!remove_output_file(target, name, &detail)) {
            cleanup_ok = false;
            std::fprintf(stderr, "capsid-bytecode-compile: output cleanup failed (%s)\n",
                         detail.c_str());
        }
    };
    // Roll back only names this invocation created. Exclusive-creation
    // failure does not transfer ownership of a pre-existing temporary.
    if (temporary_bytecode && (!ok || !published_bytecode)) {
        remove(outputs.bytecode, outputs.bytecode.temp);
    }
    if (published_bytecode && !ok) {
        remove(outputs.bytecode, outputs.bytecode.name);
    }
    if (temporary_attestation && (!ok || !published_attestation)) {
        remove(outputs.attestation, outputs.attestation.temp);
    }
    if (published_attestation && !ok) {
        remove(outputs.attestation, outputs.attestation.name);
    }
    if (temporary_message && (!ok || !published_message)) {
        remove(outputs.message, outputs.message.temp);
    }
    if (published_message && !ok) {
        remove(outputs.message, outputs.message.name);
    }
    if (!ok) {
        std::fprintf(stderr, "capsid-bytecode-compile: output commit failed (%s); %s\n",
                     error.c_str(),
                     cleanup_ok ? "removed this invocation's partial outputs"
                                : "cleanup incomplete; partial outputs may remain");
    }
    return ok && cleanup_ok;
}

// Formal grammar for the attestation claims (M1D audit). Rejects NUL,
// control characters, backslashes, empty/oversized values, "." / ".." traversal
// identifiers (aligned with host bytecode_attestation), whitespace in plain
// identifiers, and any ".." path traversal segment in URI-style module names.
bool valid_claim(const std::string& value, std::size_t min, std::size_t max, bool allow_slash) {
    if (value.size() < min || value.size() > max) {
        return false;
    }
    if (!allow_slash && (value == "." || value == "..")) {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte == 0 || byte < 0x20 || byte == 0x7f || c == '\\') {
            return false;
        }
        if (!allow_slash && (byte == 0x20 || c == '/')) {
            return false;
        }
    }
    if (allow_slash) {
        std::size_t start = 0;
        while (start <= value.size()) {
            const std::size_t slash = value.find('/', start);
            const std::size_t end = slash == std::string::npos ? value.size() : slash;
            if (end - start == 2 && value[start] == '.' && value[start + 1] == '.') {
                return false;
            }
            if (slash == std::string::npos) {
                break;
            }
            start = slash + 1;
        }
    }
    return true;
}

bool is_value_flag(const std::string& flag) {
    return flag == "--source" || flag == "--source-name" || flag == "--application" ||
           flag == "--version" || flag == "--key-id" || flag == "--bytecode-out" ||
           flag == "--attestation-out" || flag == "--signing-message-out";
}

} // namespace

int main(int argc, char** argv) {
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--help") == 0 || std::strcmp(argv[index], "-h") == 0) {
            print_usage(stdout);
            return 0;
        }
    }
    if (argc == 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-V") == 0)) {
        std::fprintf(stdout, "capsid-bytecode-compile %s (compatibilityId=%s)\n",
                     CAPSID_BUILD_RUNTIME_VERSION, CAPSID_BUILD_COMPATIBILITY_ID);
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--print-compatibility-id") == 0) {
        std::fputs(CAPSID_BUILD_COMPATIBILITY_ID, stdout);
        std::fputc('\n', stdout);
        return 0;
    }
    for (int index = 1; index < argc; ++index) {
        const std::string arg(argv[index]);
        if (arg == "--print-compatibility-id" ||
            arg.compare(0, 25, "--print-compatibility-id=") == 0) {
            std::fputs("capsid-bytecode-compile: --print-compatibility-id cannot be combined with "
                       "other arguments\n",
                       stderr);
            fail_usage();
            return 2;
        }
        if (arg == "-V") {
            std::fputs("capsid-bytecode-compile: -V cannot be combined with other arguments\n",
                       stderr);
            fail_usage();
            return 2;
        }
    }

    std::string source_path;
    std::string source_name;
    std::string application;
    std::string version;
    std::string key_id;
    std::string bytecode_out;
    std::string attestation_out;
    std::string message_out;
    std::set<std::string> seen_flags;
    for (int index = 1; index < argc; ++index) {
        const std::string arg(argv[index]);
        std::string flag;
        std::string value;
        const std::size_t eq = arg.find('=');
        if (eq != std::string::npos) {
            flag = arg.substr(0, eq);
            value = arg.substr(eq + 1);
            if (!is_value_flag(flag)) {
                std::fprintf(stderr, "capsid-bytecode-compile: unknown argument: %s\n",
                             flag.c_str());
                fail_usage();
                return 2;
            }
            if (value.empty()) {
                std::fprintf(stderr, "capsid-bytecode-compile: missing value for %s\n",
                             flag.c_str());
                fail_usage();
                return 2;
            }
        } else {
            flag = arg;
            if (!is_value_flag(flag)) {
                std::fprintf(stderr, "capsid-bytecode-compile: unknown argument: %s\n",
                             flag.c_str());
                fail_usage();
                return 2;
            }
            if (index + 1 >= argc) {
                std::fprintf(stderr, "capsid-bytecode-compile: missing value for %s\n",
                             flag.c_str());
                fail_usage();
                return 2;
            }
            value = argv[++index];
        }
        if (!seen_flags.insert(flag).second) {
            std::fprintf(stderr, "capsid-bytecode-compile: duplicate argument: %s\n", flag.c_str());
            return 2;
        }
        if (flag == "--source") {
            source_path = value;
        } else if (flag == "--source-name") {
            source_name = value;
        } else if (flag == "--application") {
            application = value;
        } else if (flag == "--version") {
            version = value;
        } else if (flag == "--key-id") {
            key_id = value;
        } else if (flag == "--bytecode-out") {
            bytecode_out = value;
        } else if (flag == "--attestation-out") {
            attestation_out = value;
        } else if (flag == "--signing-message-out") {
            message_out = value;
        }
    }
    if (source_path.empty() || source_name.empty() || application.empty() || version.empty() ||
        key_id.empty() || bytecode_out.empty() || attestation_out.empty() || message_out.empty()) {
        fail_usage();
        return 2;
    }
    // Claim grammar (M1D audit): application/version/key-id are plain
    // identifiers without path separators; sourceName is a module identifier
    // (filename or URI-style, e.g. file:///app/bundle.mjs) without backslashes
    // or ".." path traversal segments. The three output paths must be distinct.
    if (!valid_claim(application, 1, 64, false) || !valid_claim(version, 1, 128, false) ||
        !valid_claim(key_id, 1, 128, false) || !valid_claim(source_name, 1, 256, true)) {
        std::fputs("capsid-bytecode-compile: invalid claim value\n", stderr);
        return 2;
    }
    if (bytecode_out == attestation_out || bytecode_out == message_out ||
        attestation_out == message_out) {
        std::fputs("capsid-bytecode-compile: output paths must be distinct\n", stderr);
        return 2;
    }

    std::vector<std::uint8_t> source;
    if (!read_source(source_path.c_str(), &source)) {
        return 1;
    }
    std::string source_sha256;
    if (!sha256_hex(source.data(), source.size(), &source_sha256)) {
        return 1;
    }
    std::vector<std::uint8_t> bytecode;
    if (!compile_module(source_name, source, &bytecode)) {
        return 1;
    }
    std::string bytecode_sha256;
    if (!sha256_hex(bytecode.data(), bytecode.size(), &bytecode_sha256)) {
        return 1;
    }
    std::string attestation;
    if (!build_attestation(application, version, source_name, source_sha256, bytecode_sha256,
                           key_id, &attestation)) {
        return 1;
    }
    std::vector<std::uint8_t> message;
    if (!build_signing_message(application, version, source_name, source_sha256, bytecode_sha256,
                               key_id, &message)) {
        return 1;
    }

    // Deterministic temp suffix (pid only): the publish-safety RED can
    // pre-place a temp symlink at the exact temp path of the child it
    // forks. O_EXCL|O_NOFOLLOW then rejects it.
    const std::string suffix =
#if defined(_WIN32)
        std::to_string(static_cast<long long>(capsid::win32::getpid()));
#else
        std::to_string(static_cast<long long>(getpid()));
#endif
    AtomicOutputs outputs;
    if (!split_output_path(bytecode_out, &outputs.bytecode, suffix) ||
        !split_output_path(attestation_out, &outputs.attestation, suffix) ||
        !split_output_path(message_out, &outputs.message, suffix)) {
        std::fputs("capsid-bytecode-compile: invalid output path\n", stderr);
        return 2;
    }
    outputs.bytecode.data = bytecode.data();
    outputs.bytecode.size = bytecode.size();
    outputs.attestation.data = attestation.data();
    outputs.attestation.size = attestation.size();
    outputs.message.data = message.data();
    outputs.message.size = message.size();
    return commit_outputs(outputs) ? 0 : 1;
}
