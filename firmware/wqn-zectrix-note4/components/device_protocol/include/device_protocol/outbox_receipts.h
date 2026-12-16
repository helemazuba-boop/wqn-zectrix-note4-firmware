#pragma once

#include <array>
#include <cstddef>
#include <string_view>
#include "esp_err.h"

namespace wqn::protocol::outbox {
#ifndef WQN_OUTBOX_RECEIPTS_SCHEMA_SHA256
#error "outbox receipt schema hash must be injected by the component build"
#endif
inline constexpr char kReceiptSchemaSha256[] = WQN_OUTBOX_RECEIPTS_SCHEMA_SHA256;
inline constexpr size_t kMaxReceiptIds = 64;
inline constexpr size_t kMaxReceiptRequestBytes = 16384;
inline constexpr size_t kMaxReceiptResponseBytes = 65536;
inline constexpr char kReceiptContract[] = "outbox-reconciliation-v1";
inline constexpr char kReceiptSourceRequestHeader[] = "X-WQN-Source-Mac";
inline constexpr char kReceiptSourceResponseHeader[] = "X-WQN-Receipt-Source-Mac";

// Views must remain immutable and alive throughout a synchronous codec call.
// Actor/session/mode are independently pinned caller claims, not repair power.
struct ReceiptQuery {
    std::string_view user_id, device_id, session_id, domain, mode;
    std::array<std::string_view, kMaxReceiptIds> request_ids{};
    size_t count = 0;
};
struct ReceiptMetadata {
    std::string_view request_id, boot_id, firmware_version;
};

esp_err_t ValidateReceiptQuery(const ReceiptQuery& query);
// On success, caller owns *body and releases it with cJSON_free. No partial
// output survives failure. No storage, clocks, auth, network or repair effects.
esp_err_t BuildReceiptRequest(const ReceiptQuery& query,
    const ReceiptMetadata& metadata, char** body, size_t* bytes);
// Validates the complete success envelope and every original ordered request.
// Retains all source bytes at the caller; no timestamp/counter projection,
// ACK/skip/replay, or installation authority is produced by this API.
esp_err_t ValidateReceiptResponse(const ReceiptQuery& query,
    std::string_view expected_request_id, const char* body, size_t bytes);
}  // namespace wqn::protocol::outbox
