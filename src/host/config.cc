// workerlet Host configuration validation.
//
// Fail-closed, pure validation of host.json / workerlet.json documents before
// any resource is touched. The schema is a recursive whitelist: a field is
// accepted only when this code declares it for its document kind, and every
// rejected field reports an RFC 6901 JSON Pointer to the offending value.
//
// Schema kinds: fixed objects (declared members), arrays (one element
// schema), dynamic maps (any key, one value schema), strings (optional
// exact value) and integers (optional lower bound). An empty fixed object
// accepts no members at all.
//
// Validation is phased so that the fail-closed decision does not depend on
// member iteration order:
//
//   Phase 0  reject documents larger than kMaxConfigBytes before parsing,
//            then parse with the vendored Jansson parser,
//            JSON_REJECT_DUPLICATES and the tightened JSON_PARSER_MAX_DEPTH
//            (= kMaxConfigNesting); duplicate keys, comments, trailing
//            commas, NaN/Infinity, trailing input and excessive nesting are
//            parse errors (nesting maps to kResourceLimit);
//   Phase 1  recursively reject every unknown field (pre-order, document
//            order), descending into arrays by index and dynamic maps by
//            escaped key. An unknown field wins over any type/value error
//            in a neighboring known field. Container type mismatches are
//            not descended into and are left to phase 2;
//   Phase 2  check types, required members, exact values, integer bounds
//            and cross-member equality. Array errors point at /index,
//            dynamic-map errors at the escaped key.
//
// Validation never inspects JSON text by keyword or string matching; the
// vendored Jansson parser is the only JSON front end.

#include "common/win32_compat.h"

#include "host/config.h"
#include "host/policy_compiler.h"
#include "host/request_normalization.h"
#include "host/secret_snapshot.h"
#include "host/units.h"
#include "common/json_escape.h"
#include "common/node_builtin_modules.h"
#include "host/net_target.h"

#include <jansson.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>

namespace workerlet::host {
namespace {

struct Schema;

struct Member {
    std::string_view name;
    const Schema* schema;
    bool required;
};

struct MemberPair {
    std::string_view first;
    std::string_view second;
};

struct Schema {
    enum class Kind {
        kObject,
        kString,
        kInteger,
        kArray,
        kDynamicMap,
        kBoolean,
        kOpaqueObject,   // any JSON object, any keys; size-bounded in phase 2
        kStringOrObject, // accepts either a scalar string grammar or a typed object
    };

    Kind kind;
    // kObject only: the allowed member table. An empty table is a strict
    // object: every field inside it is unknown and rejected.
    std::span<const Member> members{};
    bool required = false;
    // kString only: when non-empty, the value must equal this exact string.
    std::string_view expected_string{};
    // kInteger only: when set, the value must be at least this bound.
    std::optional<int64_t> min_value{};
    // kObject only: cross-member constraints. Both members of each pair must
    // hold equal integer values; a violation reports the object's own path.
    std::span<const MemberPair> equal_members{};
    // kArray only: the schema applied to every element.
    const Schema* element_schema = nullptr;
    // kDynamicMap only: the schema applied to every value; keys are free.
    const Schema* dynamic_value_schema = nullptr;
    // Named content grammar for kString values and kDynamicMap keys; empty
    // means unconstrained. Unknown grammar names fail closed.
    std::string_view grammar{};
    // kObject only: exactly one of the two members must be present; a
    // violation reports the object's own path.
    std::span<const MemberPair> exactly_one_pairs{};
    // kString only: inclusive byte-length cap (0 = unbounded); violations
    // map to kResourceLimit at the value path.
    std::size_t max_bytes = 0;
    // kDynamicMap only: inclusive member-count cap (0 = unbounded);
    // violations map to kResourceLimit at the map path.
    std::size_t max_members = 0;
    // kString only: when non-empty, the value must be one of these exact
    // strings (for example, the supported routing modes).
    std::span<const std::string_view> allowed_strings{};
    // kArray of strings only: element values must be pairwise distinct
    // (duplicate-permission rejection for manifest module/profile lists).
    bool unique_elements = false;
    // kArray only: minimum required element count (0 = empty arrays allowed).
    std::size_t min_elements = 0;
    // kInteger only: when set, the value must be at most this bound.
    std::optional<int64_t> max_value{};
};

// --- Leaf schemas ---

constexpr Schema kStringSchema{Schema::Kind::kString};
constexpr Schema kBooleanSchema{Schema::Kind::kBoolean};
constexpr Schema kPositiveIntegerSchema{Schema::Kind::kInteger, {}, false, {}, 1};

// Single-version clean-cut apiVersion schemas (AGENTS.md #1):
// workerlet/host-v3, workerlet/app-v4, and workerlet/binding-v2.
// All prior versions (host-v1/v2, app-v1/v2/v3, binding-v1) are rejected at
// /apiVersion with an actionable upgrade diagnostic.
constexpr Schema kHostApiVersionSchema{Schema::Kind::kString, {}, false, "workerlet/host-v3"};
constexpr Schema kAppApiVersionSchema{Schema::Kind::kString, {}, false, "workerlet/app-v4"};

// array<string>: the most common collection in both documents.
constexpr Schema kStringArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kStringSchema,
};

// Host allowlist entries use the Runtime's exact/one-trailing-'*' grammar.
constexpr Schema kEnvironmentPatternSchema{
    .kind = Schema::Kind::kString,
    .grammar = "environment-pattern",
};
constexpr Schema kEnvironmentPatternArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kEnvironmentPatternSchema,
};

// --- Environment request schemas ---
//
// Grammar rules mirror workerlet::capability_policy::valid_env_pattern /
// valid_env_name (src/capability_policy.cc), the Runtime authority.
// Environment values and secret keys are additionally bounded here so the
// App document cannot request what the Runtime snapshot compiler rejects.

constexpr Schema kEnvironmentValueSchema{
    .kind = Schema::Kind::kString,
    .grammar = "environment-value",
    .max_bytes = kMaxEnvironmentValueBytes,
};
constexpr Schema kSecretKeyIdSchema{
    .kind = Schema::Kind::kString,
    .grammar = "secret-key",
};

// env entries: exactly one of value/valueFrom must be present.
constexpr std::array kEnvEntryMembers{
    Member{"value", &kEnvironmentValueSchema, false},
    Member{"valueFrom", &kSecretKeyIdSchema, false},
};
constexpr std::array kEnvEntryExclusivePairs{
    MemberPair{"value", "valueFrom"},
};
constexpr Schema kEnvEntrySchema{
    .kind = Schema::Kind::kObject,
    .members = kEnvEntryMembers,
    .exactly_one_pairs = kEnvEntryExclusivePairs,
};

constexpr Schema kEnvMapSchema{
    .kind = Schema::Kind::kDynamicMap,
    .dynamic_value_schema = &kEnvEntrySchema,
    .grammar = "environment-name",
    .max_members = kMaxEnvironmentEntries,
};

constexpr std::array kFsReadMembers{
    Member{"allow", &kStringArraySchema, false},
    Member{"deny", &kStringArraySchema, false},
};
constexpr Schema kFsReadSchema{Schema::Kind::kObject, std::span<const Member>(kFsReadMembers)};

constexpr std::array kFsMembers{
    Member{"read", &kFsReadSchema, false},
};
constexpr Schema kFsSchema{Schema::Kind::kObject, std::span<const Member>(kFsMembers)};

constexpr std::array kStorageMembers{
    Member{"namespaces", &kStringArraySchema, false},
};
constexpr Schema kStorageSchema{Schema::Kind::kObject, std::span<const Member>(kStorageMembers)};

// --- Binding v1 schemas (docs/design/bindings-v1.md §2) -----------

constexpr Schema kNetTargetStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "net-target",
};
constexpr Schema kNetTargetArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kNetTargetStringSchema,
};
constexpr Schema kBindingEnvStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "environment-name",
};
constexpr Schema kBindingEnvArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kBindingEnvStringSchema,
};

// The opaque binding config member: any JSON object, any keys. Bounded by
// its compact serialized byte size (kMaxBindingConfigBytes) in phase 2;
// depth is bounded by the parser's document nesting limit.
constexpr Schema kOpaqueObjectSchema{Schema::Kind::kOpaqueObject};

constexpr std::array kBindingNetMembers{
    Member{"allow", &kNetTargetArraySchema, false},
};
constexpr Schema kBindingNetSchema{Schema::Kind::kObject,
                                   std::span<const Member>(kBindingNetMembers)};

constexpr std::array kBindingFsMembers{
    Member{"read", &kStringArraySchema, false},
    Member{"write", &kStringArraySchema, false},
};
constexpr Schema kBindingFsSchema{Schema::Kind::kObject,
                                  std::span<const Member>(kBindingFsMembers)};

constexpr std::array kBindingSecretMembers{
    Member{"valueFrom", &kSecretKeyIdSchema, true},
};
constexpr Schema kBindingSecretSchema{Schema::Kind::kObject,
                                      std::span<const Member>(kBindingSecretMembers)};
constexpr Schema kBindingSecretsSchema{
    .kind = Schema::Kind::kDynamicMap,
    .dynamic_value_schema = &kBindingSecretSchema,
    .grammar = "secret-key",
};

// --- Config v2 orthogonal schemas (docs/design/config-v2.md §§2-4) ------

constexpr Schema kNonEmptyStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "non-empty",
};
constexpr Schema kSecretTemplateStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "secret-template",
};
constexpr Schema kTcpEndpointStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "tcp-endpoint",
};
constexpr Schema kPublicOriginStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "public-origin",
};
constexpr Schema kEntryNameStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "entry-name",
};
constexpr Schema kHealthPathStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "health-path",
};
constexpr Schema kSizeStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "size",
};
constexpr Schema kDurationStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "duration",
};
constexpr Schema kStrictModeStringSchema{
    Schema::Kind::kString,
    {},
    false,
    "strict",
};
constexpr std::string_view kRoutingModesV2[] = {
    "path",
    "subdomain",
    "header",
    "single",
};
constexpr Schema kRoutingModeV2Schema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kRoutingModesV2),
};
constexpr Schema kNonNegativeIntegerSchema{Schema::Kind::kInteger, {}, false, {}, 0};

constexpr Schema kOutboundTargetStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "outbound-target",
};
constexpr Schema kOutboundTargetArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kOutboundTargetStringSchema,
};
constexpr Schema kPosixCanonicalPathSchema{
    .kind = Schema::Kind::kString,
    .grammar = "posix-canonical-path",
};

constexpr std::array kHostPathsV3Members{
    Member{"applications", &kNonEmptyStringSchema, false},
    Member{"state", &kNonEmptyStringSchema, false},
    Member{"secrets", &kSecretTemplateStringSchema, false},
    Member{"bindings", &kNonEmptyStringSchema, false},
};
constexpr Schema kHostPathsV3Schema{Schema::Kind::kObject,
                                    std::span<const Member>(kHostPathsV3Members)};

constexpr std::array kAdminV3Members{
    Member{"unix", &kNonEmptyStringSchema, false},
};
constexpr Schema kAdminV3Schema{Schema::Kind::kObject, std::span<const Member>(kAdminV3Members)};

// Canonical kebab-case portable guarantee tokens + canonical snake_case OS
// mechanism tokens. Legacy aliases (strict, strict-base, *-ns, cgroup-v2)
// and fake/C-SDK-only tokens (pid_namespace, network_namespace) are rejected
// at the schema boundary.
constexpr std::string_view kIsolationTopLevelRequiredTokens[] = {
    "platform-strict", "fs-isolation",   "syscall-filter",  "process-containment",
    "rlimits",         "no_new_privs",   "seccomp",         "landlock",
    "cgroup_v2",       "user_namespace", "mount_namespace", "ipc_namespace",
    "uts_namespace",   "seatbelt",       "job_object",      "restricted_token",
    "mitigations",
};
constexpr Schema kIsolationTopLevelTokenSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kIsolationTopLevelRequiredTokens),
};
constexpr Schema kIsolationTopLevelRequiredSchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kIsolationTopLevelTokenSchema,
    .unique_elements = true,
};

constexpr std::string_view kIsolationLinuxRequiredTokens[] = {
    "rlimits",        "no_new_privs",    "seccomp",       "landlock",      "cgroup_v2",
    "user_namespace", "mount_namespace", "ipc_namespace", "uts_namespace",
};
constexpr Schema kIsolationLinuxTokenSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kIsolationLinuxRequiredTokens),
};
constexpr Schema kIsolationLinuxRequiredSchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kIsolationLinuxTokenSchema,
    .unique_elements = true,
};
constexpr std::array kIsolationLinuxV3Members{
    Member{"cgroupRoot", &kPosixCanonicalPathSchema, false},
    Member{"required", &kIsolationLinuxRequiredSchema, false},
};
constexpr Schema kIsolationLinuxV3Schema{Schema::Kind::kObject,
                                         std::span<const Member>(kIsolationLinuxV3Members)};

constexpr std::string_view kIsolationMacosRequiredTokens[] = {
    "rlimits",
    "no_new_privs",
    "seatbelt",
};
constexpr Schema kIsolationMacosTokenSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kIsolationMacosRequiredTokens),
};
constexpr Schema kIsolationMacosRequiredSchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kIsolationMacosTokenSchema,
    .unique_elements = true,
};
constexpr std::array kIsolationMacosV3Members{
    Member{"required", &kIsolationMacosRequiredSchema, false},
};
constexpr Schema kIsolationMacosV3Schema{Schema::Kind::kObject,
                                         std::span<const Member>(kIsolationMacosV3Members)};

constexpr std::string_view kIsolationWindowsRequiredTokens[] = {
    "job_object",
    "restricted_token",
    "mitigations",
};
constexpr Schema kIsolationWindowsTokenSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kIsolationWindowsRequiredTokens),
};
constexpr Schema kIsolationWindowsRequiredSchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kIsolationWindowsTokenSchema,
    .unique_elements = true,
};
constexpr std::array kIsolationWindowsV3Members{
    Member{"required", &kIsolationWindowsRequiredSchema, false},
};
constexpr Schema kIsolationWindowsV3Schema{Schema::Kind::kObject,
                                           std::span<const Member>(kIsolationWindowsV3Members)};

constexpr std::array kIsolationV3Members{
    Member{"mode", &kStrictModeStringSchema, false},
    Member{"required", &kIsolationTopLevelRequiredSchema, false},
    Member{"linux", &kIsolationLinuxV3Schema, false},
    Member{"macos", &kIsolationMacosV3Schema, false},
    Member{"windows", &kIsolationWindowsV3Schema, false},
};
constexpr Schema kIsolationV3Schema{Schema::Kind::kObject,
                                    std::span<const Member>(kIsolationV3Members)};

constexpr Schema kTrustedBytecodeKeysV2Schema{
    .kind = Schema::Kind::kDynamicMap,
    .dynamic_value_schema = &kNonEmptyStringSchema,
};

constexpr std::array kRoutingV2Members{
    Member{"mode", &kRoutingModeV2Schema, true},
    Member{"suffix", &kStringSchema, false},
    Member{"header", &kStringSchema, false},
};
constexpr Schema kRoutingV2Schema{Schema::Kind::kObject,
                                  std::span<const Member>(kRoutingV2Members)};

constexpr std::array kListenerLimitV2Members{
    Member{"connections", &kPositiveIntegerSchema, false},
    Member{"headerSize", &kSizeStringSchema, false},
    Member{"headerTimeout", &kDurationStringSchema, false},
    Member{"bodyIdleTimeout", &kDurationStringSchema, false},
    Member{"streamIdleTimeout", &kDurationStringSchema, false},
    Member{"writeTimeout", &kDurationStringSchema, false},
    Member{"channels", &kPositiveIntegerSchema, false},
};
constexpr Schema kListenerLimitV2Schema{Schema::Kind::kObject,
                                        std::span<const Member>(kListenerLimitV2Members)};

constexpr std::array kCorsV2Members{
    Member{"allowedOrigins", &kStringArraySchema, true},
    Member{"allowedMethods", &kStringArraySchema, true},
    Member{"allowedHeaders", &kStringArraySchema, true},
    Member{"maxAge", &kDurationStringSchema, false},
    Member{"allowCredentials", &kBooleanSchema, false},
};
constexpr Schema kCorsV2Schema{Schema::Kind::kObject, std::span<const Member>(kCorsV2Members)};

constexpr std::array kListenerV2Members{
    Member{"name", &kNonEmptyStringSchema, true},
    Member{"tcp", &kTcpEndpointStringSchema, true},
    Member{"publicOrigin", &kPublicOriginStringSchema, false},
    Member{"trusted", &kBooleanSchema, false},
    Member{"routing", &kRoutingV2Schema, true},
    Member{"limits", &kListenerLimitV2Schema, false},
    Member{"cors", &kCorsV2Schema, false},
};
constexpr Schema kListenerV2Schema{Schema::Kind::kObject,
                                   std::span<const Member>(kListenerV2Members)};
constexpr Schema kListenerV2ArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kListenerV2Schema,
    .min_elements = 1,
};

constexpr std::string_view kEngineOperations[] = {
    "eval",
    "wasm",
};
constexpr Schema kEngineOperationSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kEngineOperations),
};
constexpr Schema kEngineOperationArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kEngineOperationSchema,
    .unique_elements = true,
};
constexpr std::array kEnginePermissionsMembers{
    Member{"deny", &kEngineOperationArraySchema, false},
};
constexpr Schema kEnginePermissionsSchema{Schema::Kind::kObject,
                                          std::span<const Member>(kEnginePermissionsMembers)};

constexpr std::array kHostPermissionsV2Members{
    Member{"modules", &kStringArraySchema, false},
    Member{"environmentNames", &kEnvironmentPatternArraySchema, false},
    Member{"fsReadRoots", &kStringArraySchema, false},
    Member{"fetchTargets", &kOutboundTargetArraySchema, false},
    Member{"storageNamespaces", &kStringArraySchema, false},
    Member{"stdioStreams", &kStringArraySchema, false},
    Member{"engine", &kEnginePermissionsSchema, false},
};
constexpr Schema kHostPermissionsV2Schema{Schema::Kind::kObject,
                                          std::span<const Member>(kHostPermissionsV2Members)};

// Symmetric 8-leaf tiers shared identically across defaults, maximums and App.
constexpr std::array kWorkerV2Members{
    Member{"memoryMax", &kSizeStringSchema, false},
    Member{"jsHeap", &kSizeStringSchema, false},
    Member{"fileDescriptors", &kPositiveIntegerSchema, false},
};
constexpr Schema kWorkerV2Schema{Schema::Kind::kObject, std::span<const Member>(kWorkerV2Members)};

constexpr Schema kTailTimeoutDurationSchema{
    .kind = Schema::Kind::kString,
    .grammar = "tail-timeout-duration",
};
constexpr Schema kBindingEnvNameSchema{
    .kind = Schema::Kind::kString,
    .grammar = "binding-env-name",
};

constexpr std::array kRequestV4Members{
    Member{"timeout", &kDurationStringSchema, false},
    Member{"maxInflight", &kPositiveIntegerSchema, false},
    Member{"tailTimeout", &kTailTimeoutDurationSchema, false},
};
constexpr Schema kRequestV4Schema{Schema::Kind::kObject,
                                  std::span<const Member>(kRequestV4Members)};

constexpr std::array kPoolV2Members{
    Member{"workers", &kPositiveIntegerSchema, false},
    Member{"minReady", &kNonNegativeIntegerSchema, false},
    Member{"maxWorkers", &kPositiveIntegerSchema, false},
    Member{"idleTimeout", &kDurationStringSchema, false},
    Member{"queueRequests", &kNonNegativeIntegerSchema, false},
    Member{"queueTimeout", &kDurationStringSchema, false},
};
constexpr Schema kPoolV2Schema{Schema::Kind::kObject, std::span<const Member>(kPoolV2Members)};

constexpr Schema kCompatibilityDateSchema{
    .kind = Schema::Kind::kString,
    .grammar = "compatibility-date",
};
constexpr std::string_view kCompatibilityFlags[] = {
    "nodejs_compat",
    "service_worker_syntax",
};
constexpr Schema kCompatibilityFlagSchema{
    .kind = Schema::Kind::kString,
    .allowed_strings = std::span<const std::string_view>(kCompatibilityFlags),
};
constexpr Schema kCompatibilityFlagsArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kCompatibilityFlagSchema,
    .unique_elements = true,
};
constexpr std::array kCompatibilityV3Members{
    Member{"date", &kCompatibilityDateSchema, false},
    Member{"flags", &kCompatibilityFlagsArraySchema, false},
};
constexpr Schema kCompatibilityV3Schema{Schema::Kind::kObject,
                                        std::span<const Member>(kCompatibilityV3Members)};
constexpr std::array kHostMaximumsCompatibilityMembers{
    Member{"allowedFlags", &kCompatibilityFlagsArraySchema, false},
};
constexpr Schema kHostMaximumsCompatibilitySchema{
    Schema::Kind::kObject, std::span<const Member>(kHostMaximumsCompatibilityMembers)};

constexpr std::array kHostDefaultsV3Members{
    Member{"worker", &kWorkerV2Schema, false},
    Member{"request", &kRequestV4Schema, false},
    Member{"pool", &kPoolV2Schema, false},
    Member{"compatibility", &kCompatibilityV3Schema, false},
};
constexpr Schema kHostDefaultsV3Schema{Schema::Kind::kObject,
                                       std::span<const Member>(kHostDefaultsV3Members)};

constexpr std::array kHostMaximumsV3Members{
    Member{"worker", &kWorkerV2Schema, false},
    Member{"request", &kRequestV4Schema, false},
    Member{"pool", &kPoolV2Schema, false},
    Member{"compatibility", &kHostMaximumsCompatibilitySchema, false},
};
constexpr Schema kHostMaximumsV3Schema{Schema::Kind::kObject,
                                       std::span<const Member>(kHostMaximumsV3Members)};

constexpr Schema kWatermarkPercentSchema{
    .kind = Schema::Kind::kInteger,
    .min_value = 1,
    .max_value = 100,
};
constexpr Schema kNonNegativeDurationStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "non-negative-duration",
};
constexpr std::array kCapacityMemoryV2Members{
    Member{"limit", &kSizeStringSchema, true},
    Member{"highWatermarkPercent", &kWatermarkPercentSchema, false},
    Member{"lowWatermarkPercent", &kWatermarkPercentSchema, false},
    Member{"minResidency", &kNonNegativeDurationStringSchema, false},
    Member{"checkInterval", &kNonNegativeDurationStringSchema, false},
};
constexpr Schema kCapacityMemoryV2Schema{
    .kind = Schema::Kind::kStringOrObject,
    .members = std::span<const Member>(kCapacityMemoryV2Members),
    .grammar = "size",
};

constexpr std::array kCapacityV2Members{
    Member{"workersTotal", &kPositiveIntegerSchema, false},
    Member{"channelsTotal", &kPositiveIntegerSchema, false},
    Member{"maxChannelMessageSize", &kSizeStringSchema, false},
    Member{"channelIdleTimeout", &kDurationStringSchema, false},
    Member{"memory", &kCapacityMemoryV2Schema, false},
};
constexpr Schema kCapacityV2Schema{Schema::Kind::kObject,
                                   std::span<const Member>(kCapacityV2Members)};

constexpr std::array kTenantQuotaV2Members{
    Member{"maxWorkers", &kPositiveIntegerSchema, false},
    Member{"minSoftMemory", &kSizeStringSchema, false},
    Member{"hardMemory", &kSizeStringSchema, false},
};
constexpr Schema kTenantQuotaV2Schema{Schema::Kind::kObject,
                                      std::span<const Member>(kTenantQuotaV2Members)};
constexpr Schema kTenantOverridesV2Schema{
    .kind = Schema::Kind::kDynamicMap,
    .dynamic_value_schema = &kTenantQuotaV2Schema,
    .grammar = "tenant-id",
};
constexpr std::array kTenancyV2Members{
    Member{"defaultQuota", &kTenantQuotaV2Schema, false},
    Member{"overrides", &kTenantOverridesV2Schema, false},
};
constexpr Schema kTenancyV2Schema{Schema::Kind::kObject,
                                  std::span<const Member>(kTenancyV2Members)};

constexpr std::array kCrashBudgetV2Members{
    Member{"maxEvents", &kPositiveIntegerSchema, false},
    Member{"window", &kDurationStringSchema, false},
};
constexpr Schema kCrashBudgetV2Schema{Schema::Kind::kObject,
                                      std::span<const Member>(kCrashBudgetV2Members)};

constexpr std::array kRecoveryHealthCheckV2Members{
    Member{"interval", &kDurationStringSchema, false},
    Member{"failures", &kPositiveIntegerSchema, false},
};
constexpr Schema kRecoveryHealthCheckV2Schema{
    Schema::Kind::kObject, std::span<const Member>(kRecoveryHealthCheckV2Members)};

constexpr std::array kRecoveryV2Members{
    Member{"crashBudget", &kCrashBudgetV2Schema, false},
    Member{"healthCheck", &kRecoveryHealthCheckV2Schema, false},
};
constexpr Schema kRecoveryV2Schema{Schema::Kind::kObject,
                                   std::span<const Member>(kRecoveryV2Members)};

constexpr std::array kHostV3Members{
    Member{"apiVersion", &kHostApiVersionSchema, true},
    Member{"paths", &kHostPathsV3Schema, false},
    Member{"admin", &kAdminV3Schema, false},
    Member{"isolation", &kIsolationV3Schema, false},
    Member{"trustedBytecodeKeys", &kTrustedBytecodeKeysV2Schema, false},
    Member{"listeners", &kListenerV2ArraySchema, true},
    Member{"permissions", &kHostPermissionsV2Schema, false},
    Member{"defaults", &kHostDefaultsV3Schema, false},
    Member{"maximums", &kHostMaximumsV3Schema, false},
    Member{"capacity", &kCapacityV2Schema, false},
    Member{"tenancy", &kTenancyV2Schema, false},
    Member{"recovery", &kRecoveryV2Schema, false},
};
constexpr Schema kHostV3Schema{Schema::Kind::kObject, std::span<const Member>(kHostV3Members)};

constexpr std::array kFetchV2Members{
    Member{"allow", &kOutboundTargetArraySchema, false},
};
constexpr Schema kFetchV2Schema{Schema::Kind::kObject, std::span<const Member>(kFetchV2Members)};

constexpr std::array kAppPermissionsV4Members{
    Member{"modules", &kStringArraySchema, false},
    Member{"env", &kEnvMapSchema, false},
    Member{"fs", &kFsSchema, false},
    Member{"fetch", &kFetchV2Schema, false},
    Member{"storage", &kStorageSchema, false},
    Member{"stdio", &kStringArraySchema, false},
    Member{"engine", &kEnginePermissionsSchema, false},
};
constexpr Schema kAppPermissionsV4Schema{Schema::Kind::kObject,
                                         std::span<const Member>(kAppPermissionsV4Members)};

constexpr std::array kBindingNetV2Members{
    Member{"allow", &kOutboundTargetArraySchema, false},
};
constexpr Schema kBindingNetV2Schema{Schema::Kind::kObject,
                                     std::span<const Member>(kBindingNetV2Members)};

constexpr std::array kBindingPermissionsV2Members{
    Member{"net", &kBindingNetV2Schema, false},
    Member{"fs", &kBindingFsSchema, false},
    Member{"env", &kBindingEnvArraySchema, false},
    Member{"stdio", &kStringArraySchema, false},
};
constexpr Schema kBindingPermissionsV2Schema{Schema::Kind::kObject,
                                             std::span<const Member>(kBindingPermissionsV2Members)};

constexpr std::array kBindingEntryV4Members{
    Member{"envName", &kBindingEnvNameSchema, false},
    Member{"permissions", &kBindingPermissionsV2Schema, false},
    Member{"config", &kOpaqueObjectSchema, false},
    Member{"secrets", &kBindingSecretsSchema, false},
};
constexpr Schema kBindingEntryV4Schema{Schema::Kind::kObject,
                                       std::span<const Member>(kBindingEntryV4Members)};
constexpr Schema kBindingsV4Schema{
    .kind = Schema::Kind::kDynamicMap,
    .dynamic_value_schema = &kBindingEntryV4Schema,
    .grammar = "binding-id",
};

constexpr std::array kHealthCheckV2Members{
    Member{"path", &kHealthPathStringSchema, true},
    Member{"timeout", &kDurationStringSchema, false},
};
constexpr Schema kHealthCheckV2Schema{Schema::Kind::kObject,
                                      std::span<const Member>(kHealthCheckV2Members)};

constexpr std::array kAppV4Members{
    Member{"apiVersion", &kAppApiVersionSchema, true},
    Member{"entry", &kEntryNameStringSchema, false},
    Member{"compatibility", &kCompatibilityV3Schema, false},
    Member{"permissions", &kAppPermissionsV4Schema, false},
    Member{"bindings", &kBindingsV4Schema, false},
    Member{"worker", &kWorkerV2Schema, false},
    Member{"request", &kRequestV4Schema, false},
    Member{"pool", &kPoolV2Schema, false},
    Member{"healthCheck", &kHealthCheckV2Schema, false},
};
constexpr Schema kAppV4Schema{Schema::Kind::kObject, std::span<const Member>(kAppV4Members)};

// --- Binding manifest schemas (workerlet/binding-v2) ---------------------

constexpr Schema kBindingManifestApiVersionSchema{
    Schema::Kind::kString, {}, false, "workerlet/binding-v2"};
constexpr Schema kSandboxProfileStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "sandbox-profile",
};
constexpr Schema kSandboxRequiresSchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kSandboxProfileStringSchema,
    .unique_elements = true,
};
constexpr std::array kBindingManifestSandboxMembers{
    Member{"requires", &kSandboxRequiresSchema, false},
};
constexpr Schema kBindingManifestSandboxSchema{
    Schema::Kind::kObject, std::span<const Member>(kBindingManifestSandboxMembers)};

constexpr Schema kBindingModuleStringSchema{
    .kind = Schema::Kind::kString,
    .grammar = "binding-module",
};
constexpr Schema kBindingModuleArraySchema{
    .kind = Schema::Kind::kArray,
    .element_schema = &kBindingModuleStringSchema,
    .unique_elements = true,
};
constexpr std::array kBindingManifestPermissionsMembers{
    Member{"modules", &kBindingModuleArraySchema, true},
    Member{"net", &kBindingNetSchema, false},
    Member{"fs", &kBindingFsSchema, false},
    Member{"env", &kBindingEnvArraySchema, false},
    Member{"stdio", &kStringArraySchema, false},
};
constexpr Schema kBindingManifestPermissionsSchema{
    Schema::Kind::kObject, std::span<const Member>(kBindingManifestPermissionsMembers)};
constexpr std::array kBindingManifestMembers{
    Member{"apiVersion", &kBindingManifestApiVersionSchema, true},
    Member{"sandbox", &kBindingManifestSandboxSchema, false},
    Member{"permissions", &kBindingManifestPermissionsSchema, true},
};
constexpr Schema kBindingManifestSchema{Schema::Kind::kObject,
                                        std::span<const Member>(kBindingManifestMembers)};

std::string_view peek_api_version(const json_t* root) {
    const json_t* api = json_object_get(root, "apiVersion");
    if (api == nullptr || !json_is_string(api)) {
        return {};
    }
    return std::string_view(json_string_value(api), json_string_length(api));
}

const Member* find_member(const Schema& schema, std::string_view key) {
    for (const Member& member : schema.members) {
        if (member.name == key) {
            return &member;
        }
    }
    return nullptr;
}

inline std::string escape_pointer_component(std::string_view component) {
    return workerlet::json_pointer_escape(component);
}

// Environment name/pattern grammars mirror
// workerlet::capability_policy::valid_env_pattern / valid_env_name
// (src/capability_policy.cc) — the Runtime is the authority for what a Host
// allowlist entry may look like. Any divergence here would let the Host
// accept a pattern the Runtime cannot honor.
bool valid_environment_pattern(std::string_view value) {
    if (value.empty() || value.size() > kMaxEnvironmentNameBytes) {
        return false;
    }
    std::size_t limit = value.size();
    if (value.back() == '*') {
        --limit;
    }
    if (limit == 0) {
        return value == "*";
    }
    const unsigned char first = static_cast<unsigned char>(value[0]);
    if (!(std::isalpha(first) || first == '_')) {
        return false;
    }
    for (std::size_t index = 0; index < limit; ++index) {
        const unsigned char ch = static_cast<unsigned char>(value[index]);
        if (!(std::isalnum(ch) || ch == '_')) {
            return false;
        }
    }
    return value.find('*') == std::string_view::npos || value.find('*') == value.size() - 1;
}

bool valid_environment_name_internal(std::string_view value) {
    return value.find('*') == std::string_view::npos && valid_environment_pattern(value);
}

// Secret key IDs: exactly [A-Za-z0-9._-], no empty component ("..", leading '.',
// or trailing '.'), 1..kMaxSecretKeyBytes. No other punctuation is allowed.
bool valid_secret_key_id(std::string_view value) {
    return value.size() <= kMaxSecretKeyBytes && valid_secret_key_id_ascii(value);
}

// Environment values may be any UTF-8 text without embedded NUL bytes.
bool valid_environment_value(std::string_view bytes) {
    return bytes.find('\0') == std::string_view::npos;
}

// --- Binding v1 grammars (§2.1-§2.3, §3.3, §4.1) ------------------------

// The §4.1 sandbox profile names are fixed by the workerlet build. An unknown
// name is rejected before it can reach the sandbox launcher.
constexpr std::string_view kSandboxProfiles[] = {
    "network-client", "filesystem-read", "filesystem-write", "filesystem-watch", "sqlite", "wasi",
};

bool is_sandbox_profile(std::string_view value) {
    return std::find(std::begin(kSandboxProfiles), std::end(kSandboxProfiles), value) !=
           std::end(kSandboxProfiles);
}

// The §3.3 grantable-module set, restricted to what this TJS build dispatches
// behind public workerlet aliases. Upstream tjs:* names are implementation
// details and fail closed in package manifests. User facades with ambient
// authority are also never grantable to the Binding Runtime.
constexpr std::string_view kBindingKnownModules[] = {
    "workerlet:assert",        "workerlet:getopts", "workerlet:hashing", "workerlet:internal/core",
    "workerlet:internal/path", "workerlet:ipaddr",  "workerlet:path",    "workerlet:readline",
    "workerlet:sqlite",        "workerlet:utils",   "workerlet:uuid",    "workerlet:wasi",
};

bool is_binding_module(std::string_view value) {
    return std::find(std::begin(kBindingKnownModules), std::end(kBindingKnownModules), value) !=
           std::end(kBindingKnownModules);
}

bool valid_port(std::string_view port) {
    if (port.empty() || port.size() > 5) {
        return false;
    }
    std::uint32_t value = 0;
    for (const char c : port) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<std::uint32_t>(c - '0');
    }
    return value >= 1 && value <= 65535;
}

bool valid_hostname(std::string_view host) {
    // Optional single leading wildcard label.
    if (!host.empty() && host.front() == '*') {
        if (host.size() < 2 || host[1] != '.') {
            return false;
        }
        host.remove_prefix(2);
    }
    if (host.empty() || host.size() > 253) {
        return false;
    }
    std::size_t start = 0;
    for (std::size_t index = 0; index <= host.size(); ++index) {
        if (index < host.size() && host[index] != '.') {
            continue;
        }
        const std::size_t label_size = index - start;
        if (label_size == 0 || label_size > 63 || host[start] == '-' || host[index - 1] == '-') {
            return false;
        }
        for (std::size_t label_index = start; label_index < index; ++label_index) {
            const unsigned char ch = static_cast<unsigned char>(host[label_index]);
            if (!(std::isalnum(ch) || ch == '-')) {
                return false;
            }
        }
        start = index + 1;
    }
    return true;
}

// A digit/dot/slash-only host must be a literal IPv4 address or an IPv4
// CIDR block; an IP-shaped typo can never silently become a hostname.
bool valid_numeric_host(std::string_view host) {
    const std::size_t slash = host.find('/');
    const std::string_view address = host.substr(0, slash);
    std::uint32_t prefix = 0;
    if (slash != std::string_view::npos) {
        std::string_view prefix_text = host.substr(slash + 1);
        if (prefix_text.empty()) {
            return false;
        }
        for (const char c : prefix_text) {
            if (c < '0' || c > '9') {
                return false;
            }
            prefix = prefix * 10 + static_cast<std::uint32_t>(c - '0');
            if (prefix > 32) {
                return false;
            }
        }
    }
    struct in_addr parsed;
    if (inet_pton(AF_INET, std::string(address).c_str(), &parsed) != 1) {
        return false;
    }
    return slash == std::string_view::npos || prefix <= 32;
}

bool parse_ipv6_literal(std::string_view address, in6_addr* parsed) {
    // Some native parsers accept an interface zone and omit it from the
    // resulting address. The Host grammar permits only the literal address;
    // check its alphabet before native validation/canonicalization.
    if (address.empty() || !std::all_of(address.begin(), address.end(), [](char c) {
            return c == ':' || c == '.' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                   (c >= 'A' && c <= 'F');
        }))
        return false;
    return inet_pton(AF_INET6, std::string(address).c_str(), parsed) == 1;
}

bool valid_bracketed_ipv6(std::string_view host) {
    const std::size_t slash = host.find('/');
    const std::string_view address = host.substr(0, slash);
    if (slash != std::string_view::npos) {
        std::uint32_t prefix = 0;
        for (const char c : host.substr(slash + 1)) {
            if (c < '0' || c > '9') {
                return false;
            }
            prefix = prefix * 10 + static_cast<std::uint32_t>(c - '0');
            if (prefix > 128) {
                return false;
            }
        }
    }
    struct in6_addr parsed;
    return parse_ipv6_literal(address, &parsed);
}

bool valid_host_spec(std::string_view host) {
    if (host.empty()) {
        return false;
    }
    if (host == "*") {
        return true;
    }
    const bool numeric = std::all_of(host.begin(), host.end(), [](char c) {
        const unsigned char ch = static_cast<unsigned char>(c);
        return std::isdigit(ch) || c == '.' || c == '/';
    });
    if (numeric) {
        return valid_numeric_host(host);
    }
    return valid_hostname(host);
}

// Net target: <host>[:<port>] where <host> is "*", a hostname (optional
// leading "*." label), an IPv4 address, an IPv4 CIDR block, or a bracketed
// IPv6 address with an optional prefix. The single explicit port is
// 1..65535; ranges and wildcard ports are rejected.
bool valid_net_target(std::string_view target) {
    if (target.empty()) {
        return false;
    }
    if (target.front() == '[') {
        const std::size_t close = target.find(']');
        if (close == std::string_view::npos || close + 1 >= target.size() ||
            target[close + 1] != ':') {
            return false;
        }
        return valid_bracketed_ipv6(target.substr(1, close - 1)) &&
               valid_port(target.substr(close + 2));
    }
    const std::size_t colon = target.find(':');
    if (colon == std::string_view::npos || target.find(':', colon + 1) != std::string_view::npos) {
        return false;
    }
    return valid_host_spec(target.substr(0, colon)) && valid_port(target.substr(colon + 1));
}

bool parse_decimal_ports(std::string_view ports, std::vector<std::uint16_t>* out) {
    if (ports.empty()) {
        return false;
    }
    std::size_t begin = 0;
    for (;;) {
        const auto comma = ports.find(',', begin);
        const auto part = ports.substr(
            begin, comma == std::string_view::npos ? std::string_view::npos : comma - begin);
        if (part.empty()) {
            return false;
        }
        std::uint32_t value = 0;
        for (const char digit : part) {
            if (digit < '0' || digit > '9') {
                return false;
            }
            value = value * 10 + static_cast<unsigned>(digit - '0');
            if (value > 65535) {
                return false;
            }
        }
        if (value == 0) {
            return false;
        }
        if (out != nullptr) {
            out->push_back(static_cast<std::uint16_t>(value));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        begin = comma + 1;
    }
    return true;
}

bool split_outbound_target(std::string_view text, std::string* canonical_host_out,
                           std::string_view* ports_out, bool* has_ports_out) {
    if (text.empty() || text.find('\0') != std::string_view::npos) {
        return false;
    }
    std::string canonical_host;
    std::string_view ports;
    bool has_ports = false;
    if (text.front() == '[') {
        const std::size_t close = text.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        const std::string_view inner = text.substr(1, close - 1);
        if (!valid_bracketed_ipv6(inner)) {
            return false;
        }
        const std::size_t slash = inner.find('/');
        const std::string literal(inner.substr(0, slash));
        in6_addr address;
        char canonical[INET6_ADDRSTRLEN];
        if (!parse_ipv6_literal(literal, &address) ||
            !inet_ntop(AF_INET6, &address, canonical, sizeof(canonical))) {
            return false;
        }
        canonical_host = canonical;
        if (slash != std::string_view::npos) {
            canonical_host.append(inner.substr(slash));
        }
        if (close + 1 < text.size()) {
            if (text[close + 1] != ':') {
                return false;
            }
            ports = text.substr(close + 2);
            has_ports = true;
        }
    } else {
        const std::size_t colon = text.find(':');
        if (text.find(']') != std::string_view::npos) {
            return false;
        }
        const std::string_view host = text.substr(0, colon);
        if (!valid_host_spec(host)) {
            return false;
        }
        canonical_host = std::string(host);
        if (colon != std::string_view::npos) {
            if (text.find(':', colon + 1) != std::string_view::npos) {
                return false;
            }
            ports = text.substr(colon + 1);
            has_ports = true;
        }
    }
    if (canonical_host_out != nullptr) {
        *canonical_host_out = std::move(canonical_host);
    }
    if (ports_out != nullptr) {
        *ports_out = ports;
    }
    if (has_ports_out != nullptr) {
        *has_ports_out = has_ports;
    }
    return true;
}

bool valid_posix_canonical_path(std::string_view value) {
    if (value.empty() || value.size() > 4096U || value.front() != '/') {
        return false;
    }
    if (value == "/") {
        return true;
    }
    if (value.back() == '/') {
        return false;
    }
    for (const char c : value) {
        const unsigned char ch = static_cast<unsigned char>(c);
        if (ch < 0x20U || ch == 0x7fU || c == '\\') {
            return false;
        }
    }
    std::size_t pos = 1;
    while (pos < value.size()) {
        const std::size_t slash = value.find('/', pos);
        const std::string_view seg =
            slash == std::string_view::npos ? value.substr(pos) : value.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return true;
}

bool valid_entry_name(std::string_view value) {
    if (value.empty() || value.size() > 255 || value == "." || value == ".." ||
        value.find('/') != std::string_view::npos || value.find('\\') != std::string_view::npos ||
        value.find(':') != std::string_view::npos || value.find('\0') != std::string_view::npos) {
        return false;
    }
    return value.find("..") == std::string_view::npos;
}

// Dispatches the named grammar; an unknown grammar name fails closed.
bool matches_grammar(std::string_view grammar, std::string_view value) {
    if (grammar == "environment-name") {
        return valid_environment_name_internal(value);
    }
    if (grammar == "binding-env-name") {
        return valid_environment_name_internal(value) && value != "__proto__";
    }
    if (grammar == "environment-pattern") {
        return valid_environment_pattern(value);
    }
    if (grammar == "secret-key") {
        return valid_secret_key_id(value);
    }
    if (grammar == "environment-value") {
        return valid_environment_value(value);
    }
    if (grammar == "binding-id") {
        return valid_binding_id(value);
    }
    if (grammar == "net-target") {
        return valid_net_target(value);
    }
    if (grammar == "outbound-target") {
        FetchTarget parsed;
        return parse_outbound_target_text(value, &parsed);
    }
    if (grammar == "sandbox-profile") {
        return is_sandbox_profile(value);
    }
    if (grammar == "binding-module") {
        return is_binding_module(value);
    }
    if (grammar == "posix-canonical-path") {
        return valid_posix_canonical_path(value);
    }
    if (grammar == "non-empty") {
        return !value.empty();
    }
    if (grammar == "secret-template") {
        return !value.empty() && value.find("{application}") != std::string_view::npos;
    }
    if (grammar == "tcp-endpoint") {
        std::string host;
        std::uint16_t port = 0;
        return workerlet::parse_tcp_endpoint(std::string(value), &host, &port,
                                             /*allow_zero_port=*/true);
    }
    if (grammar == "public-origin") {
        std::string scheme;
        std::string authority;
        return parse_public_origin(value, &scheme, &authority);
    }
    if (grammar == "entry-name") {
        return valid_entry_name(value);
    }
    if (grammar == "health-path") {
        return !value.empty() && value.front() == '/';
    }
    if (grammar == "size") {
        std::uint64_t bytes = 0;
        return units::parse_size_bytes(value, &bytes, /*allow_bare_bytes=*/false) && bytes > 0;
    }
    if (grammar == "duration") {
        std::uint64_t ms = 0;
        return units::parse_duration_ms(value, &ms, /*allow_hours=*/false) && ms > 0 &&
               ms <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    }
    if (grammar == "non-negative-duration") {
        std::uint64_t ms = 0;
        return units::parse_duration_ms(value, &ms, /*allow_hours=*/false) &&
               ms <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    }
    if (grammar == "tail-timeout-duration") {
        std::uint64_t ms = 0;
        return units::parse_duration_ms(value, &ms, /*allow_hours=*/false) &&
               ms <= kMaxTailTimeoutMs;
    }
    if (grammar == "tenant-id") {
        return valid_tenant_id(value);
    }
    if (grammar == "compatibility-date") {
        return workerlet::is_valid_compatibility_date(value);
    }
    return false;
}

// Whether phase 1 should descend into `node` as a child of `schema`.
bool can_descend(const Schema& schema, json_t* node) {
    return (schema.kind == Schema::Kind::kObject && json_is_object(node)) ||
           (schema.kind == Schema::Kind::kStringOrObject && json_is_object(node)) ||
           (schema.kind == Schema::Kind::kArray && json_is_array(node)) ||
           (schema.kind == Schema::Kind::kDynamicMap && json_is_object(node));
}

// Phase 1: reject the first unknown field in pre-order document order.
// Recursion descends into arrays by index and dynamic maps by escaped key;
// values with deferred type errors are skipped here and handled in phase 2.
// Recursion depth is bounded by the schema depth, never by the input.
bool check_unknown_fields(const Schema& schema, json_t* node, const std::string& path,
                          ConfigError& error) {
    switch (schema.kind) {
    case Schema::Kind::kObject:
    case Schema::Kind::kStringOrObject:
        if (!json_is_object(node)) {
            return true;
        }
        for (void* iter = json_object_iter(node); iter != nullptr;
             iter = json_object_iter_next(node, iter)) {
            // Explicit-length key handling is defensive. The upstream parser
            // currently rejects NUL object keys even with JSON_ALLOW_NUL; keep
            // the check below so a future parser-policy change cannot cause
            // silent C-string truncation.
            const std::string_view key(json_object_iter_key(iter), json_object_iter_key_len(iter));
            if (key.find('\0') != std::string_view::npos) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "object key contains a NUL byte";
                return false;
            }
            const Member* member = find_member(schema, key);
            if (member == nullptr) {
                error.code = ConfigErrorCode::kUnknownField;
                error.path = path + "/" + escape_pointer_component(key);
                error.message = "unknown configuration field";
                return false;
            }
            if (can_descend(*member->schema, json_object_iter_value(iter))) {
                const std::string child_path = path + "/" + escape_pointer_component(member->name);
                if (!check_unknown_fields(*member->schema, json_object_iter_value(iter), child_path,
                                          error)) {
                    return false;
                }
            }
        }
        return true;
    case Schema::Kind::kArray:
        if (!json_is_array(node)) {
            return true;
        }
        for (size_t i = 0; i < json_array_size(node); ++i) {
            const std::string child_path = path + "/" + std::to_string(i);
            if (!check_unknown_fields(*schema.element_schema, json_array_get(node, i), child_path,
                                      error)) {
                return false;
            }
        }
        return true;
    case Schema::Kind::kDynamicMap:
        if (!json_is_object(node)) {
            return true;
        }
        for (void* iter = json_object_iter(node); iter != nullptr;
             iter = json_object_iter_next(node, iter)) {
            const std::string_view key(json_object_iter_key(iter), json_object_iter_key_len(iter));
            if (key.find('\0') != std::string_view::npos) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "object key contains a NUL byte";
                return false;
            }
            const std::string child_path = path + "/" + escape_pointer_component(key);
            if (!check_unknown_fields(*schema.dynamic_value_schema, json_object_iter_value(iter),
                                      child_path, error)) {
                return false;
            }
        }
        return true;
    case Schema::Kind::kString:
    case Schema::Kind::kInteger:
    case Schema::Kind::kBoolean:
    case Schema::Kind::kOpaqueObject:
        return true; // leaves (opaque objects accept any key)
    }
    return true;
}

bool validate_string_leaf(const Schema& schema, json_t* node, const std::string& path,
                          ConfigError& error) {
    if (!json_is_string(node)) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = path;
        error.message = "expected a JSON string";
        return false;
    }
    // Byte-aware view: json_string_length() preserves embedded NULs that
    // a C-string comparison would silently truncate. Every string value
    // rejects NUL bytes first with the field path; NUL object keys never
    // reach this code because the upstream parser rejects them.
    const std::string_view value =
        std::string_view(json_string_value(node), json_string_length(node));
    if (value.find('\0') != std::string_view::npos) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = path;
        error.message = "value contains a NUL byte";
        return false;
    }
    if (!schema.expected_string.empty() && value != schema.expected_string) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = path;
        if (path == "/apiVersion") {
            error.message = "unsupported apiVersion \"" + std::string(value) +
                            "\"; workerlet requires \"" + std::string(schema.expected_string) +
                            "\"";
        } else {
            error.message = "unsupported value";
        }
        return false;
    }
    if (!schema.allowed_strings.empty() &&
        std::find(schema.allowed_strings.begin(), schema.allowed_strings.end(), value) ==
            schema.allowed_strings.end()) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = path;
        error.message = "unsupported value";
        return false;
    }
    if (!schema.grammar.empty() && !matches_grammar(schema.grammar, value)) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = path;
        error.message = schema.grammar == "entry-name"
                            ? "entry must be a plain file name inside the app directory"
                            : "unsupported value";
        return false;
    }
    if (schema.max_bytes != 0 && value.size() > schema.max_bytes) {
        error.code = ConfigErrorCode::kResourceLimit;
        error.path = path;
        error.message = "value exceeds the size limit";
        return false;
    }
    return true;
}

// Phase 2: types, required members, exact values, integer bounds and
// cross-member equality. The unknown-field sweep guarantees every fixed
// object key here is declared, so member lookup cannot fail; the
// fail-closed branch below is defensive only.
bool validate_values(const Schema& schema, json_t* node, const std::string& path,
                     ConfigError& error) {
    switch (schema.kind) {
    case Schema::Kind::kStringOrObject:
        if (json_is_string(node)) {
            return validate_string_leaf(schema, node, path, error);
        }
        if (!json_is_object(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON string or object";
            return false;
        }
        [[fallthrough]];
    case Schema::Kind::kObject: {
        if (!json_is_object(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON object";
            return false;
        }
        for (void* iter = json_object_iter(node); iter != nullptr;
             iter = json_object_iter_next(node, iter)) {
            const std::string_view key(json_object_iter_key(iter), json_object_iter_key_len(iter));
            if (key.find('\0') != std::string_view::npos) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "object key contains a NUL byte";
                return false;
            }
            const Member* member = find_member(schema, key);
            if (member == nullptr) {
                error.code = ConfigErrorCode::kUnknownField;
                error.path = path + "/" + escape_pointer_component(key);
                error.message = "unknown configuration field";
                return false;
            }
            const std::string child_path = path + "/" + escape_pointer_component(member->name);
            if (!validate_values(*member->schema, json_object_iter_value(iter), child_path,
                                 error)) {
                return false;
            }
        }
        for (const Member& member : schema.members) {
            if (member.required && !json_object_get(node, std::string(member.name).c_str())) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path + "/" + escape_pointer_component(member.name);
                error.message = "missing required field";
                return false;
            }
        }
        for (const MemberPair& pair : schema.equal_members) {
            const json_t* first_value = json_object_get(node, std::string(pair.first).c_str());
            const json_t* second_value = json_object_get(node, std::string(pair.second).c_str());
            if (first_value != nullptr && second_value != nullptr &&
                json_integer_value(first_value) != json_integer_value(second_value)) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "cross-field values must be equal";
                return false;
            }
        }
        for (const MemberPair& pair : schema.exactly_one_pairs) {
            const bool first_present =
                json_object_get(node, std::string(pair.first).c_str()) != nullptr;
            const bool second_present =
                json_object_get(node, std::string(pair.second).c_str()) != nullptr;
            if (first_present == second_present) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "exactly one of the two fields is required";
                return false;
            }
        }
        return true;
    }
    case Schema::Kind::kArray:
        if (!json_is_array(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON array";
            return false;
        }
        if (schema.element_schema == nullptr) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "internal schema error";
            return false;
        }
        if (schema.min_elements != 0 && json_array_size(node) < schema.min_elements) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a non-empty JSON array";
            return false;
        }
        for (size_t i = 0; i < json_array_size(node); ++i) {
            const std::string child_path = path + "/" + std::to_string(i);
            if (!validate_values(*schema.element_schema, json_array_get(node, i), child_path,
                                 error)) {
                return false;
            }
        }
        if (schema.unique_elements) {
            std::unordered_set<std::string> seen;
            for (size_t i = 0; i < json_array_size(node); ++i) {
                const json_t* element = json_array_get(node, i);
                if (!json_is_string(element)) {
                    continue; // type errors were already reported
                }
                const std::string_view value(json_string_value(element),
                                             json_string_length(element));
                if (!seen.insert(std::string(value)).second) {
                    error.code = ConfigErrorCode::kInvalidValue;
                    error.path = path + "/" + std::to_string(i);
                    error.message = "duplicate entry";
                    return false;
                }
            }
        }
        return true;
    case Schema::Kind::kDynamicMap:
        if (!json_is_object(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON object";
            return false;
        }
        if (schema.dynamic_value_schema == nullptr) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "internal schema error";
            return false;
        }
        if (schema.max_members != 0 && json_object_size(node) > schema.max_members) {
            error.code = ConfigErrorCode::kResourceLimit;
            error.path = path;
            error.message = "too many entries";
            return false;
        }
        for (void* iter = json_object_iter(node); iter != nullptr;
             iter = json_object_iter_next(node, iter)) {
            const std::string_view key(json_object_iter_key(iter), json_object_iter_key_len(iter));
            if (key.find('\0') != std::string_view::npos) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "object key contains a NUL byte";
                return false;
            }
            if (!schema.grammar.empty() && !matches_grammar(schema.grammar, key)) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path + "/" + escape_pointer_component(key);
                error.message = "invalid member name";
                return false;
            }
            const std::string child_path = path + "/" + escape_pointer_component(key);
            if (!validate_values(*schema.dynamic_value_schema, json_object_iter_value(iter),
                                 child_path, error)) {
                return false;
            }
        }
        return true;
    case Schema::Kind::kString:
        return validate_string_leaf(schema, node, path, error);
    case Schema::Kind::kInteger:
        if (!json_is_integer(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON integer";
            return false;
        }
        if (schema.min_value.has_value() && json_integer_value(node) < *schema.min_value) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "value below minimum";
            return false;
        }
        if (schema.max_value.has_value() && json_integer_value(node) > *schema.max_value) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "value exceeds maximum";
            return false;
        }
        return true;
    case Schema::Kind::kBoolean:
        if (!json_is_boolean(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON boolean";
            return false;
        }
        return true;
    case Schema::Kind::kOpaqueObject:
        if (!json_is_object(node)) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = path;
            error.message = "expected a JSON object";
            return false;
        }
        // Depth is bounded by the parser's document nesting limit; the
        // member is bounded by its compact serialized byte size.
        {
            char* compact = json_dumps(node, JSON_COMPACT | JSON_ENSURE_ASCII);
            if (compact == nullptr) {
                error.code = ConfigErrorCode::kResourceLimit;
                error.path = path;
                error.message = "value exceeds the size limit";
                return false;
            }
            const std::size_t size = std::strlen(compact);
            std::free(compact);
            if (size > kMaxBindingConfigBytes) {
                error.code = ConfigErrorCode::kResourceLimit;
                error.path = path;
                error.message = "value exceeds the size limit";
                return false;
            }
        }
        return true;
    }
    error.code = ConfigErrorCode::kInvalidValue;
    error.path = path;
    error.message = "internal schema error";
    return false;
}

} // namespace

bool valid_binding_id(std::string_view value) {
    if (value.empty() || value.size() > 63) {
        return false;
    }
    if (value.front() < 'a' || value.front() > 'z') {
        return false;
    }
    for (const char c : value) {
        const unsigned char ch = static_cast<unsigned char>(c);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) {
            return false;
        }
    }
    return true;
}

bool valid_binding_env_name(std::string_view value) {
    return valid_environment_name_internal(value) && value != "__proto__";
}

namespace {

// Shared envelope: byte limit -> strict parse -> unknown fields -> values ->
// optional post-check. Every rejected document reports an RFC 6901 pointer.
ConfigValidationResult validate_document(std::size_t byte_limit, std::string_view json,
                                         const Schema& (*select_schema)(const json_t*),
                                         bool (*post_check)(json_t*, ConfigError&)) {
    ConfigValidationResult result;

    // The byte limit is inclusive and applies before any parsing.
    if (json.size() > byte_limit) {
        result.ok = false;
        result.error.code = ConfigErrorCode::kResourceLimit;
        result.error.message = "document exceeds the size limit";
        return result;
    }

    // JSON_ALLOW_NUL lets escaped \u0000 reach the value validators (which
    // reject it with a precise field path) instead of surfacing as a bare
    // parse error. NUL object keys are still rejected by the upstream
    // parser (json_error_null_byte_in_key -> kInvalidJson), and raw NUL
    // bytes in the input remain rejected by the lexer.
    json_error_t parse_error;
    json_t* root =
        json_loadb(json.data(), json.size(), JSON_REJECT_DUPLICATES | JSON_ALLOW_NUL, &parse_error);
    if (root == nullptr) {
        result.ok = false;
        const enum json_error_code parse_code = json_error_code(&parse_error);
        ConfigErrorCode code = ConfigErrorCode::kInvalidJson;
        const char* reason = "invalid JSON";
        if (parse_code == json_error_duplicate_key) {
            code = ConfigErrorCode::kDuplicateKey;
            reason = "duplicate object key";
        } else if (parse_code == json_error_stack_overflow) {
            code = ConfigErrorCode::kResourceLimit;
            reason = "document exceeds the nesting limit";
        }
        result.error.code = code;
        // A parse failure has no JSON value to point at; the pointer is the
        // document root. The message carries only positions, never input.
        result.error.message = std::string(reason) + " at line " +
                               std::to_string(parse_error.line) + " column " +
                               std::to_string(parse_error.column);
        return result;
    }

    const Schema& schema = select_schema(root);
    const std::string root_path;
    if (!check_unknown_fields(schema, root, root_path, result.error)) {
        result.ok = false;
        json_decref(root);
        return result;
    }
    result.ok = validate_values(schema, root, root_path, result.error);
    if (result.ok && post_check != nullptr) {
        result.ok = post_check(root, result.error);
    }
    json_decref(root);
    return result;
}

const Schema& select_host_schema(const json_t*) { return kHostV3Schema; }

const Schema& select_app_schema(const json_t*) { return kAppV4Schema; }

const Schema& select_binding_manifest_schema(const json_t*) { return kBindingManifestSchema; }

bool check_pool_object_consistency(const json_t* pool, const std::string& prefix,
                                   ConfigError& error) {
    if (!json_is_object(pool)) {
        return true;
    }
    const json_t* min_ready = json_object_get(pool, "minReady");
    const json_t* max_workers = json_object_get(pool, "maxWorkers");
    const json_t* workers = json_object_get(pool, "workers");
    const json_t* idle_timeout = json_object_get(pool, "idleTimeout");
    if (json_is_integer(min_ready) && json_integer_value(min_ready) > kMaxStaticPoolWorkers) {
        error.code = ConfigErrorCode::kResourceLimit;
        error.path = prefix + "/minReady";
        error.message = "static pool worker limit exceeded";
        return false;
    }
    if (json_is_integer(max_workers) && json_integer_value(max_workers) > kMaxStaticPoolWorkers) {
        error.code = ConfigErrorCode::kResourceLimit;
        error.path = prefix + "/maxWorkers";
        error.message = "static pool worker limit exceeded";
        return false;
    }
    if (json_is_integer(workers) && json_integer_value(workers) > kMaxStaticPoolWorkers) {
        error.code = ConfigErrorCode::kResourceLimit;
        error.path = prefix + "/workers";
        error.message = "static pool worker limit exceeded";
        return false;
    }
    if (workers != nullptr &&
        (min_ready != nullptr || max_workers != nullptr || idle_timeout != nullptr)) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = prefix;
        error.message = "pool.workers cannot be combined with elastic pool fields";
        return false;
    }
    if (json_is_integer(min_ready) && json_is_integer(max_workers) &&
        json_integer_value(min_ready) > json_integer_value(max_workers)) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = prefix + "/minReady";
        error.message = "pool.minReady cannot exceed pool.maxWorkers";
        return false;
    }
    return true;
}

bool check_app_consistency(json_t* root, ConfigError& error) {
    if (!check_pool_object_consistency(json_object_get(root, "pool"), "/pool", error)) {
        return false;
    }
    std::unordered_set<std::string> used_env_names;
    json_t* permissions = json_object_get(root, "permissions");
    json_t* env_map = json_is_object(permissions) ? json_object_get(permissions, "env") : nullptr;
    if (json_is_object(env_map)) {
        for (void* iter = json_object_iter(env_map); iter != nullptr;
             iter = json_object_iter_next(env_map, iter)) {
            const std::string key(json_object_iter_key(iter), json_object_iter_key_len(iter));
            if (key == "__proto__") {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = "/permissions/env/" + escape_pointer_component(key);
                error.message = "__proto__ is forbidden as an env name";
                return false;
            }
            used_env_names.insert(key);
        }
    }
    json_t* bindings = json_object_get(root, "bindings");
    if (json_is_object(bindings)) {
        std::vector<std::pair<std::string, std::string>> explicit_aliases;
        for (void* iter = json_object_iter(bindings); iter != nullptr;
             iter = json_object_iter_next(bindings, iter)) {
            const std::string binding_id(json_object_iter_key(iter),
                                         json_object_iter_key_len(iter));
            json_t* entry = json_object_iter_value(iter);
            std::string effective_name = binding_id;
            std::string path = "/bindings/" + escape_pointer_component(binding_id);
            if (json_is_object(entry)) {
                json_t* env_name = json_object_get(entry, "envName");
                if (json_is_string(env_name)) {
                    effective_name.assign(json_string_value(env_name),
                                          json_string_length(env_name));
                    path += "/envName";
                    explicit_aliases.emplace_back(binding_id, effective_name);
                }
            }
            if (!used_env_names.insert(effective_name).second) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = path;
                error.message = "env/binding name collision: " + effective_name;
                return false;
            }
        }
        if (explicit_aliases.size() > kMaxModuleWorkerBindingEnvEntries ||
            module_worker_hello_ext_body_size(explicit_aliases) > kMaxModuleWorkerHelloExtBytes) {
            error.code = ConfigErrorCode::kResourceLimit;
            error.path = "/bindings";
            error.message = "module worker kHello extension exceeds size limit";
            return false;
        }
    }
    return true;
}

bool check_host_consistency(json_t* root, ConfigError& error) {
    for (const char* tier : {"defaults", "maximums"}) {
        const json_t* tier_obj = json_object_get(root, tier);
        if (json_is_object(tier_obj)) {
            if (!check_pool_object_consistency(json_object_get(tier_obj, "pool"),
                                               std::string("/") + tier + "/pool", error)) {
                return false;
            }
        }
    }
    const json_t* defaults_obj = json_object_get(root, "defaults");
    const json_t* maximums_obj = json_object_get(root, "maximums");
    const json_t* def_req =
        json_is_object(defaults_obj) ? json_object_get(defaults_obj, "request") : nullptr;
    const json_t* max_req =
        json_is_object(maximums_obj) ? json_object_get(maximums_obj, "request") : nullptr;
    const json_t* def_tail =
        json_is_object(def_req) ? json_object_get(def_req, "tailTimeout") : nullptr;
    const json_t* max_tail =
        json_is_object(max_req) ? json_object_get(max_req, "tailTimeout") : nullptr;
    if (json_is_string(def_tail) && json_is_string(max_tail)) {
        std::uint64_t def_ms = 0;
        std::uint64_t max_ms = 0;
        if (units::parse_duration_ms(json_string_value(def_tail), &def_ms,
                                     /*allow_hours=*/false) &&
            units::parse_duration_ms(json_string_value(max_tail), &max_ms,
                                     /*allow_hours=*/false) &&
            def_ms > max_ms) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = "/defaults/request/tailTimeout";
            error.message =
                "defaults.request.tailTimeout cannot exceed maximums.request.tailTimeout";
            return false;
        }
    }
    const json_t* def_compat =
        json_is_object(defaults_obj) ? json_object_get(defaults_obj, "compatibility") : nullptr;
    const json_t* max_compat =
        json_is_object(maximums_obj) ? json_object_get(maximums_obj, "compatibility") : nullptr;
    const json_t* def_flags =
        json_is_object(def_compat) ? json_object_get(def_compat, "flags") : nullptr;
    const json_t* max_allowed_flags =
        json_is_object(max_compat) ? json_object_get(max_compat, "allowedFlags") : nullptr;
    if (json_is_array(def_flags) && json_is_array(max_allowed_flags)) {
        std::unordered_set<std::string> allowed;
        std::size_t idx = 0;
        json_t* item = nullptr;
        json_array_foreach(max_allowed_flags, idx, item) {
            if (json_is_string(item)) {
                allowed.emplace(json_string_value(item), json_string_length(item));
            }
        }
        json_array_foreach(def_flags, idx, item) {
            if (json_is_string(item)) {
                const std::string flag(json_string_value(item), json_string_length(item));
                if (allowed.find(flag) == allowed.end()) {
                    error.code = ConfigErrorCode::kInvalidValue;
                    error.path = "/defaults/compatibility/flags/" + std::to_string(idx);
                    error.message =
                        "defaults.compatibility.flags entry is not in maximums.compatibility.allowedFlags";
                    return false;
                }
            }
        }
    }
    const json_t* capacity = json_object_get(root, "capacity");
    const json_t* memory = json_is_object(capacity) ? json_object_get(capacity, "memory") : nullptr;
    if (json_is_object(memory)) {
        const json_t* high_node = json_object_get(memory, "highWatermarkPercent");
        const json_t* low_node = json_object_get(memory, "lowWatermarkPercent");
        const json_int_t high = json_is_integer(high_node) ? json_integer_value(high_node) : 85;
        const json_int_t low = json_is_integer(low_node) ? json_integer_value(low_node) : 75;
        if (low >= high) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = low_node != nullptr ? "/capacity/memory/lowWatermarkPercent"
                                             : "/capacity/memory/highWatermarkPercent";
            error.message = "lowWatermarkPercent must be less than highWatermarkPercent";
            return false;
        }
    }
    const auto check_tenant_quota = [&](const json_t* quota, const std::string& prefix) -> bool {
        if (!json_is_object(quota)) {
            return true;
        }
        const json_t* max_workers = json_object_get(quota, "maxWorkers");
        if (json_is_integer(max_workers) &&
            json_integer_value(max_workers) > kMaxStaticPoolWorkers) {
            error.code = ConfigErrorCode::kResourceLimit;
            error.path = prefix + "/maxWorkers";
            error.message = "static pool worker limit exceeded";
            return false;
        }
        const json_t* min_soft_node = json_object_get(quota, "minSoftMemory");
        const json_t* hard_node = json_object_get(quota, "hardMemory");
        if (json_is_string(min_soft_node) && json_is_string(hard_node)) {
            std::uint64_t min_soft = 0;
            std::uint64_t hard = 0;
            if (units::parse_size_bytes(json_string_value(min_soft_node), &min_soft,
                                        /*allow_bare_bytes=*/false) &&
                units::parse_size_bytes(json_string_value(hard_node), &hard,
                                        /*allow_bare_bytes=*/false) &&
                min_soft > hard) {
                error.code = ConfigErrorCode::kInvalidValue;
                error.path = prefix + "/minSoftMemory";
                error.message = "minSoftMemory cannot exceed hardMemory";
                return false;
            }
        }
        return true;
    };
    const json_t* tenancy = json_object_get(root, "tenancy");
    if (json_is_object(tenancy)) {
        if (!check_tenant_quota(json_object_get(tenancy, "defaultQuota"),
                                "/tenancy/defaultQuota")) {
            return false;
        }
        json_t* overrides = json_object_get(tenancy, "overrides");
        if (json_is_object(overrides)) {
            for (void* iter = json_object_iter(overrides); iter != nullptr;
                 iter = json_object_iter_next(overrides, iter)) {
                const std::string_view key(json_object_iter_key(iter),
                                           json_object_iter_key_len(iter));
                if (!check_tenant_quota(json_object_iter_value(iter),
                                        "/tenancy/overrides/" + escape_pointer_component(key))) {
                    return false;
                }
            }
        }
    }
    return true;
}

// §4.1: a non-empty resource permission requires its sandbox profile.
// An empty allow list grants nothing and needs no profile. Types and
// member shapes were already validated by the schema phases, so the
// lookups below cannot fail.
bool check_manifest_consistency(json_t* root, ConfigError& error) {
    std::unordered_set<std::string> profiles;
    const json_t* sandbox = json_object_get(root, "sandbox");
    const json_t* requires_list =
        sandbox != nullptr ? json_object_get(sandbox, "requires") : nullptr;
    if (json_is_array(requires_list)) {
        for (std::size_t index = 0; index < json_array_size(requires_list); ++index) {
            profiles.insert(json_string_value(json_array_get(requires_list, index)));
        }
    }

    const auto granted = [](const json_t* list) {
        return json_is_array(list) && json_array_size(list) > 0;
    };

    const json_t* permissions = json_object_get(root, "permissions");
    std::unordered_set<std::string> modules;
    const json_t* module_list = json_object_get(permissions, "modules");
    if (json_is_array(module_list)) {
        for (std::size_t index = 0; index < json_array_size(module_list); ++index) {
            modules.insert(json_string_value(json_array_get(module_list, index)));
        }
    }
    if (modules.count("workerlet:sqlite") && !profiles.count("sqlite")) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = "/permissions/modules";
        error.message = "workerlet:sqlite requires the sqlite sandbox profile";
        return false;
    }
    if (modules.count("workerlet:wasi") && !profiles.count("wasi")) {
        error.code = ConfigErrorCode::kInvalidValue;
        error.path = "/permissions/modules";
        error.message = "workerlet:wasi requires the wasi sandbox profile";
        return false;
    }
    const json_t* net = json_object_get(permissions, "net");
    if (net != nullptr) {
        const json_t* allow = json_object_get(net, "allow");
        if (granted(allow) && !profiles.count("network-client")) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = "/permissions/net/allow";
            error.message = "net permissions require the network-client sandbox profile";
            return false;
        }
    }

    const json_t* fs = json_object_get(permissions, "fs");
    if (fs != nullptr) {
        const json_t* read = json_object_get(fs, "read");
        if (granted(read) && !profiles.count("filesystem-read")) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = "/permissions/fs/read";
            error.message = "fs read permissions require the filesystem-read sandbox profile";
            return false;
        }
        const json_t* write = json_object_get(fs, "write");
        if (granted(write) && !profiles.count("filesystem-write")) {
            error.code = ConfigErrorCode::kInvalidValue;
            error.path = "/permissions/fs/write";
            error.message = "fs write permissions require the filesystem-write sandbox profile";
            return false;
        }
    }
    return true;
}

} // namespace

ConfigValidationResult validate_config_json(ConfigDocument document, std::string_view json) {
    return validate_document(kMaxConfigBytes, json,
                             document == ConfigDocument::kHost ? &select_host_schema
                                                               : &select_app_schema,
                             document == ConfigDocument::kApplication ? &check_app_consistency
                                                                      : &check_host_consistency);
}

ConfigValidationResult validate_binding_manifest(std::string_view json) {
    return validate_document(kMaxBindingManifestBytes, json, &select_binding_manifest_schema,
                             &check_manifest_consistency);
}

// Size grammar for worker.memoryMax: a decimal number with an explicit
// upper-case IEC/SI suffix (KiB, MiB, GiB, KB, MB, GB). A bare number is
// rejected: an ambiguous "1" must not silently mean 1 byte when the
// operator meant 1 MiB, and the limit is forwarded to the worker's
// js_heap_limit. Rejects overflow, fractional values and unknown suffixes.
// Kept outside the anonymous namespace and declared in config.h: the
// local-workerlet.json data planes reuse the same grammars.
bool parse_size_bytes(const std::string& text, std::uint64_t* out) {
    return units::parse_size_bytes(text, out, /*allow_bare_bytes=*/false);
}

// Duration grammar for pool.queueTimeout: "250ms" / "5s" / "1m" — the same
// explicit-suffix rule as main.cc's parse_duration_ms. A bare number is
// rejected: an ambiguous "1" must not silently mean 1 second (or 1 ms)
// when the operator meant something else. Rejects overflow and unknown
// suffixes. 0 is a valid value (queueing without a deadline).
bool parse_duration_ms(const std::string& text, std::uint64_t* out) {
    return units::parse_duration_ms(text, out, /*allow_hours=*/false);
}

bool parse_outbound_target_text(std::string_view text, FetchTarget* out) {
    if (out == nullptr) {
        return false;
    }
    FetchTarget parsed;
    std::string_view ports;
    bool has_ports = false;
    if (!split_outbound_target(text, &parsed.host, &ports, &has_ports)) {
        return false;
    }
    if (has_ports && !parse_decimal_ports(ports, &parsed.ports)) {
        return false;
    }
    *out = std::move(parsed);
    return true;
}

bool parse_public_origin(std::string_view text, std::string* scheme_out,
                         std::string* authority_out) {
    std::string_view scheme;
    if (text.rfind("http://", 0) == 0) {
        scheme = "http";
    } else if (text.rfind("https://", 0) == 0) {
        scheme = "https";
    } else {
        return false;
    }
    const std::string_view authority = text.substr(scheme.size() + 3);
    if (!is_valid_public_authority(authority)) {
        return false;
    }
    if (scheme_out != nullptr) {
        *scheme_out = std::string(scheme);
    }
    if (authority_out != nullptr) {
        *authority_out = std::string(authority);
    }
    return true;
}

// Parse workerlet.json (workerlet/app-v4) into AppRequest. The schema boundary
// runs first in the deploy pipeline (validate_config_json); this parse maps the
// schema's fields onto the request and stays fail-closed on any shape it
// cannot map.
bool parse_app_request(const std::vector<std::uint8_t>& bytes, AppRequest* app,
                       std::string* error) {
    json_error_t parse_error;
    json_t* root = json_loadb(reinterpret_cast<const char*>(bytes.data()), bytes.size(),
                              JSON_REJECT_DUPLICATES, &parse_error);
    if (root == nullptr || !json_is_object(root)) {
        *error = "invalid workerlet.json";
        if (root) {
            json_decref(root);
        }
        return false;
    }
    const std::string_view api_version = peek_api_version(root);
    if (api_version != "workerlet/app-v4") {
        *error = "unsupported apiVersion \"" + std::string(api_version) +
                 "\"; workerlet requires \"workerlet/app-v4\"";
        json_decref(root);
        return false;
    }
    app->has_tail_timeout = false;
    app->tail_timeout_ms = 0;
    app->bindings.clear();
    app->engine_deny.clear();
    app->has_min_ready = false;
    app->has_max_workers = false;
    app->has_idle_timeout = false;
    app->max_workers = 0;
    app->idle_timeout_ms = 0;
    app->workers = 0;
    app->min_ready = 0;
    app->has_workers = false;
    const auto string_array = [&](json_t* parent, const char* key,
                                  std::vector<std::string>* out) -> bool {
        json_t* value = json_object_get(parent, key);
        if (value == nullptr) {
            return true;
        }
        if (!json_is_array(value)) {
            return false;
        }
        std::size_t index = 0;
        json_t* item = nullptr;
        json_array_foreach(value, index, item) {
            if (!json_is_string(item)) {
                return false;
            }
            out->push_back(json_string_value(item));
        }
        return true;
    };
    json_t* permissions = json_object_get(root, "permissions");
    if (permissions != nullptr && json_is_object(permissions)) {
        if (!string_array(permissions, "modules", &app->modules)) {
            *error = "invalid workerlet.json permissions.modules";
            json_decref(root);
            return false;
        }
        json_t* env_map = json_object_get(permissions, "env");
        if (env_map != nullptr) {
            if (!json_is_object(env_map)) {
                *error = "invalid workerlet.json permissions.env";
                json_decref(root);
                return false;
            }
            const char* name = nullptr;
            json_t* entry = nullptr;
            json_object_foreach(env_map, name, entry) {
                if (!json_is_object(entry)) {
                    *error = "invalid workerlet.json permissions.env entry";
                    json_decref(root);
                    return false;
                }
                AppRequest::EnvRequest request;
                request.name = name;
                json_t* literal = json_object_get(entry, "value");
                json_t* from = json_object_get(entry, "valueFrom");
                if (from != nullptr && json_is_string(from)) {
                    request.from_secret = true;
                    request.secret_key_id = json_string_value(from);
                } else if (literal != nullptr && json_is_string(literal)) {
                    request.literal = json_string_value(literal);
                } else {
                    *error = "invalid workerlet.json env entry value";
                    json_decref(root);
                    return false;
                }
                app->env.push_back(std::move(request));
            }
        }
        json_t* fs = json_object_get(permissions, "fs");
        if (fs != nullptr && json_is_object(fs)) {
            json_t* read = json_object_get(fs, "read");
            if (read != nullptr && json_is_object(read)) {
                if (!string_array(read, "allow", &app->fs_read)) {
                    *error = "invalid workerlet.json permissions.fs.read.allow";
                    json_decref(root);
                    return false;
                }
                if (!string_array(read, "deny", &app->fs_read_deny)) {
                    *error = "invalid workerlet.json permissions.fs.read.deny";
                    json_decref(root);
                    return false;
                }
            }
        }
        json_t* fetch = json_object_get(permissions, "fetch");
        if (fetch != nullptr && json_is_object(fetch)) {
            std::vector<std::string> targets;
            if (!string_array(fetch, "allow", &targets)) {
                *error = "invalid workerlet.json permissions.fetch.allow";
                json_decref(root);
                return false;
            }
            for (const std::string& target : targets) {
                FetchTarget parsed;
                if (!parse_outbound_target_text(target, &parsed)) {
                    *error = "invalid workerlet.json permissions.fetch.allow entry";
                    json_decref(root);
                    return false;
                }
                app->fetch.push_back(std::move(parsed));
            }
        }
        json_t* storage = json_object_get(permissions, "storage");
        if (storage != nullptr && json_is_object(storage)) {
            std::vector<std::string> namespaces;
            if (!string_array(storage, "namespaces", &namespaces)) {
                *error = "invalid workerlet.json permissions.storage.namespaces";
                json_decref(root);
                return false;
            }
            // The Runtime storage module matches the exact namespace
            // grammar (alphanumeric, '_', '-', '.', <= 128 chars); reject
            // anything else before staging.
            for (const std::string& namespace_name : namespaces) {
                if (namespace_name.empty() || namespace_name.size() > 128) {
                    *error = "invalid workerlet.json storage namespace";
                    json_decref(root);
                    return false;
                }
                for (const unsigned char ch : namespace_name) {
                    if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) {
                        *error = "invalid workerlet.json storage namespace";
                        json_decref(root);
                        return false;
                    }
                }
            }
            app->storage = !namespaces.empty();
            app->storage_namespaces = std::move(namespaces);
        }
        json_t* stdio = json_object_get(permissions, "stdio");
        if (stdio != nullptr) {
            if (!json_is_array(stdio)) {
                *error = "invalid workerlet.json permissions.stdio";
                json_decref(root);
                return false;
            }
            std::size_t index = 0;
            json_t* item = nullptr;
            json_array_foreach(stdio, index, item) {
                if (!json_is_string(item)) {
                    *error = "invalid workerlet.json permissions.stdio";
                    json_decref(root);
                    return false;
                }
                // The Runtime stdio grammar is exactly stdin/stdout/stderr;
                // reject an unknown stream name before staging.
                const std::string stream = json_string_value(item);
                if (stream != "stdin" && stream != "stdout" && stream != "stderr") {
                    *error = "invalid workerlet.json permissions.stdio stream";
                    json_decref(root);
                    return false;
                }
                app->stdio_streams.push_back(stream);
            }
            app->stdio = !app->stdio_streams.empty();
        }
        json_t* engine = json_object_get(permissions, "engine");
        if (engine != nullptr) {
            if (!json_is_object(engine)) {
                *error = "invalid workerlet.json permissions.engine";
                json_decref(root);
                return false;
            }
            std::vector<std::string> deny_ops;
            if (!string_array(engine, "deny", &deny_ops)) {
                *error = "invalid workerlet.json permissions.engine.deny";
                json_decref(root);
                return false;
            }
            std::set<std::string> seen_ops;
            for (const std::string& op : deny_ops) {
                if ((op != "eval" && op != "wasm") || !seen_ops.insert(op).second) {
                    *error = "invalid workerlet.json permissions.engine.deny operation";
                    json_decref(root);
                    return false;
                }
                app->engine_deny.push_back(op);
            }
        }
    }
    json_t* pool = json_object_get(root, "pool");
    if (pool != nullptr && json_is_object(pool)) {
        json_t* workers = json_object_get(pool, "workers");
        json_t* min_ready = json_object_get(pool, "minReady");
        json_t* max_workers = json_object_get(pool, "maxWorkers");
        json_t* idle_timeout = json_object_get(pool, "idleTimeout");
        if (workers != nullptr &&
            (min_ready != nullptr || max_workers != nullptr || idle_timeout != nullptr)) {
            *error = "invalid workerlet.json pool: cannot mix workers with elastic pool fields";
            json_decref(root);
            return false;
        }
        if (json_is_integer(workers)) {
            const json_int_t value = json_integer_value(workers);
            if (value <= 0 || value > static_cast<json_int_t>(kMaxStaticPoolWorkers)) {
                *error = "invalid workerlet.json pool.workers";
                json_decref(root);
                return false;
            }
            app->workers = static_cast<std::uint32_t>(value);
            app->max_workers = static_cast<std::uint32_t>(value);
            app->min_ready = static_cast<std::uint32_t>(value);
            app->has_workers = true;
        }
        if (json_is_integer(min_ready)) {
            const json_int_t value = json_integer_value(min_ready);
            if (value < 0 || value > static_cast<json_int_t>(kMaxStaticPoolWorkers)) {
                *error = "invalid workerlet.json pool.minReady";
                json_decref(root);
                return false;
            }
            app->has_min_ready = true;
            app->min_ready = static_cast<std::uint32_t>(value);
        }
        if (json_is_integer(max_workers)) {
            const json_int_t value = json_integer_value(max_workers);
            if (value <= 0 || value > static_cast<json_int_t>(kMaxStaticPoolWorkers)) {
                *error = "invalid workerlet.json pool.maxWorkers";
                json_decref(root);
                return false;
            }
            app->has_max_workers = true;
            app->max_workers = static_cast<std::uint32_t>(value);
            app->workers = static_cast<std::uint32_t>(value);
        }
        if (app->has_min_ready && app->has_max_workers && app->min_ready > app->max_workers) {
            *error = "invalid workerlet.json pool: minReady exceeds maxWorkers";
            json_decref(root);
            return false;
        }
        if (json_is_string(idle_timeout)) {
            if (!parse_duration_ms(json_string_value(idle_timeout), &app->idle_timeout_ms) ||
                app->idle_timeout_ms == 0) {
                *error = "invalid workerlet.json pool.idleTimeout";
                json_decref(root);
                return false;
            }
            app->has_idle_timeout = true;
        }
        json_t* queue_requests = json_object_get(pool, "queueRequests");
        if (json_is_integer(queue_requests)) {
            const json_int_t value = json_integer_value(queue_requests);
            if (value < 0) {
                *error = "invalid workerlet.json pool.queueRequests";
                json_decref(root);
                return false;
            }
            app->queue_requests = static_cast<std::uint64_t>(value);
            app->has_queue_requests = true;
        }
        json_t* queue_timeout = json_object_get(pool, "queueTimeout");
        if (json_is_string(queue_timeout)) {
            if (!parse_duration_ms(json_string_value(queue_timeout), &app->queue_timeout_ms)) {
                *error = "invalid workerlet.json pool.queueTimeout";
                json_decref(root);
                return false;
            }
        }
    }
    json_t* worker = json_object_get(root, "worker");
    if (worker != nullptr && json_is_object(worker)) {
        json_t* memory_max = json_object_get(worker, "memoryMax");
        if (json_is_string(memory_max)) {
            if (!parse_size_bytes(json_string_value(memory_max), &app->memory_bytes)) {
                *error = "invalid workerlet.json worker.memoryMax";
                json_decref(root);
                return false;
            }
        }
        json_t* js_heap = json_object_get(worker, "jsHeap");
        if (json_is_string(js_heap)) {
            if (!parse_size_bytes(json_string_value(js_heap), &app->js_heap_bytes)) {
                *error = "invalid workerlet.json worker.jsHeap";
                json_decref(root);
                return false;
            }
        }
        json_t* descriptors = json_object_get(worker, "fileDescriptors");
        if (json_is_integer(descriptors)) {
            const json_int_t value = json_integer_value(descriptors);
            if (value <= 0 || value > std::numeric_limits<std::uint32_t>::max()) {
                *error = "invalid workerlet.json worker.fileDescriptors";
                json_decref(root);
                return false;
            }
            app->file_descriptors = static_cast<std::uint64_t>(value);
        }
    }
    json_t* request = json_object_get(root, "request");
    if (request != nullptr && json_is_object(request)) {
        json_t* timeout = json_object_get(request, "timeout");
        if (json_is_string(timeout)) {
            if (!parse_duration_ms(json_string_value(timeout), &app->request_timeout_ms) ||
                app->request_timeout_ms == 0 ||
                app->request_timeout_ms >
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                *error = "invalid workerlet.json request.timeout";
                json_decref(root);
                return false;
            }
        }
        json_t* max_inflight = json_object_get(request, "maxInflight");
        if (json_is_integer(max_inflight)) {
            const json_int_t value = json_integer_value(max_inflight);
            if (value <= 0) {
                *error = "invalid workerlet.json request.maxInflight";
                json_decref(root);
                return false;
            }
            app->requests_per_worker = static_cast<std::uint64_t>(value);
        }
        json_t* tail_timeout = json_object_get(request, "tailTimeout");
        if (tail_timeout != nullptr) {
            if (!json_is_string(tail_timeout) ||
                !parse_duration_ms(json_string_value(tail_timeout), &app->tail_timeout_ms) ||
                app->tail_timeout_ms > kMaxTailTimeoutMs) {
                *error = "invalid workerlet.json request.tailTimeout";
                json_decref(root);
                return false;
            }
            app->has_tail_timeout = true;
        }
    }
    {
        json_t* compatibility = json_object_get(root, "compatibility");
        if (compatibility != nullptr) {
            if (!json_is_object(compatibility)) {
                *error = "invalid workerlet.json compatibility";
                json_decref(root);
                return false;
            }
            json_t* date = json_object_get(compatibility, "date");
            if (date != nullptr) {
                if (!json_is_string(date) ||
                    !workerlet::is_valid_compatibility_date(
                        std::string_view(json_string_value(date), json_string_length(date)))) {
                    *error = "invalid workerlet.json compatibility.date";
                    json_decref(root);
                    return false;
                }
                app->compatibility_date.assign(json_string_value(date), json_string_length(date));
            }
            json_t* flags = json_object_get(compatibility, "flags");
            if (flags != nullptr) {
                app->has_compatibility_flags = true;
                std::vector<std::string> parsed_flags;
                if (!string_array(compatibility, "flags", &parsed_flags)) {
                    *error = "invalid workerlet.json compatibility.flags";
                    json_decref(root);
                    return false;
                }
                std::set<std::string> seen_flags;
                for (const std::string& flag : parsed_flags) {
                    if (!workerlet::is_valid_compatibility_flag(flag) ||
                        !seen_flags.insert(flag).second) {
                        *error = "invalid or duplicate workerlet.json compatibility.flags entry";
                        json_decref(root);
                        return false;
                    }
                    app->compatibility_flags.push_back(flag);
                }
            }
        }
        json_t* bindings = json_object_get(root, "bindings");
        if (bindings != nullptr) {
            if (!json_is_object(bindings)) {
                *error = "invalid workerlet.json bindings";
                json_decref(root);
                return false;
            }
            const char* binding_id = nullptr;
            json_t* binding_entry = nullptr;
            json_object_foreach(bindings, binding_id, binding_entry) {
                if (!valid_binding_id(binding_id) || !json_is_object(binding_entry)) {
                    *error = "invalid workerlet.json binding entry";
                    json_decref(root);
                    return false;
                }
                AppRequest::BindingEnvRequest req;
                req.binding_id = binding_id;
                json_t* env_name = json_object_get(binding_entry, "envName");
                if (env_name != nullptr) {
                    if (!json_is_string(env_name)) {
                        *error = "invalid workerlet.json binding envName";
                        json_decref(root);
                        return false;
                    }
                    req.env_name.assign(json_string_value(env_name), json_string_length(env_name));
                    if (!valid_binding_env_name(req.env_name)) {
                        *error = "invalid workerlet.json binding envName";
                        json_decref(root);
                        return false;
                    }
                    req.has_env_name = true;
                }
                app->bindings.push_back(std::move(req));
            }
            std::sort(
                app->bindings.begin(), app->bindings.end(),
                [](const AppRequest::BindingEnvRequest& a, const AppRequest::BindingEnvRequest& b) {
                    return a.binding_id < b.binding_id;
                });
        }
    }
    // M2 item 6: the active health probe (design §7.4). A healthCheck
    // object with a usable path arms the probe; the timeout defaults to
    // 5s. A healthCheck without a path, or an empty path, is NOT a probe
    // config (fail closed: the Host never invents a probe target), and a
    // zero deadline is rejected — an immediate-timeout probe is a
    // degenerate config, not a decision.
    json_t* health_check = json_object_get(root, "healthCheck");
    if (health_check != nullptr && json_is_object(health_check)) {
        json_t* path = json_object_get(health_check, "path");
        if (json_is_string(path)) {
            const std::string value = json_string_value(path);
            if (!value.empty()) {
                app->health_check.configured = true;
                app->health_check.path = value;
            }
        }
        json_t* timeout = json_object_get(health_check, "timeout");
        if (json_is_string(timeout)) {
            std::uint64_t timeout_ms = 0;
            if (!parse_duration_ms(json_string_value(timeout), &timeout_ms) || timeout_ms == 0) {
                *error = "invalid workerlet.json healthCheck.timeout";
                json_decref(root);
                return false;
            }
            app->health_check.timeout_ms = timeout_ms;
        }
    }
    json_decref(root);
    return true;
}

} // namespace workerlet::host
