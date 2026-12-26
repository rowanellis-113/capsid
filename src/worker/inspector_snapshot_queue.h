#ifndef WORKERLET_INSPECTOR_SNAPSHOT_QUEUE_H
#define WORKERLET_INSPECTOR_SNAPSHOT_QUEUE_H

#include "common/protocol.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace workerlet {

// Shared production replay helper for a deferred snapshot overflow disconnect
// (C2 closure). Ensures both already-attached generations AND newly accepted
// Host generations whose kClientConnected was rejected or evicted at control
// queue capacity receive exactly one generation-matched 1013 close request.
template <typename ClearStateFn, typename SendDisconnectFn>
inline bool apply_snapshot_overflow_disconnect(bool client_connected, uint32_t active_conn_seq,
                                               uint32_t* max_seen_conn_seq, uint64_t target_id,
                                               uint32_t overflow_conn_seq,
                                               ClearStateFn&& clear_state,
                                               SendDisconnectFn&& send_disconnect) {
    if (!max_seen_conn_seq || overflow_conn_seq == 0) {
        return false;
    }
    if (client_connected && active_conn_seq == overflow_conn_seq) {
        clear_state();
        send_disconnect(target_id, overflow_conn_seq, uint16_t(1013), "inbox full");
        return true;
    }
    if (overflow_conn_seq > *max_seen_conn_seq) {
        *max_seen_conn_seq = overflow_conn_seq;
        clear_state();
        send_disconnect(target_id, overflow_conn_seq, uint16_t(1013), "inbox full");
        return true;
    }
    return false;
}

// Bounded FIFO queue for Inspector frames (kInspectorControl / kInspectorMessage)
// observed while QJS_CdpDispatch() is executing a heap snapshot.
//
// Guarantees:
//   - Preserves wire arrival order between admitted connection-lifecycle controls
//     and subsequent messages so new generations never lose their first command.
//   - Reserves one dedicated uint32_t overflow-generation slot per registered
//     Inspector target via reserve_target() BEFORE the Worker advertises targets
//     to the Host, so NO registered target can ever lose its 1013 close outcome
//     regardless of how many targets exist or overflow concurrently.
//   - Hard fixed upper bound on ALL retained entries before replay:
//       * entries_ holds ONLY admitted kControl (<= max_control_frames) and
//         admitted kMessage (<= max_message_frames); overflow records NEVER
//         accumulate inside entries_.
//       * registered_slots_ holds at most ONE pending overflow generation per
//         registered target (updated in place across successive generations with
//         zero dynamic allocation during snapshot polling).
//       * shutdown_prepare_frame_ occupies a dedicated 1-slot buffer so op = 5
//         never drops even when both message and control queues are 100% full.
//   - Evicting a pending kClientConnected for another target to make room for an
//     essential kClientDisconnected records a definite 1013 overflow disconnect
//     outcome in that victim target's reserved slot and purges its queued
//     messages.
class InspectorSnapshotDeferredQueue {
  public:
    struct Budget {
        size_t max_message_frames = 2048u;
        size_t max_message_bytes = 16u * 1024u * 1024u;
        size_t max_control_frames = 256u;
        size_t max_control_bytes = 256u * 1024u;
    };

    enum class EntryKind {
        kControl,
        kMessage,
    };

    struct Entry {
        EntryKind kind = EntryKind::kControl;
        protocol::Frame frame;
        uint64_t target_id = 0;
        uint32_t conn_seq = 0;
        size_t wire_bytes = 0;
    };

    struct OverflowDisconnect {
        uint64_t target_id = 0;
        uint32_t conn_seq = 0;
    };

    enum class AdmitResult {
        kAdmitted,
        kShutdownPrepared,
        kDroppedAlreadyOverflowed,
        kOverflowedTarget,
        kUnknownTargetIgnored,
    };

    InspectorSnapshotDeferredQueue() = default;
    explicit InspectorSnapshotDeferredQueue(Budget budget) : budget_(budget) {}

    void set_budget(Budget budget) noexcept { budget_ = budget; }
    const Budget& budget() const noexcept { return budget_; }

    // Reserves one fixed overflow-disconnect generation slot for target_id
    // before the Worker advertises that target to the Host. Idempotent.
    void reserve_target(uint64_t target_id) {
        if (find_target_slot(target_id) != nullptr) {
            return;
        }
        TargetOverflowSlot slot;
        slot.target_id = target_id;
        slot.pending_conn_seq = 0;
        registered_slots_.push_back(slot);
    }

    size_t registered_target_count() const noexcept { return registered_slots_.size(); }

    AdmitResult push_control(protocol::Frame frame, const protocol::InspectorControlPayload* ctrl) {
        const size_t wire_bytes = protocol::kHeaderSize + frame.payload.size();
        if (ctrl && ctrl->op == protocol::kInspectorOpShutdownPrepare && frame.request_id == 0) {
            if (!has_shutdown_prepare_) {
                shutdown_prepare_frame_ = std::move(frame);
                has_shutdown_prepare_ = true;
            }
            return AdmitResult::kShutdownPrepared;
        }
        const uint64_t target_id = frame.request_id;
        TargetOverflowSlot* slot = find_target_slot(target_id);
        if (!slot) {
            return AdmitResult::kUnknownTargetIgnored;
        }
        const uint32_t conn_seq = ctrl ? ctrl->conn_seq : 0;

        if (control_frames_ < budget_.max_control_frames &&
            wire_bytes <= budget_.max_control_bytes &&
            control_bytes_ <= budget_.max_control_bytes - wire_bytes) {
            if (ctrl && ctrl->op == protocol::kInspectorOpClientConnected) {
                // Newly admitted generation supersedes any prior overflowed
                // generation on this target.
                if (slot->pending_conn_seq != 0 && conn_seq > slot->pending_conn_seq) {
                    slot->pending_conn_seq = 0;
                }
            }
            Entry e;
            e.kind = EntryKind::kControl;
            e.frame = std::move(frame);
            e.target_id = target_id;
            e.conn_seq = conn_seq;
            e.wire_bytes = wire_bytes;
            entries_.push_back(std::move(e));
            ++control_frames_;
            control_bytes_ += wire_bytes;
            return AdmitResult::kAdmitted;
        }

        // Control queue at capacity: essential kClientDisconnected must still be
        // delivered. First prefer evicting non-lifecycle interrupt controls
        // (pause/terminate); only if none exist, evict a pending kClientConnected
        // and record a definite 1013 overflow disconnect in that victim target's
        // reserved slot.
        if (ctrl && ctrl->op == protocol::kInspectorOpClientDisconnected) {
            if (evict_controls_for_disconnect(wire_bytes)) {
                Entry e;
                e.kind = EntryKind::kControl;
                e.frame = std::move(frame);
                e.target_id = target_id;
                e.conn_seq = conn_seq;
                e.wire_bytes = wire_bytes;
                entries_.push_back(std::move(e));
                ++control_frames_;
                control_bytes_ += wire_bytes;
                return AdmitResult::kAdmitted;
            }
            record_target_overflow(slot, conn_seq);
            return AdmitResult::kOverflowedTarget;
        }

        // Control rejected at capacity (including a newly accepted Host
        // kClientConnected): record a definite 1013 disconnect in the target's
        // pre-reserved slot without growing entries_.
        record_target_overflow(slot, conn_seq);
        return AdmitResult::kOverflowedTarget;
    }

    AdmitResult push_message(protocol::Frame frame) {
        const uint64_t target_id = frame.request_id;
        TargetOverflowSlot* slot = find_target_slot(target_id);
        if (!slot) {
            return AdmitResult::kUnknownTargetIgnored;
        }
        uint32_t conn_seq = 0;
        const uint8_t* slice_data = nullptr;
        size_t slice_size = 0;
        std::string err;
        const bool decoded = protocol::decode_inspector_message_view(
            frame.payload.empty() ? nullptr : frame.payload.data(), frame.payload.size(), &conn_seq,
            &slice_data, &slice_size, &err);
        if (decoded && slot->pending_conn_seq != 0 && slot->pending_conn_seq == conn_seq) {
            return AdmitResult::kDroppedAlreadyOverflowed;
        }
        const size_t wire_bytes = protocol::kHeaderSize + frame.payload.size();
        if (message_frames_ < budget_.max_message_frames &&
            wire_bytes <= budget_.max_message_bytes &&
            message_bytes_ <= budget_.max_message_bytes - wire_bytes) {
            Entry e;
            e.kind = EntryKind::kMessage;
            e.frame = std::move(frame);
            e.target_id = target_id;
            e.conn_seq = conn_seq;
            e.wire_bytes = wire_bytes;
            entries_.push_back(std::move(e));
            ++message_frames_;
            message_bytes_ += wire_bytes;
            return AdmitResult::kAdmitted;
        }

        // Definite overflow outcome for this (target_id, conn_seq): purge queued
        // partial/complete messages for this generation cleanly, record a single
        // per-target 1013 disconnect in the target's reserved slot, and leave all
        // other targets intact.
        record_target_overflow(slot, conn_seq);
        return AdmitResult::kOverflowedTarget;
    }

    bool is_target_overflowed(uint64_t target_id, uint32_t conn_seq) const {
        const TargetOverflowSlot* slot = find_target_slot(target_id);
        return slot != nullptr && slot->pending_conn_seq != 0 && slot->pending_conn_seq == conn_seq;
    }

    bool has_shutdown_prepare() const noexcept { return has_shutdown_prepare_; }

    bool take_shutdown_prepare(protocol::Frame* out) {
        if (!has_shutdown_prepare_) {
            return false;
        }
        if (out) {
            *out = std::move(shutdown_prepare_frame_);
        }
        shutdown_prepare_frame_ = protocol::Frame();
        has_shutdown_prepare_ = false;
        return true;
    }

    bool empty() const noexcept {
        return entries_.empty() && overflow_disconnect_count() == 0 && !has_shutdown_prepare_;
    }

    bool pop_front(Entry* out) {
        if (entries_.empty() || !out) {
            return false;
        }
        *out = std::move(entries_.front());
        entries_.pop_front();
        if (out->kind == EntryKind::kControl) {
            control_frames_ = control_frames_ > 0 ? control_frames_ - 1 : 0;
            control_bytes_ =
                control_bytes_ >= out->wire_bytes ? control_bytes_ - out->wire_bytes : 0;
        } else {
            message_frames_ = message_frames_ > 0 ? message_frames_ - 1 : 0;
            message_bytes_ =
                message_bytes_ >= out->wire_bytes ? message_bytes_ - out->wire_bytes : 0;
        }
        return true;
    }

    std::vector<OverflowDisconnect> take_overflow_disconnects() {
        std::vector<OverflowDisconnect> out;
        for (size_t i = 0; i < registered_slots_.size(); ++i) {
            if (registered_slots_[i].pending_conn_seq != 0) {
                OverflowDisconnect od;
                od.target_id = registered_slots_[i].target_id;
                od.conn_seq = registered_slots_[i].pending_conn_seq;
                registered_slots_[i].pending_conn_seq = 0;
                out.push_back(od);
            }
        }
        return out;
    }

    // Clears all pending deferred entries and pending overflow markers while
    // preserving reserved per-target slots for future snapshots in this worker.
    void clear() {
        entries_.clear();
        shutdown_prepare_frame_ = protocol::Frame();
        has_shutdown_prepare_ = false;
        for (size_t i = 0; i < registered_slots_.size(); ++i) {
            registered_slots_[i].pending_conn_seq = 0;
        }
        message_frames_ = 0;
        message_bytes_ = 0;
        control_frames_ = 0;
        control_bytes_ = 0;
    }

    // Full teardown: clears all pending state and releases reserved target slots.
    void reset_targets() {
        clear();
        registered_slots_.clear();
    }

    size_t message_frames() const noexcept { return message_frames_; }
    size_t message_bytes() const noexcept { return message_bytes_; }
    size_t control_frames() const noexcept { return control_frames_; }
    size_t control_bytes() const noexcept { return control_bytes_; }
    size_t entry_count() const noexcept { return entries_.size(); }
    size_t overflow_disconnect_count() const noexcept {
        size_t count = 0;
        for (size_t i = 0; i < registered_slots_.size(); ++i) {
            if (registered_slots_[i].pending_conn_seq != 0) {
                ++count;
            }
        }
        return count;
    }
    size_t total_retained_entries() const noexcept {
        return entries_.size() + overflow_disconnect_count() + (has_shutdown_prepare_ ? 1u : 0u);
    }

  private:
    struct TargetOverflowSlot {
        uint64_t target_id = 0;
        uint32_t pending_conn_seq = 0;
    };

    TargetOverflowSlot* find_target_slot(uint64_t target_id) noexcept {
        for (size_t i = 0; i < registered_slots_.size(); ++i) {
            if (registered_slots_[i].target_id == target_id) {
                return &registered_slots_[i];
            }
        }
        return nullptr;
    }

    const TargetOverflowSlot* find_target_slot(uint64_t target_id) const noexcept {
        for (size_t i = 0; i < registered_slots_.size(); ++i) {
            if (registered_slots_[i].target_id == target_id) {
                return &registered_slots_[i];
            }
        }
        return nullptr;
    }

    static bool decode_ctrl_op(const protocol::Frame& frame, uint8_t* op_out) {
        protocol::InspectorControlPayload decoded;
        std::string err;
        if (!protocol::decode_inspector_control(frame.payload.empty() ? nullptr
                                                                      : frame.payload.data(),
                                                frame.payload.size(), &decoded, &err)) {
            return false;
        }
        if (op_out) {
            *op_out = decoded.op;
        }
        return true;
    }

    bool has_control_room(size_t needed_bytes) const noexcept {
        return control_frames_ < budget_.max_control_frames &&
               needed_bytes <= budget_.max_control_bytes &&
               control_bytes_ <= budget_.max_control_bytes - needed_bytes;
    }

    bool evict_controls_for_disconnect(size_t needed_bytes) {
        if (needed_bytes > budget_.max_control_bytes || budget_.max_control_frames == 0) {
            return false;
        }
        // Pass 1: evict non-lifecycle interrupt controls first (pause / terminate).
        for (std::deque<Entry>::iterator it = entries_.begin();
             it != entries_.end() && !has_control_room(needed_bytes);) {
            if (it->kind != EntryKind::kControl) {
                ++it;
                continue;
            }
            uint8_t op = 0;
            const bool ok = decode_ctrl_op(it->frame, &op);
            if (ok && (op == protocol::kInspectorOpClientDisconnected ||
                       op == protocol::kInspectorOpClientConnected)) {
                ++it;
                continue;
            }
            const size_t freed = it->wire_bytes;
            it = entries_.erase(it);
            control_frames_ = control_frames_ > 0 ? control_frames_ - 1 : 0;
            control_bytes_ = control_bytes_ >= freed ? control_bytes_ - freed : 0;
        }
        if (has_control_room(needed_bytes)) {
            return true;
        }
        // Pass 2: if still full, evict pending kClientConnected controls and record a
        // definite 1013 overflow disconnect outcome in each evicted victim target's
        // pre-reserved slot so no accepted Host generation is ever stranded.
        for (std::deque<Entry>::iterator it = entries_.begin();
             it != entries_.end() && !has_control_room(needed_bytes);) {
            if (it->kind != EntryKind::kControl) {
                ++it;
                continue;
            }
            uint8_t op = 0;
            if (!decode_ctrl_op(it->frame, &op) || op != protocol::kInspectorOpClientConnected) {
                ++it;
                continue;
            }
            const uint64_t victim_target = it->target_id;
            const uint32_t victim_seq = it->conn_seq;
            const size_t freed = it->wire_bytes;
            it = entries_.erase(it);
            control_frames_ = control_frames_ > 0 ? control_frames_ - 1 : 0;
            control_bytes_ = control_bytes_ >= freed ? control_bytes_ - freed : 0;
            if (TargetOverflowSlot* victim_slot = find_target_slot(victim_target)) {
                record_target_overflow(victim_slot, victim_seq);
            }
            // record_target_overflow may erase messages from entries_, so restart scan.
            it = entries_.begin();
        }
        return has_control_room(needed_bytes);
    }

    void record_target_overflow(TargetOverflowSlot* slot, uint32_t conn_seq) {
        if (!slot) {
            return;
        }
        const uint64_t target_id = slot->target_id;
        if (conn_seq != 0 && conn_seq > slot->pending_conn_seq) {
            slot->pending_conn_seq = conn_seq;
        }
        // Purge queued messages and any pending kClientConnected for this exact
        // condemned (target_id, conn_seq) so partial fragments never leak
        // accounting and condemned connections never hog control slots.
        for (std::deque<Entry>::iterator it = entries_.begin(); it != entries_.end();) {
            if (it->target_id == target_id && it->conn_seq == conn_seq) {
                if (it->kind == EntryKind::kMessage) {
                    message_frames_ = message_frames_ > 0 ? message_frames_ - 1 : 0;
                    message_bytes_ =
                        message_bytes_ >= it->wire_bytes ? message_bytes_ - it->wire_bytes : 0;
                    it = entries_.erase(it);
                    continue;
                }
                if (it->kind == EntryKind::kControl) {
                    uint8_t op = 0;
                    if (decode_ctrl_op(it->frame, &op) &&
                        op == protocol::kInspectorOpClientConnected) {
                        control_frames_ = control_frames_ > 0 ? control_frames_ - 1 : 0;
                        control_bytes_ =
                            control_bytes_ >= it->wire_bytes ? control_bytes_ - it->wire_bytes : 0;
                        it = entries_.erase(it);
                        continue;
                    }
                }
            }
            ++it;
        }
    }

    Budget budget_;
    std::deque<Entry> entries_;
    bool has_shutdown_prepare_ = false;
    protocol::Frame shutdown_prepare_frame_;
    // Fixed per-registered-target overflow outcome slots reserved before target
    // advertisement; zero dynamic allocation during snapshot polling.
    std::vector<TargetOverflowSlot> registered_slots_;
    size_t message_frames_ = 0;
    size_t message_bytes_ = 0;
    size_t control_frames_ = 0;
    size_t control_bytes_ = 0;
};

} // namespace workerlet

#endif
