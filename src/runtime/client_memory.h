#pragma once

#include "workerlet/runtime.h"

namespace workerlet {
// Worker memoryMax can be finite even without a delegated cgroup. Pass it
// independently of the SDK address-space guard and the public descriptor.
workerlet_result spawn_with_memory_budget(const workerlet_worker_config* config,
                                          const workerlet_protocol_options* options,
                                          uint64_t memory_bytes, workerlet_worker** out_worker);
} // namespace workerlet
