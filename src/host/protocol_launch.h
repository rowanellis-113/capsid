#ifndef WORKERLET_HOST_PROTOCOL_LAUNCH_H
#define WORKERLET_HOST_PROTOCOL_LAUNCH_H

#include "workerlet/runtime.h"

#include "host/host_config_model.h"
#include "common/protocol.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace workerlet {
namespace host {

// First-party hosts launch workers through workerlet_worker_spawn_ex at wire
// version 4, requesting the default WebSocket/channel capability set
// (DUPLEX_CHANNEL | UPGRADE | CHANNEL_LAYOUT_A2 | CHANNEL_CONFIRM |
// CHANNEL_CLOSE_FINAL | FETCH_UPGRADE | CONNECTION_LIFETIME). When a
// host.json "channels" section is configured, from() additionally requests
// WORKERLET_PROTOCOL_CAP_HALF_CLOSE and forwards the configured channel limits.
// When an app uses workerlet/app-v3 (Native Module Worker), configure_module_worker()
// upgrades the descriptor to descriptor_version == 2, sets
// WORKERLET_PROTOCOL_CAP_MODULE_WORKER, and binds owned workerlet_module_worker_options.
// A worker that does not answer a capability bit leaves it out of the
// effective set so unsupported operations fail fast and explicitly. The wire
// version is never auto-downgraded.
struct ProtocolLaunch {
    workerlet_protocol_options options{};
    bool module_worker_enabled = false;
    workerlet_module_worker_options module_worker_options{};
    std::vector<std::pair<std::string, std::string>> module_worker_env_storage;
    std::vector<workerlet_binding_env_entry> module_worker_env_entries;

    // The options descriptor must ALWAYS be initialized (two-way size
    // negotiation stamps the caller size); a raw aggregate default
    // would leave struct_size at zero and spawn_ex would refuse.
    ProtocolLaunch() {
        workerlet_protocol_options_init(&options, sizeof(options));
        options.capabilities =
            WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
            WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
            WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL | WORKERLET_PROTOCOL_CAP_FETCH_UPGRADE |
            WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME;
    }

    ProtocolLaunch(const ProtocolLaunch& other)
        : options(other.options), module_worker_enabled(other.module_worker_enabled),
          module_worker_options(other.module_worker_options),
          module_worker_env_storage(other.module_worker_env_storage) {
        rebind_module_worker_pointers();
    }

    ProtocolLaunch& operator=(const ProtocolLaunch& other) {
        if (this != &other) {
            options = other.options;
            module_worker_enabled = other.module_worker_enabled;
            module_worker_options = other.module_worker_options;
            module_worker_env_storage = other.module_worker_env_storage;
            rebind_module_worker_pointers();
        }
        return *this;
    }

    ProtocolLaunch(ProtocolLaunch&& other) noexcept
        : options(other.options), module_worker_enabled(other.module_worker_enabled),
          module_worker_options(other.module_worker_options),
          module_worker_env_storage(std::move(other.module_worker_env_storage)) {
        rebind_module_worker_pointers();
    }

    ProtocolLaunch& operator=(ProtocolLaunch&& other) noexcept {
        if (this != &other) {
            options = other.options;
            module_worker_enabled = other.module_worker_enabled;
            module_worker_options = other.module_worker_options;
            module_worker_env_storage = std::move(other.module_worker_env_storage);
            rebind_module_worker_pointers();
        }
        return *this;
    }

    void configure_module_worker(
        std::uint32_t tail_timeout_ms, std::uint32_t max_active_tails,
        const std::vector<std::pair<std::string, std::string>>& explicit_binding_env_names) {
        module_worker_enabled = true;
        options.descriptor_version = std::max<std::uint32_t>(
            options.descriptor_version, WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2);
        options.capabilities |= WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
        module_worker_options = workerlet_module_worker_options{};
        module_worker_options.struct_size = sizeof(workerlet_module_worker_options);
        module_worker_options.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
        module_worker_options.tail_timeout_ms = tail_timeout_ms;
        module_worker_options.max_active_tails = max_active_tails;
        module_worker_env_storage = explicit_binding_env_names;
        rebind_module_worker_pointers();
    }

    void configure_borrowed_source(std::int64_t handle, std::uint64_t size) {
        options.descriptor_version = std::max<std::uint32_t>(
            options.descriptor_version, WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3);
        options.borrowed_source_handle = handle;
        options.borrowed_source_size = size;
    }

    void configure_compatibility(bool nodejs_compat, bool service_worker_syntax) {
        if (!nodejs_compat && !service_worker_syntax) {
            return;
        }
        options.descriptor_version = std::max<std::uint32_t>(
            options.descriptor_version, WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2);
        if (nodejs_compat) {
            options.capabilities |= WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT;
        }
        if (service_worker_syntax) {
            options.capabilities |= WORKERLET_PROTOCOL_CAP_SERVICE_WORKER;
        }
    }

    void rebind_module_worker_pointers() {
        module_worker_env_entries.clear();
        if (!module_worker_enabled) {
            options.module_worker = nullptr;
            return;
        }
        module_worker_env_entries.reserve(module_worker_env_storage.size());
        for (const auto& entry : module_worker_env_storage) {
            workerlet_binding_env_entry c_entry{};
            c_entry.binding_id = entry.first.c_str();
            c_entry.env_name = entry.second.c_str();
            module_worker_env_entries.push_back(c_entry);
        }
        module_worker_options.binding_env_entries =
            module_worker_env_entries.empty() ? nullptr : module_worker_env_entries.data();
        module_worker_options.binding_env_count =
            static_cast<std::uint32_t>(module_worker_env_entries.size());
        options.module_worker = &module_worker_options;
    }

    static ProtocolLaunch from(const ChannelsConfig& channels) {
        ProtocolLaunch launch;
        if (channels.configured) {
            launch.options.capabilities =
                WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL |
                WORKERLET_PROTOCOL_CAP_UPGRADE | WORKERLET_PROTOCOL_CAP_HALF_CLOSE |
                WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
                WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL | WORKERLET_PROTOCOL_CAP_FETCH_UPGRADE |
                WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME;
            launch.options.max_channels = channels.max_channels;
            launch.options.max_message_bytes = channels.max_message_bytes;
            launch.options.reassembly_budget_bytes = channels.reassembly_budget_bytes;
            launch.options.send_budget_bytes = channels.send_budget_bytes;
            launch.options.close_timeout_ms = channels.close_timeout_ms;
            launch.options.dial_timeout_ms = channels.dial_timeout_ms;
            launch.options.idle_timeout_ms = channels.idle_timeout_ms;
            launch.options.per_channel_queue_bytes = channels.per_channel_queue_bytes;
        }
        return launch;
    }
};

inline workerlet_result spawn_with_protocol(const workerlet_worker_config* config,
                                            const ProtocolLaunch& launch, workerlet_worker** out) {
    return workerlet_worker_spawn_ex(config, &launch.options, out);
}

} // namespace host
} // namespace workerlet

#endif
