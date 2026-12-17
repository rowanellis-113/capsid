#include "common/sandbox_win32_token.h"

#if defined(_WIN32)

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <vector>

namespace capsid {
namespace win32_sandbox {

namespace {

bool utf8_to_wide_windows_path(const std::string& utf8, std::wstring* out) {
    if (out == nullptr || utf8.empty()) {
        return false;
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), NULL, 0);
    if (needed <= 0) {
        return false;
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), &wide[0], needed) != needed) {
        return false;
    }
    for (size_t i = 0; i < wide.size(); ++i) {
        if (wide[i] == L'/') {
            wide[i] = L'\\';
        }
    }
    *out = std::move(wide);
    return true;
}

} // namespace

bool create_strict_primary_token(const StrictTokenOptions& options, HANDLE* out_token,
                                 std::string* error) {
    if (out_token == NULL) {
        return false;
    }
    *out_token = NULL;
    HANDLE proc_tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY |
                              TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_PRIVILEGES,
                          &proc_tok)) {
        if (error) {
            *error = "OpenProcessToken failed: " + std::to_string(GetLastError());
        }
        return false;
    }

    DWORD user_len = 0;
    (void)GetTokenInformation(proc_tok, TokenUser, NULL, 0, &user_len);
    std::vector<BYTE> user_buf(user_len);
    if (user_len == 0 ||
        !GetTokenInformation(proc_tok, TokenUser, user_buf.data(), user_len, &user_len)) {
        const DWORD err = GetLastError();
        CloseHandle(proc_tok);
        if (error) {
            *error = "GetTokenInformation(TokenUser) failed: " + std::to_string(err);
        }
        return false;
    }
    TOKEN_USER* tu = reinterpret_cast<TOKEN_USER*>(user_buf.data());

    DWORD grp_len = 0;
    (void)GetTokenInformation(proc_tok, TokenGroups, NULL, 0, &grp_len);
    std::vector<BYTE> grp_buf(grp_len);
    if (grp_len == 0 ||
        !GetTokenInformation(proc_tok, TokenGroups, grp_buf.data(), grp_len, &grp_len)) {
        const DWORD err = GetLastError();
        CloseHandle(proc_tok);
        if (error) {
            *error = "GetTokenInformation(TokenGroups) failed: " + std::to_string(err);
        }
        return false;
    }
    TOKEN_GROUPS* tg = reinterpret_cast<TOKEN_GROUPS*>(grp_buf.data());

    PSID sid_everyone = NULL;
    PSID sid_users = NULL;
    if (!ConvertStringSidToSidA("S-1-1-0", &sid_everyone) ||
        !ConvertStringSidToSidA("S-1-5-32-545", &sid_users)) {
        if (sid_everyone)
            LocalFree(sid_everyone);
        if (sid_users)
            LocalFree(sid_users);
        CloseHandle(proc_tok);
        if (error) {
            *error = "ConvertStringSidToSidA failed";
        }
        return false;
    }

    std::vector<SID_AND_ATTRIBUTES> disable_sids;
    std::vector<SID_AND_ATTRIBUTES> restrict_sids;
    if (!options.keep_current_user) {
        SID_AND_ATTRIBUTES user_entry = {tu->User.Sid, 0};
        disable_sids.push_back(user_entry);
    }
    for (DWORD i = 0; i < tg->GroupCount; ++i) {
        const DWORD attrs = tg->Groups[i].Attributes;
        if ((attrs & SE_GROUP_INTEGRITY) != 0) {
            continue;
        }
        if ((attrs & SE_GROUP_LOGON_ID) != 0) {
            if (!options.keep_current_user) {
                SID_AND_ATTRIBUTES logon_entry = {tg->Groups[i].Sid, 0};
                restrict_sids.push_back(logon_entry);
            }
            continue;
        }
        if (EqualSid(tg->Groups[i].Sid, sid_everyone) || EqualSid(tg->Groups[i].Sid, sid_users)) {
            continue;
        }
        SID_AND_ATTRIBUTES grp_entry = {tg->Groups[i].Sid, 0};
        disable_sids.push_back(grp_entry);
    }
    if (!options.keep_current_user) {
        SID_AND_ATTRIBUTES ev_entry = {sid_everyone, 0};
        SID_AND_ATTRIBUTES us_entry = {sid_users, 0};
        restrict_sids.push_back(ev_entry);
        restrict_sids.push_back(us_entry);
    }

    HANDLE primary = NULL;
    const BOOL restricted_ok = CreateRestrictedToken(
        proc_tok, DISABLE_MAX_PRIVILEGE, static_cast<DWORD>(disable_sids.size()),
        disable_sids.empty() ? NULL : disable_sids.data(), 0, NULL,
        static_cast<DWORD>(restrict_sids.size()),
        restrict_sids.empty() ? NULL : restrict_sids.data(), &primary);
    const DWORD restricted_err = restricted_ok ? 0 : GetLastError();
    LocalFree(sid_everyone);
    LocalFree(sid_users);
    CloseHandle(proc_tok);
    if (!restricted_ok || primary == NULL) {
        if (error) {
            *error = "CreateRestrictedToken failed: " + std::to_string(restricted_err);
        }
        return false;
    }

    // DISABLE_MAX_PRIVILEGE already removes every privilege except
    // SeChangeNotifyPrivilege (bypass traverse checking), which ntdll's PE
    // loader requires on Windows to load non-KnownDlls (USERENV.dll,
    // IPHLPAPI.DLL, dbghelp.dll) at process startup without STATUS_DLL_NOT_FOUND
    // (0xC0000135). SeChangeNotifyPrivilege grants zero read/write access to
    // any object whose DACL denies the restricted token.

    // Apply Low Mandatory Integrity Level (S-1-16-4096) directly on primary
    // BEFORE spawn. Windows requires Low IL (not Untrusted S-1-16-0) for
    // kernelbase/ntdll DllMain and Winsock \Device\Afd initialization; combined
    // with CurrentUser + Administrators disabled and restricted SIDs
    // {Everyone, Users, Logon} + 0 privileges, %USERPROFILE% reads and all
    // Medium/High-IL disk & registry writes fail with ERROR_ACCESS_DENIED (5).
    const char* target_il_sddl = "S-1-16-4096";
    PSID il_sid = NULL;
    if (!ConvertStringSidToSidA(target_il_sddl, &il_sid)) {
        const DWORD err = GetLastError();
        CloseHandle(primary);
        if (error) {
            *error = "ConvertStringSidToSidA(IL) failed: " + std::to_string(err);
        }
        return false;
    }
    TOKEN_MANDATORY_LABEL tml;
    std::memset(&tml, 0, sizeof(tml));
    tml.Label.Attributes = SE_GROUP_INTEGRITY;
    tml.Label.Sid = il_sid;
    const BOOL il_ok =
        SetTokenInformation(primary, TokenIntegrityLevel, &tml, sizeof(tml) + GetLengthSid(il_sid));
    const DWORD il_err = il_ok ? 0 : GetLastError();
    LocalFree(il_sid);
    if (!il_ok) {
        CloseHandle(primary);
        if (error) {
            *error = "SetTokenInformation(TokenIntegrityLevel) failed: " + std::to_string(il_err);
        }
        return false;
    }

    *out_token = primary;
    return true;
}

bool create_strict_job_object(uint64_t memory_limit_bytes, bool kill_on_job_close, HANDLE* out_job,
                              std::string* error, bool apply_ui_restrictions) {
    if (out_job == NULL) {
        return false;
    }
    *out_job = NULL;
    if (memory_limit_bytes > static_cast<uint64_t>(std::numeric_limits<SIZE_T>::max())) {
        if (error) {
            *error = "process memory limit exceeds platform range";
        }
        return false;
    }
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job == NULL) {
        if (error) {
            *error = "CreateJobObjectW failed: " + std::to_string(GetLastError());
        }
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext;
    std::memset(&ext, 0, sizeof(ext));
    ext.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    ext.BasicLimitInformation.ActiveProcessLimit = 1;
    if (kill_on_job_close) {
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    }
#if !defined(CAPSID_ASAN_BUILD) && !defined(CAPSID_SANITIZER_SANDBOX)
    if (memory_limit_bytes > 0) {
        ext.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        ext.ProcessMemoryLimit = static_cast<SIZE_T>(memory_limit_bytes);
    }
#endif
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ext, sizeof(ext))) {
        const DWORD err = GetLastError();
        CloseHandle(job);
        if (error) {
            *error = "SetInformationJobObject(Extended) failed: " + std::to_string(err);
        }
        return false;
    }
    if (apply_ui_restrictions) {
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
        std::memset(&ui, 0, sizeof(ui));
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                                 JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                                 JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                 JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                                 JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
        if (!SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui))) {
            const DWORD err = GetLastError();
            CloseHandle(job);
            if (error) {
                *error = "SetInformationJobObject(UI) failed: " + std::to_string(err);
            }
            return false;
        }
    }
    *out_job = job;
    return true;
}

bool query_current_token_state(bool* out_is_restricted, DWORD* out_integrity_rid,
                               DWORD* out_privilege_count, std::string* error) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (error) {
            *error = "OpenProcessToken(TOKEN_QUERY) failed: " + std::to_string(GetLastError());
        }
        return false;
    }
    if (out_is_restricted) {
        *out_is_restricted = (IsTokenRestricted(tok) != FALSE);
    }
    if (out_privilege_count) {
        DWORD priv_len = 0;
        (void)GetTokenInformation(tok, TokenPrivileges, NULL, 0, &priv_len);
        std::vector<BYTE> priv_buf(priv_len);
        if (priv_len >= sizeof(DWORD) &&
            GetTokenInformation(tok, TokenPrivileges, priv_buf.data(), priv_len, &priv_len)) {
            const TOKEN_PRIVILEGES* tp = reinterpret_cast<const TOKEN_PRIVILEGES*>(priv_buf.data());
            LUID change_notify_luid;
            std::memset(&change_notify_luid, 0, sizeof(change_notify_luid));
            const bool have_cn =
                LookupPrivilegeValueA(NULL, SE_CHANGE_NOTIFY_NAME, &change_notify_luid) != FALSE;
            DWORD remaining = 0;
            for (DWORD i = 0; i < tp->PrivilegeCount; ++i) {
                const LUID& luid = tp->Privileges[i].Luid;
                if (have_cn && luid.LowPart == change_notify_luid.LowPart &&
                    luid.HighPart == change_notify_luid.HighPart) {
                    continue;
                }
                if ((tp->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED) != 0 ||
                    (tp->Privileges[i].Attributes & SE_PRIVILEGE_REMOVED) == 0) {
                    ++remaining;
                }
            }
            *out_privilege_count = remaining;
        } else {
            *out_privilege_count = 0xFFFFFFFFu;
        }
    }
    if (out_integrity_rid) {
        DWORD il_len = 0;
        (void)GetTokenInformation(tok, TokenIntegrityLevel, NULL, 0, &il_len);
        std::vector<BYTE> il_buf(il_len);
        if (il_len > 0 &&
            GetTokenInformation(tok, TokenIntegrityLevel, il_buf.data(), il_len, &il_len)) {
            const TOKEN_MANDATORY_LABEL* tml =
                reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(il_buf.data());
            const UCHAR sub_count = *GetSidSubAuthorityCount(tml->Label.Sid);
            *out_integrity_rid =
                (sub_count > 0) ? *GetSidSubAuthority(tml->Label.Sid, sub_count - 1) : 0xFFFFFFFFu;
        } else {
            *out_integrity_rid = 0xFFFFFFFFu;
        }
    }
    CloseHandle(tok);
    return true;
}

bool path_requires_current_user_read(const std::string& path) {
    std::wstring wpath;
    if (!utf8_to_wide_windows_path(path, &wpath)) {
        return false;
    }
    // Probe the actual resolved filesystem object as the caller first so
    // non-existent or caller-inaccessible paths never fail open into widening
    // the worker's Restricted Token.
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const DWORD access = FILE_READ_ATTRIBUTES | (is_dir ? FILE_LIST_DIRECTORY : FILE_READ_DATA);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD flags = is_dir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
    HANDLE caller_handle =
        CreateFileW(wpath.c_str(), access, share, NULL, OPEN_EXISTING, flags, NULL);
    if (caller_handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(caller_handle);

    // Build the exact CurrentUser-disabled Low-IL restricted token and test
    // kernel DACL access via thread impersonation (handles 8.3 short names,
    // junctions/symlinks, and unset/spoofed USERPROFILE without guessing).
    StrictTokenOptions restricted_opts;
    restricted_opts.keep_current_user = false;
    HANDLE restricted_primary = NULL;
    if (!create_strict_primary_token(restricted_opts, &restricted_primary, NULL)) {
        return false;
    }
    HANDLE imp_token = NULL;
    const BOOL dup_ok = DuplicateTokenEx(restricted_primary, TOKEN_IMPERSONATE | TOKEN_QUERY, NULL,
                                         SecurityImpersonation, TokenImpersonation, &imp_token);
    CloseHandle(restricted_primary);
    if (!dup_ok || imp_token == NULL) {
        return false;
    }
    if (!ImpersonateLoggedOnUser(imp_token)) {
        CloseHandle(imp_token);
        return false;
    }
    HANDLE probe_handle =
        CreateFileW(wpath.c_str(), access, share, NULL, OPEN_EXISTING, flags, NULL);
    const DWORD probe_err = (probe_handle == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    if (probe_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(probe_handle);
    }
    (void)RevertToSelf();
    CloseHandle(imp_token);
    return probe_handle == INVALID_HANDLE_VALUE && probe_err == ERROR_ACCESS_DENIED;
}

bool directory_allows_low_integrity_write(const std::string& dir_path, std::string* error) {
    std::wstring target;
    if (!utf8_to_wide_windows_path(dir_path, &target)) {
        if (error) {
            *error = "invalid UTF-8 write path";
        }
        return false;
    }
    std::string display_path = dir_path;
    const DWORD attrs = GetFileAttributesW(target.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD rc = GetLastError();
        if (rc != ERROR_FILE_NOT_FOUND && rc != ERROR_PATH_NOT_FOUND) {
            if (error) {
                *error = "cannot inspect write path '" + dir_path + "'";
            }
            return false;
        }
    }
    // A file grant, including a file that has yet to be created, needs its
    // containing directory. Preserve the trailing slash on a drive root.
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        const size_t sep = target.rfind(L'\\');
        if (sep == std::wstring::npos) {
            if (error) {
                *error = "write path has no parent directory";
            }
            return false;
        }
        const bool root = sep == 0 || (sep == 2 && target[1] == L':');
        target.resize(sep + (root ? 1 : 0));
        display_path.resize(dir_path.find_last_of("/\\") + (root ? 1 : 0));
    }
    PACL sacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    const DWORD rc = GetNamedSecurityInfoW(
        target.c_str(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, NULL, NULL, NULL, &sacl, &sd);
    if (rc != ERROR_SUCCESS) {
        if (error) {
            *error = "cannot inspect Mandatory Integrity Label on write directory '" + dir_path +
                     "'. Run icacls \"" + display_path + "\" /setintegritylevel (OI)(CI)L";
        }
        return false;
    }
    DWORD rid = SECURITY_MANDATORY_MEDIUM_RID;
    if (sacl != NULL) {
        ACL_SIZE_INFORMATION info;
        std::memset(&info, 0, sizeof(info));
        if (GetAclInformation(sacl, &info, sizeof(info), AclSizeInformation)) {
            for (DWORD i = 0; i < info.AceCount; ++i) {
                LPVOID ace_ptr = NULL;
                if (GetAce(sacl, i, &ace_ptr)) {
                    const ACE_HEADER* hdr = static_cast<const ACE_HEADER*>(ace_ptr);
                    if (hdr->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE &&
                        (hdr->AceFlags & INHERIT_ONLY_ACE) == 0) {
                        const SYSTEM_MANDATORY_LABEL_ACE* label_ace =
                            static_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(ace_ptr);
                        PSID sid = reinterpret_cast<PSID>(const_cast<DWORD*>(&label_ace->SidStart));
                        const UCHAR count = *GetSidSubAuthorityCount(sid);
                        if (count > 0) {
                            rid = *GetSidSubAuthority(sid, count - 1);
                            break;
                        }
                    }
                }
            }
        }
    }
    if (sd != NULL) {
        LocalFree(sd);
    }
    if (rid > SECURITY_MANDATORY_LOW_RID) {
        if (error) {
            *error = "Windows strict sandbox write directory '" + dir_path +
                     "' lacks Low Mandatory Integrity Label. Run icacls \"" + display_path +
                     "\" /setintegritylevel (OI)(CI)L";
        }
        return false;
    }
    return true;
}

} // namespace win32_sandbox
} // namespace capsid

#endif // defined(_WIN32)
