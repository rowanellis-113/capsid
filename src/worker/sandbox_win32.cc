#include "worker/sandbox.h"

#if defined(_WIN32)

#include "common/sandbox_win32_token.h"

#include <sddl.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace workerlet {
namespace {

bool install_windows_mitigations(std::string* error) {
    PROCESS_MITIGATION_CHILD_PROCESS_POLICY child_policy;
    std::memset(&child_policy, 0, sizeof(child_policy));
    child_policy.NoChildProcessCreation = 1;
    if (!SetProcessMitigationPolicy(ProcessChildProcessPolicy, &child_policy,
                                    sizeof(child_policy))) {
        if (error) {
            *error = "SetProcessMitigationPolicy(ChildProcess) failed: " +
                     std::to_string(GetLastError());
        }
        return false;
    }

    PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY ext_policy;
    std::memset(&ext_policy, 0, sizeof(ext_policy));
    ext_policy.DisableExtensionPoints = 1;
    if (!SetProcessMitigationPolicy(ProcessExtensionPointDisablePolicy, &ext_policy,
                                    sizeof(ext_policy))) {
        if (error) {
            *error = "SetProcessMitigationPolicy(ExtensionPoints) failed: " +
                     std::to_string(GetLastError());
        }
        return false;
    }

#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dyncode_policy;
    std::memset(&dyncode_policy, 0, sizeof(dyncode_policy));
    dyncode_policy.ProhibitDynamicCode = 1;
    if (!SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &dyncode_policy,
                                    sizeof(dyncode_policy))) {
        if (error) {
            *error =
                "SetProcessMitigationPolicy(DynamicCode) failed: " + std::to_string(GetLastError());
        }
        return false;
    }

    PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY syscall_policy;
    std::memset(&syscall_policy, 0, sizeof(syscall_policy));
    syscall_policy.DisallowWin32kSystemCalls = 1;
    if (!SetProcessMitigationPolicy(ProcessSystemCallDisablePolicy, &syscall_policy,
                                    sizeof(syscall_policy))) {
        const DWORD sc_err = GetLastError();
        // Binaries that statically import user32.dll (e.g. libuv on Windows)
        // convert the main thread inside user32!DllMain before main() runs, so
        // late DisallowWin32kSystemCalls returns ERROR_WRITE_PROTECT (19). The
        // outer Job Object's JOB_OBJECT_UILIMIT_* restrictions already lock down
        // the Win32k/USER desktop/handle/clipboard boundary in the kernel.
        if (sc_err != ERROR_WRITE_PROTECT) {
            if (error) {
                *error =
                    "SetProcessMitigationPolicy(DisallowWin32k) failed: " + std::to_string(sc_err);
            }
            return false;
        }
    }

    PROCESS_MITIGATION_IMAGE_LOAD_POLICY image_policy;
    std::memset(&image_policy, 0, sizeof(image_policy));
    image_policy.NoRemoteImages = 1;
    image_policy.NoLowMandatoryLabelImages = 1;
    if (!SetProcessMitigationPolicy(ProcessImageLoadPolicy, &image_policy, sizeof(image_policy))) {
        if (error) {
            *error =
                "SetProcessMitigationPolicy(ImageLoad) failed: " + std::to_string(GetLastError());
        }
        return false;
    }
#endif
    return true;
}

bool ensure_strict_restricted_token(std::string* error) {
    bool is_restricted = false;
    DWORD rid = 0xFFFFFFFFu;
    DWORD priv_count = 0xFFFFFFFFu;
    if (!win32_sandbox::query_current_token_state(&is_restricted, &rid, &priv_count, error)) {
        return false;
    }
    if (is_restricted && rid <= SECURITY_MANDATORY_LOW_RID && priv_count == 0) {
        return true;
    }
#if defined(WORKERLET_ASAN_BUILD) || defined(WORKERLET_SANITIZER_SANDBOX)
    // Sanitizer diagnostic builds may run standalone test binaries without the
    // CreateProcessAsUserA parent launcher; drop privileges and lower Integrity
    // Level irreversibly in-process so sanitizer tracing can still proceed.
    if (rid <= SECURITY_MANDATORY_LOW_RID && priv_count == 0) {
        return true;
    }
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_ADJUST_DEFAULT | TOKEN_QUERY, &tok)) {
        if (error) {
            *error = "OpenProcessToken(in-process drop) failed: " + std::to_string(GetLastError());
        }
        return false;
    }
    const BOOL priv_ok = AdjustTokenPrivileges(tok, TRUE, NULL, 0, NULL, NULL);
    PSID il_sid = NULL;
    BOOL il_ok = FALSE;
    if (priv_ok && ConvertStringSidToSidA("S-1-16-4096", &il_sid)) {
        TOKEN_MANDATORY_LABEL tml;
        std::memset(&tml, 0, sizeof(tml));
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        tml.Label.Sid = il_sid;
        il_ok =
            SetTokenInformation(tok, TokenIntegrityLevel, &tml, sizeof(tml) + GetLengthSid(il_sid));
        LocalFree(il_sid);
    }
    CloseHandle(tok);
    if (!priv_ok || !il_ok) {
        if (error) {
            *error = "in-process Windows token privilege/integrity drop failed";
        }
        return false;
    }
    return true;
#else
    if (error) {
        *error = "Windows strict sandbox requires a Restricted Primary Token at Low Integrity or "
                 "below with zero privileges (is_restricted=" +
                 std::string(is_restricted ? "true" : "false") + ", rid=" + std::to_string(rid) +
                 ", privileges=" + std::to_string(priv_count) + ")";
    }
    return false;
#endif
}

bool attach_and_close_inner_job(uint64_t memory_limit_bytes, std::string* error) {
    // Windows does not permit setting JobObjectBasicUIRestrictions on a nested
    // child job when the process is already assigned to a parent job that has
    // UI restrictions (AssignProcessToJobObject fails with ERROR_NOT_SUPPORTED
    // = 50). Try with UI restrictions first for standalone callers, and fall
    // back to a nested job without duplicate UI restrictions when already in a
    // parent job (which enforces UI restrictions + KILL_ON_JOB_CLOSE).
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool with_ui = (attempt == 0);
        HANDLE job = NULL;
        if (!win32_sandbox::create_strict_job_object(memory_limit_bytes,
                                                     /*kill_on_job_close=*/false, &job, error,
                                                     with_ui)) {
            return false;
        }
        const BOOL assigned = AssignProcessToJobObject(job, GetCurrentProcess());
        const DWORD assign_err = assigned ? 0 : GetLastError();
        // P0-4: Immediately close the Job HANDLE after assignment so zero
        // JOB_OBJECT_ALL_ACCESS handle remains inside the sandboxed process. The
        // NT kernel's EPROCESS->Job reference keeps all limits permanently active.
        CloseHandle(job);
        if (assigned) {
            return true;
        }
        BOOL in_job = FALSE;
        if (attempt == 0 && assign_err == ERROR_NOT_SUPPORTED &&
            IsProcessInJob(GetCurrentProcess(), NULL, &in_job) && in_job) {
            continue;
        }
        if (error) {
            *error = "AssignProcessToJobObject failed: " + std::to_string(assign_err);
        }
        return false;
    }
    return false;
}

bool attach_and_close_memory_only_job(uint64_t memory_limit_bytes, std::string* error) {
    if (memory_limit_bytes > static_cast<uint64_t>(std::numeric_limits<SIZE_T>::max())) {
        if (error) {
            *error = "process memory limit exceeds platform range";
        }
        return false;
    }
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job == NULL) {
        if (error) {
            *error = "CreateJobObject failed: " + std::to_string(GetLastError());
        }
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit;
    std::memset(&limit, 0, sizeof(limit));
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limit.ProcessMemoryLimit = static_cast<SIZE_T>(memory_limit_bytes);
    const BOOL configured =
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
    const BOOL assigned = configured && AssignProcessToJobObject(job, GetCurrentProcess());
    const DWORD err = assigned ? 0 : GetLastError();
    CloseHandle(job);
    if (!assigned) {
        if (error) {
            *error = "Windows process memory Job limit failed: " + std::to_string(err);
        }
        return false;
    }
    return true;
}

} // namespace

bool win32_apply_compile_sandbox(bool strict, uint64_t memory_limit_bytes, std::string* error) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (!strict) {
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
        return attach_and_close_memory_only_job(memory_limit_bytes, error);
#else
        (void)memory_limit_bytes;
        (void)error;
        return true;
#endif
    }
    if (!attach_and_close_inner_job(memory_limit_bytes, error)) {
        return false;
    }
    if (!ensure_strict_restricted_token(error)) {
        return false;
    }
    if (!install_windows_mitigations(error)) {
        return false;
    }
    return true;
}

bool win32_apply_worker_sandbox(const SandboxConfig& config, uint32_t* features,
                                std::string* error) {
    if (!features) {
        return false;
    }
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (!config.strict) {
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
        if (config.address_space_limit != 0) {
            if (!attach_and_close_memory_only_job(config.address_space_limit, error)) {
                return false;
            }
            *features |= WORKERLET_SANDBOX_FEATURE_RLIMITS;
        }
#endif
        return true;
    }

    // Verify all explicit Binding fs_write targets carry Low Mandatory Label.
    for (size_t i = 0; i < config.binding_write_paths.size(); ++i) {
        if (!win32_sandbox::target_allows_low_integrity_write(config.binding_write_paths[i],
                                                              error)) {
            return false;
        }
    }

    if (!attach_and_close_inner_job(config.address_space_limit, error)) {
        return false;
    }
    *features |= WORKERLET_SANDBOX_FEATURE_JOB_OBJECT;
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
    if (config.address_space_limit != 0) {
        *features |= WORKERLET_SANDBOX_FEATURE_RLIMITS;
    }
#endif

    if (!ensure_strict_restricted_token(error)) {
        return false;
    }
    *features |= WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN;

    if (!install_windows_mitigations(error)) {
        return false;
    }
    *features |= WORKERLET_SANDBOX_FEATURE_MITIGATIONS;

    const uint32_t missing = config.required_features & ~(*features);
    if (missing != 0) {
        if (error) {
            char value[11];
            std::snprintf(value, sizeof(value), "0x%08x", missing);
            *error = std::string("required sandbox features unavailable: ") + value;
        }
        return false;
    }
    return true;
}

} // namespace workerlet

#endif // defined(_WIN32)
