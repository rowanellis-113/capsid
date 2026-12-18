#pragma once

#include "capsid/runtime.h"

namespace capsid {
// Managed memoryMax can be finite even without a delegated cgroup. Pass it
// independently of the SDK address-space guard and the public descriptor.
capsid_result spawn_with_memory_budget(const capsid_worker_config* config,
                                       const capsid_protocol_options* options,
                                       uint64_t memory_bytes, capsid_worker** out_worker);
} // namespace capsid
