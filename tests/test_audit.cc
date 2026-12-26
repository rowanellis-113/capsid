#include "common/protocol.h"
#include "workerlet/runtime.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void fail(const std::string& message) {
    std::cerr << "test-audit: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

void append_string(std::vector<uint8_t>* payload, const std::string& value) {
    workerlet::protocol::append_u16(payload, static_cast<uint16_t>(value.size()));
    payload->insert(payload->end(), value.begin(), value.end());
}

std::vector<uint8_t> valid_payload() {
    std::vector<uint8_t> payload;
    workerlet::protocol::append_u32(&payload, 1);
    workerlet::protocol::append_u32(&payload, WORKERLET_AUDIT_STAGE_OPERATION);
    workerlet::protocol::append_u32(&payload, WORKERLET_AUDIT_DENY);
    workerlet::protocol::append_u64(&payload, 1234);
    workerlet::protocol::append_u32(&payload, 77);
    workerlet::protocol::append_u32(&payload, WORKERLET_CAPABILITY_POLICY_VERSION);
    append_string(&payload, "application-a");
    append_string(&payload, "");
    append_string(&payload, "net");
    append_string(&payload, "host");
    append_string(&payload, "api.example.com:443");
    append_string(&payload, "0123456789abcdef0123456789abcdef"
                            "0123456789abcdef0123456789abcdef");
    return payload;
}

workerlet_result decode(const std::vector<uint8_t>& payload, workerlet_audit_record* record) {
    workerlet_event event = {};
    event.struct_size = sizeof(event);
    event.type = WORKERLET_EVENT_AUDIT;
    event.request_id = 42;
    event.payload.data = payload.empty() ? NULL : &payload[0];
    event.payload.size = payload.size();
    return workerlet_audit_record_decode(&event, record);
}

} // namespace

int main() {
    const std::vector<uint8_t> valid = valid_payload();
    workerlet_audit_record record;
    workerlet_audit_record_init(&record);
    require(decode(valid, &record) == WORKERLET_OK, "valid audit payload was rejected");
    require(record.version == 1 && record.worker_id == 1234 && record.request_id == 42 &&
                record.rule_id == 77 && record.capability.size == 3 &&
                std::memcmp(record.capability.data, "net", 3) == 0 &&
                record.manifest_hash.size == 64,
            "valid audit fields decoded incorrectly");

    for (size_t size = 0; size < valid.size(); ++size) {
        std::vector<uint8_t> truncated(valid.begin(), valid.begin() + size);
        workerlet_audit_record_init(&record);
        require(decode(truncated, &record) != WORKERLET_OK, "truncated audit payload was accepted");
    }

    std::vector<uint8_t> trailing = valid;
    trailing.push_back(0);
    workerlet_audit_record_init(&record);
    require(decode(trailing, &record) == WORKERLET_PROTOCOL_ERROR,
            "audit trailing byte was accepted");

    std::vector<uint8_t> invalid_stage = valid;
    invalid_stage[4] = 0xff;
    workerlet_audit_record_init(&record);
    require(decode(invalid_stage, &record) == WORKERLET_PROTOCOL_ERROR,
            "unknown audit stage was accepted");

    workerlet_audit_record too_small;
    workerlet_audit_record_init(&too_small);
    too_small.struct_size = sizeof(too_small) - 1;
    require(decode(valid, &too_small) == WORKERLET_INVALID_ARGUMENT,
            "short audit output descriptor was accepted");
    return 0;
}
