#ifndef WORKERLET_CLIENT_CHANNEL_STATE_H
#define WORKERLET_CLIENT_CHANNEL_STATE_H
#include "workerlet/runtime.h"
#include "common/channel_state.h"
#include "common/egress_policy.h"
namespace workerlet {
// Host-internal read-only snapshot, on the Runtime handle's owner thread.
// Never reads borrowed event bytes or changes the published ABI layout.
bool client_channel_snapshot(const workerlet_worker* worker, uint32_t id, ChannelEntry* out);
bool client_channel_limits(const workerlet_worker* worker, protocol::ChannelLimits* out);
bool client_pending_dial(const workerlet_worker* worker, uint64_t id, ChannelEntry* entry,
                         bool* cancelled = nullptr, bool* unresolved = nullptr);
bool client_egress_snapshot(const workerlet_worker* worker, EgressPolicy* out);
bool client_dial_must_reject(const workerlet_worker* worker, uint64_t id, uint32_t* reason);
// Nonblocking variant of workerlet_worker_flush: attempts immediate socket writes
// and returns WORKERLET_WOULD_BLOCK without blocking in a 5s poll() wait.
// When flushed_bytes is non-null, writes the total byte count drained from the
// outbound write buffer during this call.
workerlet_result client_flush_nonblocking(workerlet_worker* worker,
                                          size_t* flushed_bytes = nullptr);
}
#endif
