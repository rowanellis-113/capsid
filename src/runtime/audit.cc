#include "common/protocol.h"
#include "workerlet/runtime.h"

#include <cstring>

extern "C" {

void workerlet_audit_record_init(workerlet_audit_record* record) {
    if (!record) {
        return;
    }
    std::memset(record, 0, sizeof(*record));
    record->struct_size = sizeof(*record);
}

workerlet_result workerlet_audit_record_decode(const workerlet_event* event,
                                               workerlet_audit_record* out_record) {
    if (!event || event->type != WORKERLET_EVENT_AUDIT || !out_record ||
        out_record->struct_size < sizeof(workerlet_audit_record) || !event->payload.data) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (event->payload.size > workerlet::protocol::kMaxPayloadSize) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    workerlet_audit_record decoded;
    workerlet_audit_record_init(&decoded);
    const uint8_t* cursor = event->payload.data;
    const uint8_t* end = cursor + event->payload.size;
    uint32_t stage = 0;
    uint32_t decision = 0;
    if (!workerlet::protocol::read_u32(&cursor, end, &decoded.version) || decoded.version != 1 ||
        !workerlet::protocol::read_u32(&cursor, end, &stage) ||
        !workerlet::protocol::read_u32(&cursor, end, &decision) ||
        !workerlet::protocol::read_u64(&cursor, end, &decoded.worker_id) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.rule_id) ||
        !workerlet::protocol::read_u32(&cursor, end, &decoded.policy_version)) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    decoded.stage = static_cast<workerlet_audit_stage>(stage);
    decoded.decision = static_cast<workerlet_audit_decision>(decision);
    decoded.request_id = event->request_id;
    if (decoded.worker_id == 0 || stage < WORKERLET_AUDIT_STAGE_BUILD ||
        stage > WORKERLET_AUDIT_STAGE_QUERY || decision > WORKERLET_AUDIT_PARTIAL) {
        return WORKERLET_PROTOCOL_ERROR;
    }

    workerlet_bytes* fields[] = {
        &decoded.application_identity, &decoded.module,   &decoded.capability,
        &decoded.resource_kind,        &decoded.resource, &decoded.manifest_hash};
    for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); ++index) {
        uint16_t size = 0;
        if (!workerlet::protocol::read_u16(&cursor, end, &size) ||
            static_cast<size_t>(end - cursor) < size) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        fields[index]->data = size == 0 ? NULL : cursor;
        fields[index]->size = size;
        cursor += size;
    }
    if (cursor != end || decoded.manifest_hash.size != 64) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    *out_record = decoded;
    return WORKERLET_OK;
}

} // extern "C"
