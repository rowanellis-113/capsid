// Cross-platform unit tests for ManagedDir (src/host/managed_fs.{h,cc}),
// colon-free generation directory mapping, host path/template grammar,
// case-exact leaf checks, and platform-native Admin AF_UNIX security.

#include "common/win32_compat.h"
#include "host/admin_api.h"
#include "host/admin_http.h"
#include "host/admin_service.h"
#include "host/managed_fs.h"
#include "host/trusted_key_store.h"

#if defined(_WIN32)
#include <aclapi.h>
#include <afunix.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

using workerlet::host::AdminBackend;
using workerlet::host::AdminHttpOptions;
using workerlet::host::AdminPeerCredentials;
using workerlet::host::AdminService;
using workerlet::host::AdminServiceOptions;
using workerlet::host::AdminSocketOptions;
using workerlet::host::AppStatus;
using workerlet::host::CommitSubdirStatus;
using workerlet::host::DeployOutcome;
using workerlet::host::FileStatIdentity;
using workerlet::host::ManagedDir;
using workerlet::host::ManagedDirEntry;
using workerlet::host::ManagedFsError;
using workerlet::host::OperationStatus;
using workerlet::host::accept_admin_connection;
using workerlet::host::admin_peer_authorized;
using workerlet::host::generation_storage_dir_name;
using workerlet::host::is_valid_host_absolute_path;
using workerlet::host::is_valid_managed_component;
using workerlet::host::open_admin_listener;
using workerlet::host::query_admin_peer_credentials;
using workerlet::host::read_verified_host_config_file;
using workerlet::host::split_application_template_parent;

void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

class StubAdminBackend final : public AdminBackend {
  public:
    DeployOutcome deploy(const std::string&, const std::string&, OperationStatus*) override {
        return {};
    }
    DeployOutcome retire(const std::string&, OperationStatus*) override { return {}; }
    OperationStatus operation_status(const std::string& id) override {
        OperationStatus s;
        s.operation_id = id;
        return s;
    }
    AppStatus app_status(const std::string& app) override {
        AppStatus s;
        s.app = app;
        s.active = false;
        return s;
    }
};

#if defined(_WIN32)
std::wstring utf8_to_wide(const std::string& utf8) {
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    require(needed > 0, "utf8_to_wide failed");
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    require(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                static_cast<int>(utf8.size()), out.data(), needed) == needed,
            "utf8_to_wide conversion failed");
    return out;
}

void stamp_owner_only_dir(const std::filesystem::path& dir) {
    const HANDLE handle =
        CreateFileW(dir.wstring().c_str(), READ_CONTROL | WRITE_DAC,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "cannot open dir for owner-only DACL");
    std::string error;
    const bool ok = workerlet::host::apply_win32_protected_owner_only_dacl(handle, &error);
    CloseHandle(handle);
    require(ok, "apply_win32_protected_owner_only_dacl failed: " + error);
}

void add_sid_ace_to_dir(const std::filesystem::path& dir, WELL_KNOWN_SID_TYPE sid_type,
                        DWORD access_mask) {
    BYTE sid_buf[SECURITY_MAX_SID_SIZE];
    DWORD sid_size = sizeof(sid_buf);
    require(CreateWellKnownSid(sid_type, nullptr, sid_buf, &sid_size) != 0,
            "CreateWellKnownSid failed");

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    require(GetNamedSecurityInfoW(dir.wstring().c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                  nullptr, nullptr, &old_dacl, nullptr, &sd) == ERROR_SUCCESS,
            "GetNamedSecurityInfoW failed");

    EXPLICIT_ACCESSW ea = {};
    ea.grfAccessPermissions = access_mask;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid_buf);

    PACL new_dacl = nullptr;
    const DWORD set_err = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
    LocalFree(sd);
    require(set_err == ERROR_SUCCESS && new_dacl != nullptr, "SetEntriesInAclW failed");

    const DWORD apply_err =
        SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.wstring().c_str()), SE_FILE_OBJECT,
                              DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, new_dacl, nullptr);
    LocalFree(new_dacl);
    require(apply_err == ERROR_SUCCESS, "SetNamedSecurityInfoW failed");
}
#endif

std::filesystem::path create_temp_root() {
    std::filesystem::path base = std::filesystem::temp_directory_path();
    std::error_code ec;
    base = std::filesystem::canonical(base, ec);
    require(!ec, "cannot canonicalize temp_directory_path");
    const std::string dir_name = "wl-mfs-" + std::to_string(workerlet::win32::getpid()) + "-" +
                                 std::to_string(reinterpret_cast<std::uintptr_t>(&ec) & 0xffffU);
    std::filesystem::path root = base / dir_name;
    std::filesystem::remove_all(root, ec);
    require(std::filesystem::create_directory(root, ec) && !ec,
            "cannot create temp test root: " + root.string());
#if defined(_WIN32)
    stamp_owner_only_dir(root);
#else
    require(chmod(root.c_str(), 0700) == 0, "cannot chmod 0700 temp test root");
#endif
    return root;
}

void test_generation_dir_and_component_grammar() {
    const std::string hex64(64, 'a');
    require(generation_storage_dir_name("sha256:" + hex64) == "sha256-" + hex64,
            "valid digest must map sha256:<hex> to sha256-<hex>");
    require(generation_storage_dir_name("sha256:" + std::string(63, 'a')).empty(),
            "short digest must be rejected");
    require(generation_storage_dir_name("sha256:" + std::string(64, 'A')).empty(),
            "uppercase digest must be rejected");
    require(generation_storage_dir_name("sha512:" + hex64).empty(),
            "wrong algorithm prefix must be rejected");
    require(generation_storage_dir_name("sha256-" + hex64).empty(),
            "missing colon in logical digest must be rejected");

    require(is_valid_managed_component("orders"), "normal name must be accepted");
    require(is_valid_managed_component("sha256-" + hex64), "storage dir name must be accepted");
    require(is_valid_managed_component("CONSOLE"), "non-reserved prefix must be accepted");
    require(is_valid_managed_component("COM0"), "COM0 is not reserved");
    require(is_valid_managed_component("COM10"), "COM10 is not reserved");
    require(is_valid_managed_component("NULLED"), "NULLED is not reserved");

    const char* invalid_names[] = {
        "",      ".",       "..",   "a/b",      "a\\b", "sha256:abc",
        "lead.", "trail ",  "CON",  "con.json", "PRN",  "aux.txt",
        "NUL",   "nul.bin", "COM1", "com9.tmp", "LPT1", "lpt9.json",
    };
    for (const char* bad : invalid_names) {
        require(!is_valid_managed_component(bad),
                std::string("invalid component was accepted: ") + bad);
    }
    require(!is_valid_managed_component(std::string_view("a\0b", 3)),
            "embedded NUL component must be rejected");
    require(!is_valid_managed_component(std::string_view("bad\x01name")),
            "control char component must be rejected");
}

void test_path_and_template_grammar() {
    std::string parent;
#if defined(_WIN32)
    require(is_valid_host_absolute_path("C:\\srv\\workerlet"),
            "Windows backslash drive path must be accepted");
    require(is_valid_host_absolute_path("D:/srv/workerlet"),
            "Windows slash drive path must be accepted");
    require(!is_valid_host_absolute_path("C:relative"),
            "Windows drive-relative path must be rejected");
    require(!is_valid_host_absolute_path("/srv/workerlet"),
            "POSIX path must be rejected on Windows");
    require(!is_valid_host_absolute_path("\\\\?\\C:\\srv"),
            "extended device prefix must be rejected in host.json");
    require(!is_valid_host_absolute_path("\\\\.\\pipe\\foo"),
            "device namespace path must be rejected in host.json");
    require(!is_valid_host_absolute_path("\\\\server\\share\\apps"),
            "UNC path must be rejected in host.json");
    require(!is_valid_host_absolute_path("C:\\srv\\..\\evil"),
            "parent traversal must be rejected on Windows");
    require(split_application_template_parent("C:\\secrets\\{application}", &parent) &&
                parent == "C:\\secrets",
            "backslash {application} template must split cleanly");
    require(split_application_template_parent("C:/secrets/{application}", &parent) &&
                parent == "C:/secrets",
            "slash {application} template must split cleanly");
    require(!split_application_template_parent("C:\\secrets\\{application}\\extra", &parent),
            "trailing suffix after {application} must be rejected");
    require(!split_application_template_parent("C:\\{application}", &parent),
            "bare drive root parent must be accepted or handled cleanly");
#else
    require(is_valid_host_absolute_path("/var/lib/workerlet"),
            "POSIX absolute path must be accepted");
    require(!is_valid_host_absolute_path("relative/path"), "relative path must be rejected");
    require(!is_valid_host_absolute_path("/var/../etc"), "parent traversal must be rejected");
    require(!is_valid_host_absolute_path("C:\\srv\\workerlet"),
            "Windows path must be rejected on POSIX");
    require(split_application_template_parent("/var/secrets/{application}", &parent) &&
                parent == "/var/secrets",
            "POSIX {application} template must split cleanly");
    require(!split_application_template_parent("/var/secrets/{application}/extra", &parent),
            "trailing suffix after {application} must be rejected");
    require(!split_application_template_parent("/{application}", &parent),
            "empty parent before /{application} must be rejected");
#endif
}

void test_managed_dir_core_and_case_exactness(const std::filesystem::path& root) {
    ManagedDir root_dir;
    std::string error;
    require(ManagedDir::open_verified_root(root.string(), &root_dir, &error),
            "open_verified_root failed: " + error);

    ManagedDir staging;
    ManagedDir generations;
    require(root_dir.ensure_verified_subdir("staging", &staging, &error),
            "ensure staging failed: " + error);
    require(root_dir.ensure_verified_subdir("generations", &generations, &error),
            "ensure generations failed: " + error);

    // Exclusive subdir creation + duplicate rejection
    ManagedDir staged_op;
    ManagedFsError fs_err = ManagedFsError::kOk;
    require(staging.create_exclusive_subdir("op-1", &staged_op, &error, &fs_err),
            "create_exclusive_subdir failed: " + error);
    ManagedDir dup_op;
    require(!staging.create_exclusive_subdir("op-1", &dup_op, &error, &fs_err) &&
                fs_err == ManagedFsError::kAlreadyExists,
            "duplicate create_exclusive_subdir must fail with kAlreadyExists");

    // Write, stat, read, size bound, and case-exact leaf check
    require(staged_op.write_exclusive_file("V1.json", "{\"ok\":true}\n", true, &error),
            "write_exclusive_file failed: " + error);
    std::vector<std::uint8_t> bytes;
    FileStatIdentity stat_id;
    require(staged_op.read_regular_file("V1.json", 1024, &bytes, &stat_id) == ManagedFsError::kOk,
            "read_regular_file exact case must succeed");
    require(std::string(bytes.begin(), bytes.end()) == "{\"ok\":true}\n",
            "read_regular_file bytes mismatch");
    require(staged_op.read_regular_file("V1.json", 4, &bytes) == ManagedFsError::kTooLarge,
            "read_regular_file must enforce max_bytes");
    require(staged_op.read_regular_file("v1.json", 1024, &bytes) != ManagedFsError::kOk,
            "case-mismatched leaf v1.json must be rejected");

    // Atomic file replace
    require(staged_op.write_exclusive_file("active.json", "old", true, &error),
            "write active.json failed");
    require(staged_op.write_exclusive_file("active.json.tmp", "new", true, &error),
            "write active.json.tmp failed");
    require(staged_op.atomic_replace_file("active.json.tmp", "active.json", &error),
            "atomic_replace_file failed: " + error);
    require(staged_op.read_regular_file("active.json", 64, &bytes) == ManagedFsError::kOk &&
                std::string(bytes.begin(), bytes.end()) == "new",
            "atomic_replace_file content mismatch");

    // Commit staged subdir (close handle first!)
    const std::string target_gen = generation_storage_dir_name("sha256:" + std::string(64, 'b'));
    staged_op.reset();
    require(ManagedDir::commit_staged_subdir(staging, "op-1", generations, target_gen, &error) ==
                CommitSubdirStatus::kCommitted,
            "commit_staged_subdir must succeed: " + error);
    require(generations.sync_dir_barrier(&error), "sync_dir_barrier failed: " + error);

    // Second commit to same target must report kAlreadyExists without overwriting
    ManagedDir staged_op2;
    require(staging.create_exclusive_subdir("op-2", &staged_op2, &error),
            "create op-2 failed: " + error);
    require(staged_op2.write_exclusive_file("marker", "second", false, &error),
            "write op-2 marker failed");
    staged_op2.reset();
    require(ManagedDir::commit_staged_subdir(staging, "op-2", generations, target_gen, &error) ==
                CommitSubdirStatus::kAlreadyExists,
            "second commit to existing generation must return kAlreadyExists");
    require(staging.remove_subdir_tree("op-2"), "remove_subdir_tree failed");

    // PR26-P0-3: reusing an already-open ManagedDir as `&out` and self-descent
    // `dir.open_verified_subdir("child", &dir)` must never deadlock or crash.
    {
        ManagedDir reused;
        require(ManagedDir::open_verified_root(root.string(), &reused, &error),
                "initial open_verified_root failed: " + error);
        require(ManagedDir::open_verified_root(root.string(), &reused, &error),
                "reused open_verified_root failed: " + error);
        require(reused.ensure_verified_subdir("descent-a", &reused, &error),
                "self-descent ensure_verified_subdir failed: " + error);
        require(reused.create_exclusive_subdir("descent-b", &reused, &error),
                "self-descent create_exclusive_subdir failed: " + error);
        require(ManagedDir::open_verified_root(root.string(), &reused, &error),
                "reopen root into self-descended dir failed: " + error);
        require(reused.open_verified_subdir("descent-a", &reused, &error),
                "self-descent open_verified_subdir (1) failed: " + error);
        require(reused.open_verified_subdir("descent-b", &reused, &error),
                "self-descent open_verified_subdir (2) failed: " + error);
    }

    // PR26-P1-1: in-place same-length overwrite must change FileStatIdentity
    // ctime (NTFS ChangeTime / POSIX st_ctime) and mtime so same-length secret
    // rotation and bundle tamper checks never see stale identities.
    {
        ManagedDir rot_dir;
        require(root_dir.ensure_verified_subdir("inplace-rot", &rot_dir, &error),
                "ensure inplace-rot failed: " + error);
        const std::filesystem::path secret_path = root / "inplace-rot" / "api-token";
        require(rot_dir.write_exclusive_file("api-token", "secret-val-0001", true, &error),
                "write initial api-token failed: " + error);
        std::vector<std::uint8_t> v1_bytes;
        FileStatIdentity v1_stat;
        require(rot_dir.read_regular_file("api-token", 64, &v1_bytes, &v1_stat) ==
                    ManagedFsError::kOk,
                "read initial api-token failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        {
            // Overwrite in-place with the exact same byte length (15 bytes).
            std::ofstream out(secret_path, std::ios::binary | std::ios::trunc);
            require(static_cast<bool>(out), "open api-token for in-place overwrite failed");
            out.write("secret-val-0002", 15);
            out.flush();
            require(static_cast<bool>(out), "in-place overwrite of api-token failed");
        }
        std::vector<std::uint8_t> v2_bytes;
        FileStatIdentity v2_stat;
        require(rot_dir.read_regular_file("api-token", 64, &v2_bytes, &v2_stat) ==
                    ManagedFsError::kOk,
                "read overwritten api-token failed");
        require(v2_stat.size == v1_stat.size, "same-length overwrite changed size unexpectedly");
        const bool ctime_changed =
            v2_stat.ctime_sec != v1_stat.ctime_sec || v2_stat.ctime_nsec != v1_stat.ctime_nsec;
        const bool mtime_changed =
            v2_stat.mtime_sec != v1_stat.mtime_sec || v2_stat.mtime_nsec != v1_stat.mtime_nsec;
        require(ctime_changed && mtime_changed,
                "in-place same-length overwrite must advance FileStatIdentity ctime and mtime");
    }

    // Verified host.json read
    const std::filesystem::path host_json = root / "host.json";
    {
        std::ofstream out(host_json, std::ios::binary);
        out << "{\"apiVersion\":\"workerlet/host-v2\"}\n";
    }
#if !defined(_WIN32)
    require(chmod(host_json.c_str(), 0600) == 0, "chmod host.json failed");
#endif
    std::string cfg_text;
    require(read_verified_host_config_file(host_json.string(), &cfg_text, &error),
            "read_verified_host_config_file failed: " + error);
    require(cfg_text.find("workerlet/host-v2") != std::string::npos,
            "read_verified_host_config_file content mismatch");
}

#if defined(_WIN32)
void test_win32_long_path_concurrent_replace_and_dacls(const std::filesystem::path& root) {
    ManagedDir root_dir;
    std::string error;
    require(ManagedDir::open_verified_root(root.string(), &root_dir, &error),
            "win32 open_verified_root failed: " + error);

    // 1. Long path > 260 characters via internal \\?\ anchor
    ManagedDir cursor;
    require(root_dir.ensure_verified_subdir("longpath", &cursor, &error),
            "ensure longpath failed: " + error);
    for (int i = 0; i < 6; ++i) {
        ManagedDir next;
        const std::string seg = "segment_" + std::to_string(i) + "_" + std::string(40, 'x');
        require(cursor.ensure_verified_subdir(seg, &next, &error),
                "deep subdir (>260 chars) failed at depth " + std::to_string(i) + ": " + error);
        cursor = std::move(next);
    }
    require(cursor.write_exclusive_file("active.json", "{\"v\":1}", true, &error),
            "long-path write_exclusive_file failed: " + error);
    require(cursor.write_exclusive_file("active.json.tmp", "{\"v\":2}", true, &error),
            "long-path write tmp failed: " + error);
    require(cursor.atomic_replace_file("active.json.tmp", "active.json", &error),
            "long-path atomic_replace_file failed: " + error);
    std::vector<std::uint8_t> long_bytes;
    require(cursor.read_regular_file("active.json", 128, &long_bytes) == ManagedFsError::kOk &&
                std::string(long_bytes.begin(), long_bytes.end()) == "{\"v\":2}",
            "long-path read back mismatch");

    // 2. Concurrent-read atomic active.json replace (FILE_SHARE_DELETE)
    ManagedDir repl_dir;
    require(root_dir.ensure_verified_subdir("concurrent", &repl_dir, &error),
            "ensure concurrent failed");
    require(repl_dir.write_exclusive_file("active.json", "gen-v1", true, &error),
            "write gen-v1 failed");
    const std::filesystem::path active_path = root / "concurrent" / "active.json";
    const HANDLE reader = CreateFileW(active_path.wstring().c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(reader != INVALID_HANDLE_VALUE, "cannot open concurrent reader handle");
    require(repl_dir.write_exclusive_file("active.json.tmp", "gen-v2", true, &error),
            "write gen-v2 tmp failed");
    require(repl_dir.atomic_replace_file("active.json.tmp", "active.json", &error),
            "atomic_replace_file failed while concurrent reader held FILE_SHARE_DELETE handle: " +
                error);
    CloseHandle(reader);
    std::vector<std::uint8_t> repl_bytes;
    require(repl_dir.read_regular_file("active.json", 64, &repl_bytes) == ManagedFsError::kOk &&
                std::string(repl_bytes.begin(), repl_bytes.end()) == "gen-v2",
            "concurrent replace did not publish gen-v2");

    // 3. Strict allowlist NTFS DACL: Authenticated Users (S-1-5-11) read must fail 0700 check
    const std::filesystem::path auth_users_dir = root / "bad-auth-users";
    std::filesystem::create_directory(auth_users_dir);
    stamp_owner_only_dir(auth_users_dir);
    add_sid_ace_to_dir(auth_users_dir, WinAuthenticatedUserSid, FILE_GENERIC_READ);
    ManagedDir rejected_dir;
    require(!ManagedDir::open_verified_root(auth_users_dir.string(), &rejected_dir, &error),
            "ManagedDir must reject directory granting Authenticated Users read access");

    // 4. Strict allowlist write-DACL: Authenticated Users write must fail bindings 0755 check
    const std::filesystem::path auth_users_write_dir = root / "bad-auth-users-write";
    std::filesystem::create_directory(auth_users_write_dir);
    stamp_owner_only_dir(auth_users_write_dir);
    add_sid_ace_to_dir(auth_users_write_dir, WinAuthenticatedUserSid, FILE_GENERIC_WRITE);
    const HANDLE h_write_dir =
        CreateFileW(auth_users_write_dir.wstring().c_str(), READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    require(h_write_dir != INVALID_HANDLE_VALUE, "open auth_users_write_dir failed");
    const bool write_ok =
        workerlet::host::validate_win32_no_non_owner_write_dacl(h_write_dir, "bindings", &error);
    CloseHandle(h_write_dir);
    require(!write_ok, "validate_win32_no_non_owner_write_dacl must reject Authenticated Users");

    // 5. PR26-P1-2: TrustedKeyStore must reject key files writable by
    //    Authenticated Users and reject NTFS Alternate Data Stream paths.
    {
        const std::filesystem::path bad_key = auth_users_write_dir / "prod.pub";
        {
            std::ofstream out(bad_key, std::ios::binary);
            std::string key32(32, 'K');
            out.write(key32.data(), 32);
        }
        const std::vector<workerlet::host::TrustedKeyDescriptor> bad_descs = {
            {"k1", bad_key.string()},
        };
        std::string key_err;
        auto store = workerlet::host::TrustedKeyStore::load(bad_descs, &key_err);
        require(store.size() == 0,
                "TrustedKeyStore must reject key file writable by Authenticated Users");

        const std::vector<workerlet::host::TrustedKeyDescriptor> ads_descs = {
            {"k2", bad_key.string() + ":stream"},
        };
        auto ads_store = workerlet::host::TrustedKeyStore::load(ads_descs, &key_err);
        require(ads_store.size() == 0, "TrustedKeyStore must reject NTFS ADS key paths");
    }
}

void test_win32_admin_af_unix_security(const std::filesystem::path& root) {
    std::string my_sid;
    std::string error;
    require(workerlet::host::query_current_process_user_sid(&my_sid, &error),
            "query_current_process_user_sid failed: " + error);
    require(my_sid.rfind("S-1-", 0) == 0, "unexpected SID format: " + my_sid);

    // 1. remove_stale_socket MUST refuse to delete a regular file
    const std::filesystem::path regular_victim = root / "victim.json";
    {
        std::ofstream out(regular_victim, std::ios::binary);
        out << "DO_NOT_DELETE";
    }
    AdminSocketOptions victim_opts;
    victim_opts.path = regular_victim.string();
    victim_opts.mode = 0600;
    int victim_fd = -1;
    require(!open_admin_listener(victim_opts, &victim_fd, &error) && victim_fd < 0,
            "open_admin_listener must fail when path is an existing regular file");
    {
        std::ifstream in(regular_victim, std::ios::binary);
        std::string contents((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
        require(contents == "DO_NOT_DELETE",
                "remove_stale_socket corrupted or deleted a regular file!");
    }

    // 2. Permissive parent directory (Authenticated Users) must fail open_admin_listener
    const std::filesystem::path bad_parent = root / "bad-sock-parent";
    std::filesystem::create_directory(bad_parent);
    stamp_owner_only_dir(bad_parent);
    add_sid_ace_to_dir(bad_parent, WinAuthenticatedUserSid, FILE_GENERIC_READ);
    AdminSocketOptions bad_sock;
    bad_sock.path = (bad_parent / "admin.sock").string();
    bad_sock.mode = 0600;
    int bad_fd = -1;
    require(!open_admin_listener(bad_sock, &bad_fd, &error) && bad_fd < 0,
            "open_admin_listener must reject permissive parent DACL");

    // 3. Direct AF_UNIX accept + SIO_AF_UNIX_GETPEERPID diagnostic check
    const std::filesystem::path sock_dir = root / "sock";
    std::filesystem::create_directory(sock_dir);
    stamp_owner_only_dir(sock_dir);
    {
        const std::filesystem::path direct_sock = sock_dir / "direct.sock";
        AdminSocketOptions direct_opts;
        direct_opts.path = direct_sock.string();
        direct_opts.mode = 0600;
        int listener_fd = -1;
        std::string direct_err;
        require(open_admin_listener(direct_opts, &listener_fd, &direct_err),
                "direct open_admin_listener failed: " + direct_err);
        const int cli_fd = workerlet::win32::create_socket_fd(AF_UNIX);
        require(cli_fd >= 0, "direct create AF_UNIX client failed");
        struct sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, direct_sock.string().data(), direct_sock.string().size());
        require(workerlet::win32::connect_fd(
                    cli_fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0,
                "direct connect_fd failed");
        const int srv_fd = accept_admin_connection(listener_fd);
        require(srv_fd >= 0, "direct accept_admin_connection failed");
        AdminPeerCredentials peer;
        std::string cred_err;
        const bool cred_ok = query_admin_peer_credentials(srv_fd, &peer, &cred_err);
        require(cred_ok, "direct query_admin_peer_credentials failed: " + cred_err);
        require(peer.user_sid == my_sid,
                "direct peer SID mismatch: got=" + peer.user_sid + " expected=" + my_sid);
        close(srv_fd);
        close(cli_fd);
        close(listener_fd);
        (void)DeleteFileW(direct_sock.wstring().c_str());
    }

    // 4. Real AF_UNIX AdminService + SIO_AF_UNIX_GETPEERPID Peer-SID allow/deny + cleanup
    const std::filesystem::path sock_path = sock_dir / "admin.sock";

    const auto round_trip_admin = [&](const std::string& allowed_sid) -> std::string {
        StubAdminBackend backend;
        AdminServiceOptions svc_opts;
        svc_opts.socket.path = sock_path.string();
        svc_opts.socket.mode = 0600;
        svc_opts.http.api.authorization.allowed_user_sid = allowed_sid;
        svc_opts.http.header_timeout_ms = 5000;
        svc_opts.http.body_timeout_ms = 5000;
        svc_opts.http.write_timeout_ms = 5000;

        AdminService service(svc_opts, &backend);
        std::string svc_err;
        require(service.start(&svc_err), "AdminService::start failed on Windows: " + svc_err);

        const int client = workerlet::win32::create_socket_fd(AF_UNIX);
        require(client >= 0, "create AF_UNIX client failed");
        struct sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, sock_path.string().data(), sock_path.string().size());
        require(workerlet::win32::connect_fd(
                    client, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0,
                "AF_UNIX connect to Windows AdminService failed");
        const std::string req = "GET /v1/apps/orders HTTP/1.1\r\nHost: local\r\n\r\n";
        require(workerlet::win32::send_fd(client, req.data(), req.size(), 0) ==
                    static_cast<ssize_t>(req.size()),
                "AF_UNIX send failed");
        std::string response;
        char buf[1024];
        for (;;) {
            const ssize_t n = workerlet::win32::read_fd(client, buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            response.append(buf, static_cast<std::size_t>(n));
        }
        close(client);

        service.request_stop();
        require(service.wait(&svc_err), "AdminService::wait failed: " + svc_err);
        require(!std::filesystem::exists(sock_path),
                "AdminService::wait did not remove its own AF_UNIX socket");
        return response;
    };

    const std::string ok_resp = round_trip_admin(my_sid);
    require(ok_resp.find("HTTP/1.1 200") != std::string::npos,
            "matching Peer-SID must return HTTP 200, got: " + ok_resp);

    const std::string deny_resp = round_trip_admin("S-1-5-21-0-0-0-9999");
    require(deny_resp.find("HTTP/1.1 403") != std::string::npos,
            "mismatched Peer-SID must return HTTP 403, got: " + deny_resp);
}
#endif

} // namespace

int main() {
    test_generation_dir_and_component_grammar();
    test_path_and_template_grammar();
    const std::filesystem::path root = create_temp_root();
    test_managed_dir_core_and_case_exactness(root);
#if defined(_WIN32)
    test_win32_long_path_concurrent_replace_and_dacls(root);
    test_win32_admin_af_unix_security(root);
#endif
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::cout << "PASS: host_managed_fs" << std::endl;
    return 0;
}
