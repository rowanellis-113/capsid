// Binding v1 §7.8 host pipeline: the typed App binding parse and the
// Manifest ∩ App effective compile with static subset proofs.

#include "host/binding_compile.h"
#include "host/binding_registry.h"
#include "host/config.h"
#include "host/generation_identity.h"
#include "host/units.h"
#include "common/ipc_validation.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using workerlet::host::AppBindingRequest;
using workerlet::host::BindingPackageSnapshot;
using workerlet::host::BindingRegistrySnapshot;
using workerlet::host::compile_effective_bindings;
using workerlet::host::parse_app_bindings;

void fail(const std::string& message) {
    std::cerr << "test-host-binding-compile: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

std::string replace_once(std::string input, const std::string& needle,
                         const std::string& replacement) {
    const std::size_t offset = input.find(needle);
    require(offset != std::string::npos, "test snapshot mutation needle is absent: " + needle);
    input.replace(offset, needle.size(), replacement);
    return input;
}

const std::string kManifest =
    R"json({"apiVersion":"workerlet/binding-v1","sandbox":{"requires":["network-client","filesystem-read"]},"permissions":{"modules":["workerlet:internal/core","workerlet:utils"],"net":{"allow":["*.internal.example.com:443","10.0.0.0/8:3306","127.0.0.1:27017"]},"fs":{"read":["/etc/workerlet/mongo"],"write":[]},"env":["APP_MODE"],"stdio":[]}})json";

BindingPackageSnapshot package(const std::string& id, const std::string& manifest) {
    BindingPackageSnapshot snapshot;
    snapshot.id = id;
    snapshot.manifest_json = manifest;
    snapshot.source = "export default () => ({});";
    snapshot.manifest_digest = "sha256:" + std::string(64, 'a');
    snapshot.source_digest = "sha256:" + std::string(64, 'b');
    return snapshot;
}

void test_parse_app_bindings() {
    const std::string app_json =
        R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs","bindings":{"mongo":{"permissions":{"net":{"allow":["127.0.0.1:27017,27018"]},"fs":{"read":["/etc/workerlet/mongo/ca.pem"],"write":[]},"env":["APP_MODE"],"stdio":[]},"config":{"database":"orders","tls":true},"secrets":{"password":{"valueFrom":"mongo-password"}}}}})json";
    std::vector<AppBindingRequest> requests;
    std::string error;
    require(parse_app_bindings(std::vector<std::uint8_t>(app_json.begin(), app_json.end()),
                               &requests, &error),
            "app bindings parse failed: " + error);
    require(requests.size() == 1 && requests[0].id == "mongo", "binding request parsed wrong");
    require(requests[0].net_rules.size() == 1 &&
                requests[0].net_rules[0] == "127.0.0.1:27017,27018" &&
                requests[0].fs_read.size() == 1 &&
                requests[0].fs_read[0] == "/etc/workerlet/mongo/ca.pem" &&
                requests[0].env.size() == 1 && requests[0].env[0] == "APP_MODE",
            "binding permission request parsed wrong");
    require(requests[0].secrets.size() == 1 && requests[0].secrets[0].name == "password" &&
                requests[0].secrets[0].key_id == "mongo-password",
            "binding secret refs parsed wrong");
    require(requests[0].config_json.find("\"database\"") != std::string::npos,
            "binding config parsed wrong");

    // Zero bindings.
    const std::string no_bindings =
        R"json({"apiVersion":"workerlet/app-v2","entry":"bundle.mjs"})json";
    std::vector<AppBindingRequest> empty;
    require(parse_app_bindings(std::vector<std::uint8_t>(no_bindings.begin(), no_bindings.end()),
                               &empty, &error),
            "zero-binding parse failed");
    require(empty.empty(), "zero-binding parse produced entries");
}

void test_compile_effective_bindings() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));

    AppBindingRequest request;
    request.id = "mongo";
    request.net_rules = {"127.0.0.1:27017", "orders.internal.example.com:443", "10.1.2.0/24:3306"};
    request.fs_read = {"/etc/workerlet/mongo/ca.pem"};
    request.env = {"APP_MODE"};
    request.config_json = R"json({"database":"orders"})json";
    request.secrets = {{"password", "mongo-password", "rev-1"}};

    const workerlet::host::BindingCompileResult result =
        compile_effective_bindings(registry, {request});
    require(result.ok, "effective compile failed: " + result.error);
    require(result.bindings.size() == 1 && result.bindings[0].id == "mongo",
            "effective bindings are wrong");
    request.fs_read = {"/etc//workerlet/mongo/ca.pem/"};
    const auto normalized = compile_effective_bindings(registry, {request});
    require(normalized.ok &&
                normalized.bindings[0].request.fs_read == result.bindings[0].request.fs_read &&
                normalized.set_digest == result.set_digest,
            "equivalent grant paths must produce the same descriptor and identity");
    require(!result.set_digest.empty() && result.set_digest.rfind("sha256:", 0) == 0,
            "set digest is not a sha256 digest");
    require(result.bindings[0].profiles.size() == 2 && result.bindings[0].modules.size() == 2,
            "manifest fields were not carried into the effective binding");
    require(result.bindings[0].digest_entry.secret_revision.rfind("sha256:", 0) == 0 &&
                result.bindings[0].digest_entry.secret_key_ids.size() == 1,
            "digest entry secret fields are wrong");
}

void test_binding_port_list() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(
        package("mongo", replace_once(kManifest, "127.0.0.1:27017",
                                      R"(127.0.0.1:27017","127.0.0.1:27018)")));
    AppBindingRequest request;
    request.id = "mongo";
    request.net_rules = {"127.0.0.1:27017,27018"};
    auto compiled = compile_effective_bindings(registry, {request});
    require(compiled.ok && compiled.bindings.size() == 1, "both declared ports are granted");
    require(compiled.bindings.front().request.net_rules ==
                std::vector<std::string>{"127.0.0.1:27017", "127.0.0.1:27018"},
            "worker descriptor requires one concrete port per rule");
    const auto recovered = workerlet::host::parse_bindings_snapshot(
        workerlet::host::serialize_bindings_snapshot(compiled.bindings));
    require(recovered.ok && recovered.bindings.size() == 1 &&
                recovered.bindings.front().request.config_json == "{}" &&
                recovered.bindings.front().request.net_rules ==
                    compiled.bindings.front().request.net_rules,
            "recovery must preserve both authorized ports and the default config object");
    workerlet_binding_descriptor descriptor{};
    require(workerlet::host::build_binding_descriptor(compiled.bindings.front(), &descriptor) &&
                descriptor.policy && descriptor.policy->net_rule_count == 2 &&
                std::string(descriptor.policy->net_rules[0]) == "127.0.0.1:27017" &&
                std::string(descriptor.policy->net_rules[1]) == "127.0.0.1:27018",
            "compiled descriptor must carry exactly the authorized endpoints");
    request.net_rules = {"127.0.0.1:27017,27019"};
    require(!compile_effective_bindings(registry, {request}).ok, "undeclared port was granted");
    request.net_rules = {"127.0.0.1"};
    require(!compile_effective_bindings(registry, {request}).ok,
            "finite grants allowed every port");
}

void test_subset_proofs_fail_closed() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));

    const auto try_compile = [&registry](AppBindingRequest request) {
        return compile_effective_bindings(registry, {request});
    };

    // Net target outside the manifest.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.net_rules = {"evil.example.com:27017"};
        const auto result = try_compile(request);
        require(!result.ok && !result.error.empty(), "uncovered net target was accepted");
    }
    // Wrong port.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.net_rules = {"127.0.0.1:9999"};
        const auto result = try_compile(request);
        require(!result.ok, "wrong-port net target was accepted");
    }
    // Wildcard host cannot be covered by a concrete manifest rule.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.net_rules = {"*:27017"};
        const auto result = try_compile(request);
        require(!result.ok, "any-host app rule was accepted");
    }
    // Subnet wider than the manifest block.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.net_rules = {"10.0.0.0/7:3306"};
        const auto result = try_compile(request);
        require(!result.ok, "wider CIDR app rule was accepted");
    }
    // fs path outside the manifest root.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.fs_read = {"/var/lib/workerlet/mongo"};
        const auto result = try_compile(request);
        require(!result.ok, "uncovered fs read path was accepted");
    }
    // env name outside the manifest list.
    {
        AppBindingRequest request;
        request.id = "mongo";
        request.env = {"APP_SECRET"};
        const auto result = try_compile(request);
        require(!result.ok, "uncovered env name was accepted");
    }
    // Unknown binding id.
    {
        AppBindingRequest request;
        request.id = "redis";
        const auto result = try_compile(request);
        require(!result.ok, "uninstalled binding was accepted");
    }
}

void test_digest_sensitivity_and_immutability() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));
    AppBindingRequest request;
    request.id = "mongo";
    request.net_rules = {"127.0.0.1:27017"};
    request.config_json = R"json({"database":"orders"})json";
    request.secrets = {{"password", "mongo-password", "rev-1"}};

    const std::string baseline = compile_effective_bindings(registry, {request}).set_digest;

    // Config change alters the digest.
    AppBindingRequest changed = request;
    changed.config_json = R"json({"database":"archive"})json";
    require(compile_effective_bindings(registry, {changed}).set_digest != baseline,
            "config change did not alter the set digest");

    // Secret revision change alters the digest (values are not inputs at
    // all — the compile API takes no secret value).
    AppBindingRequest rotated = request;
    rotated.secrets[0].opaque_revision = "rev-2";
    require(compile_effective_bindings(registry, {rotated}).set_digest != baseline,
            "secret revision change did not alter the set digest");

    AppBindingRequest renamed_secret = request;
    renamed_secret.secrets[0].name = "adminPassword";
    require(compile_effective_bindings(registry, {renamed_secret}).set_digest != baseline,
            "factory-visible secret name did not alter the set digest");

    // Plaintext values are deliberately outside every digest input.
    auto with_value = compile_effective_bindings(registry, {request});
    workerlet::host::EffectiveBinding::SecretValue value;
    value.name = "password";
    value.key_id = "mongo-password";
    value.value = "SUPERSECRET_CANARY";
    with_value.bindings[0].secret_values.push_back(value);
    require(workerlet::host::refresh_binding_set_digest(&with_value.bindings) == baseline,
            "secret plaintext changed the Binding-set digest");

    // Manifest change alters the digest.
    BindingRegistrySnapshot changed_registry;
    changed_registry.packages.push_back(package(
        "mongo",
        R"json({"apiVersion":"workerlet/binding-v1","permissions":{"modules":["workerlet:utils"]}})json"));
    require(compile_effective_bindings(changed_registry, {request}).set_digest != baseline,
            "manifest change did not alter the set digest");
}

void test_snapshot_round_trip() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));
    AppBindingRequest request;
    request.id = "mongo";
    request.net_rules = {"127.0.0.1:27017"};
    request.fs_read = {"/etc/workerlet/mongo/ca.pem"};
    request.config_json = R"json({"database":"orders"})json";
    request.secrets = {{"password", "mongo-password", "rev-1"}};

    const auto compiled = compile_effective_bindings(registry, {request});
    require(compiled.ok, "compile failed");
    const std::string serialized = workerlet::host::serialize_bindings_snapshot(compiled.bindings);
    require(!serialized.empty(), "snapshot serialization failed");
    require(serialized.find("password-value") == std::string::npos &&
                serialized.find("rev-1") != std::string::npos &&
                serialized.find("mongo-password") != std::string::npos,
            "snapshot content is unexpected");

    const auto parsed = workerlet::host::parse_bindings_snapshot(serialized);
    require(parsed.ok, "snapshot parse failed: " + parsed.error);
    require(parsed.bindings.size() == 1 && parsed.bindings[0].id == "mongo" &&
                parsed.bindings[0].package.manifest_json == kManifest &&
                parsed.bindings[0].request.config_json == R"json({"database":"orders"})json" &&
                parsed.bindings[0].request.net_rules.size() == 1 &&
                parsed.bindings[0].request.secrets.size() == 1 &&
                parsed.bindings[0].request.secrets[0].name == "password" &&
                parsed.bindings[0].request.secrets[0].key_id == "mongo-password" &&
                parsed.bindings[0].request.secrets[0].opaque_revision == "rev-1" &&
                parsed.bindings[0].secret_values.empty(),
            "snapshot round-trip is wrong");
    // The parse recomputes digests from the committed bytes — it never
    // trusts serialized digest fields (there are none).
    require(parsed.bindings[0].package.manifest_digest ==
                    workerlet::host::compute_binding_manifest_digest(kManifest) &&
                !parsed.bindings[0].package.manifest_digest.empty() &&
                parsed.bindings[0].package.source_digest.rfind("sha256:", 0) == 0,
            "snapshot digests were not recomputed");

    const auto malformed = workerlet::host::parse_bindings_snapshot("not json");
    require(!malformed.ok, "malformed snapshot was accepted");
}

void test_snapshot_parser_is_exact_and_revalidates() {
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));
    AppBindingRequest request;
    request.id = "mongo";
    request.net_rules = {"127.0.0.1:27017"};
    request.fs_read = {"/etc/workerlet/mongo/ca.pem"};
    request.config_json = R"json({"database":"orders"})json";
    request.secrets = {{"password", "mongo-password", "rev-1"}};
    const auto compiled = compile_effective_bindings(registry, {request});
    require(compiled.ok, "strict snapshot fixture compile failed");
    const std::string baseline = workerlet::host::serialize_bindings_snapshot(compiled.bindings);

    const auto rejected = [](const std::string& snapshot, const char* label) {
        const auto parsed = workerlet::host::parse_bindings_snapshot(snapshot);
        require(!parsed.ok && !parsed.error.empty(), std::string(label) + " was accepted");
    };

    rejected(replace_once(baseline, "\"id\":\"mongo\"", "\"id\":\"mongo\",\"extra\":true"),
             "extra snapshot field");
    const std::size_t secrets_offset = baseline.find(",\"secrets\":");
    require(secrets_offset != std::string::npos, "baseline snapshot has no secrets field");
    rejected(baseline.substr(0, secrets_offset) + "}]", "missing snapshot field");
    const std::string entry = baseline.substr(1, baseline.size() - 2);
    rejected("[" + entry + "," + entry + "]", "duplicate binding id");
    rejected(replace_once(baseline, "\"profiles\":[\"network-client\",\"filesystem-read\"]",
                          "\"profiles\":[]"),
             "manifest/profile mismatch");
    rejected(replace_once(baseline, "\"modules\":[\"workerlet:internal/core\",\"workerlet:utils\"]",
                          "\"modules\":[]"),
             "manifest/module mismatch");
    rejected(replace_once(baseline, "\"config\":\"{\\\"database\\\":\\\"orders\\\"}\"",
                          "\"config\":\"[]\""),
             "non-object binding config");
    rejected(replace_once(baseline, "\"config\":\"{\\\"database\\\":\\\"orders\\\"}\"",
                          "\"config\":\"{\\\"x\\\":1,\\\"x\\\":2}\""),
             "duplicate config member");
    rejected(replace_once(baseline, "\"config\":\"{\\\"database\\\":\\\"orders\\\"}\"",
                          "\"config\":\"{ \\\"x\\\" : 1 }\""),
             "non-canonical binding config");
    rejected(replace_once(baseline, "\"net\":[\"127.0.0.1:27017\"]", "\"net\":[\"not-a-target\"]"),
             "invalid snapshot net target");
    rejected(replace_once(baseline, "\"net\":[\"127.0.0.1:27017\"]",
                          "\"net\":[\"127.0.0.1:27017\",\"127.0.0.1:27017\"]"),
             "duplicate snapshot permission");
    rejected(
        replace_once(
            baseline, "\"secrets\":[[\"password\",\"mongo-password\",\"rev-1\"]]",
            "\"secrets\":[[\"password\",\"mongo-password\",\"rev-1\"],[\"password\",\"mongo-password\",\"rev-1\"]]"),
        "duplicate snapshot secret");
}

void test_snapshot_serializer_is_canonical_and_bounded() {
    const std::string manifest =
        R"json({"apiVersion":"workerlet/binding-v1","permissions":{"modules":["workerlet:utils"]}})json";
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("alpha", manifest));
    registry.packages.push_back(package("mongo", manifest));
    AppBindingRequest mongo;
    mongo.id = "mongo";
    mongo.config_json = "{}";
    AppBindingRequest alpha = mongo;
    alpha.id = "alpha";
    const auto compiled = compile_effective_bindings(registry, {mongo, alpha});
    require(compiled.ok, "canonical snapshot fixture compile failed");
    const std::string serialized = workerlet::host::serialize_bindings_snapshot(compiled.bindings);
    const auto parsed = workerlet::host::parse_bindings_snapshot(serialized);
    require(parsed.ok && parsed.bindings.size() == 2 && parsed.bindings[0].id == "alpha" &&
                parsed.bindings[1].id == "mongo",
            "snapshot serializer did not canonicalize binding order");

    auto oversized = compiled.bindings;
    oversized[0].package.source.assign(workerlet::host::kMaxBindingSourceBytes + 1, 'x');
    require(workerlet::host::serialize_bindings_snapshot(oversized).empty(),
            "snapshot serializer accepted an oversized source");
}

void test_worker_ready_verification() {
    const std::string compat = "sha256:" + std::string(64, 'a');
    std::vector<std::uint8_t> baseline(compat.begin(), compat.end());
    std::string error;
    workerlet::WorkerReadyProof baseline_expected;

    // Zero-binding baseline passes.
    require(workerlet::host::verify_worker_ready(baseline, compat, baseline_expected, &error),
            "zero-binding baseline was rejected: " + error);
    // A zero-binding worker reporting an extended proof is rejected.
    std::vector<std::uint8_t> extended = baseline;
    workerlet::append_ready_proof(&extended, 0, 2, 3, "", "sha256:" + std::string(64, 'b'));
    require(!workerlet::host::verify_worker_ready(extended, compat, baseline_expected, &error) &&
                !error.empty(),
            "zero-binding extended READY was accepted");

    // A binding worker's proof must carry the Host's expected profile
    // digest.
    BindingRegistrySnapshot registry;
    registry.packages.push_back(package("mongo", kManifest));
    AppBindingRequest request;
    request.id = "mongo";
    request.config_json = R"json({"database":"orders"})json";
    const auto compiled = compile_effective_bindings(registry, {request});
    require(compiled.ok, "compile failed");
    const std::string expected_digest =
        workerlet::host::compute_effective_profile_digest(compiled.bindings);
    require(expected_digest.rfind("sha256:", 0) == 0 && expected_digest.size() == 71,
            "expected profile digest is not a sha256 digest");

    std::vector<std::uint8_t> good = baseline;
    workerlet::append_ready_proof(&good, WORKERLET_SANDBOX_FEATURE_STRICT_BASE, 2, 3,
                                  "net:[4026532000]", expected_digest);
    workerlet::WorkerReadyProof expected;
    expected.extended = true;
    expected.applied_feature_bits = WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
    expected.seccomp_mode = 2;
    expected.landlock_abi = 3;
    expected.network_namespace_identity = "net:[4026532000]";
    expected.sandbox_profile_digest = expected_digest;
    require(workerlet::host::verify_worker_ready(good, compat, expected, &error),
            "matching binding READY was rejected: " + error);

    // Binding proof fields are exact values, not optional sentinels. In
    // particular, zero/empty expectations must not silently skip checks: a
    // non-strict/no-namespace Host must reject a worker that reports a
    // filter, Landlock, or a namespace it did not request.
    workerlet::WorkerReadyProof mismatch = expected;
    mismatch.seccomp_mode = 0;
    require(!workerlet::host::verify_worker_ready(good, compat, mismatch, &error) &&
                error.find("seccomp") != std::string::npos,
            "zero expected seccomp mode skipped READY verification");
    mismatch = expected;
    mismatch.landlock_abi = 0;
    require(!workerlet::host::verify_worker_ready(good, compat, mismatch, &error) &&
                error.find("Landlock") != std::string::npos,
            "zero expected Landlock ABI skipped READY verification");
    mismatch = expected;
    mismatch.network_namespace_identity.clear();
    require(!workerlet::host::verify_worker_ready(good, compat, mismatch, &error) &&
                error.find("namespace") != std::string::npos,
            "empty expected namespace identity skipped READY verification");
    mismatch = expected;
    mismatch.applied_feature_bits = WORKERLET_SANDBOX_FEATURE_RLIMITS;
    require(!workerlet::host::verify_worker_ready(good, compat, mismatch, &error) &&
                error.find("features") != std::string::npos,
            "applied sandbox feature mismatch was accepted");

    std::vector<std::uint8_t> bad = baseline;
    workerlet::append_ready_proof(&bad, 0, 2, 3, "", "sha256:" + std::string(64, 'f'));
    require(!workerlet::host::verify_worker_ready(bad, compat, expected, &error) && !error.empty(),
            "digest-mismatched binding READY was accepted");

    require(!workerlet::host::verify_worker_ready(baseline, compat, expected, &error) &&
                !error.empty(),
            "binding worker with a baseline READY was accepted");

    std::vector<std::uint8_t> malformed = baseline;
    malformed.pop_back();
    require(!workerlet::host::verify_worker_ready(malformed, compat, baseline_expected, &error),
            "malformed READY was accepted");
}

void test_binding_snapshot_carries_opaque_secret_revision() {
    const std::string snapshot = R"json([
      {
        "id":"mongo",
        "manifest":"{\"apiVersion\":\"workerlet/binding-v1\",\"permissions\":{\"modules\":[\"workerlet:utils\"]}}",
        "source":"export default () => ({ find() {} });",
        "config":"{}",
        "net":[],
        "fs_read":[],
        "fs_write":[],
        "env":[],
        "stdio":[],
        "profiles":[],
        "modules":["workerlet:utils"],
        "secrets":[["password","mongo-password","file-v1:11:22:33:44"]]
      }
    ])json";
    const auto parsed = workerlet::host::parse_bindings_snapshot(snapshot);
    require(parsed.ok,
            "binding snapshot rejected opaque secret revision metadata: " + parsed.error);
    require(parsed.bindings.size() == 1 && parsed.bindings[0].request.secrets.size() == 1 &&
                parsed.bindings[0].request.secrets[0].opaque_revision == "file-v1:11:22:33:44" &&
                parsed.bindings[0].digest_entry.secret_revision.rfind("sha256:", 0) == 0,
            "binding snapshot lost opaque secret revision identity");
}

void test_windows_drive_path_containment() {
#if defined(_WIN32)
    std::string norm;
    require(workerlet::host::units::normalize_posix_path("c:/data/./sub", &norm) &&
                norm == "C:/data/sub",
            "normalize_posix_path must canonicalize forward-slash Windows drive paths");
    require(workerlet::host::units::normalize_posix_path("C:/", &norm) && norm == "C:/",
            "normalize_posix_path must preserve Windows drive root");
    require(!workerlet::host::units::normalize_posix_path("C:\\data\\sub", &norm),
            "normalize_posix_path must reject backslash Windows paths");
    require(!workerlet::host::units::normalize_posix_path("C:/data/../secret", &norm),
            "normalize_posix_path must reject traversal in Windows drive paths");
    require(workerlet::host::units::fs_path_contained("C:/data/sub/file.txt", "C:/data"),
            "Windows drive subdir must be contained in parent dir");
    require(workerlet::host::units::fs_path_contained("c:/data/sub", "C:/"),
            "Windows drive path must be contained in same drive root");
    require(!workerlet::host::units::fs_path_contained("D:/data/sub", "C:/"),
            "different Windows drive must not be contained in C:/");
    require(!workerlet::host::units::fs_path_contained("C:/data/sub", "/"),
            "Windows drive path must not be contained in POSIX root /");
    require(!workerlet::host::units::fs_path_contained("/var/data", "C:/"),
            "POSIX path must not be contained in Windows drive root");
#endif
}

} // namespace

int main() {
    test_worker_ready_verification();
    test_binding_snapshot_carries_opaque_secret_revision();
    test_windows_drive_path_containment();
    test_snapshot_round_trip();
    test_snapshot_parser_is_exact_and_revalidates();
    test_snapshot_serializer_is_canonical_and_bounded();
    test_parse_app_bindings();
    test_compile_effective_bindings();
    test_subset_proofs_fail_closed();
    test_binding_port_list();
    test_digest_sensitivity_and_immutability();
    return 0;
}
