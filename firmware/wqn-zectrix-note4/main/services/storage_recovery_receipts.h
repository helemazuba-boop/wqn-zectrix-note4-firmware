#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include "esp_err.h"
#include "device_protocol/outbox_receipts.h"

namespace wqn::services {
struct RecoveryReceiptBudget {
    int64_t deadline_us = 0; // Absolute esp_timer time, at most 90 s from admission.
    bool (*cancelled)(void*) = nullptr;
    void* context = nullptr;
};
struct RecoveryReceiptBufferDeleter { void operator()(char* value) const; };
struct RecoveryReceiptSnapshot {
    esp_err_t error = ESP_FAIL;
    int http_status = 0;
    bool complete = false; // Read evidence only; never repair/install authority.
    char request_id[65] = {};
    std::array<uint8_t,6> source_mac{};
    size_t bytes = 0;
    std::unique_ptr<char,RecoveryReceiptBufferDeleter> body;
};

// Synchronous recovery-coordinator call, never on UI or storage-owner tasks.
// Reads credentials on StorageService, owns its explicit network demand, and
// only returns a fully validated response buffer. No caller-selected endpoint,
// token, MAC, request nonce, redirects, retries, credential clearing or writes.
// Query views must be immutable during admission; an owned copy precedes I/O.
// Deadline/cancellation are cooperative around SDK/storage calls, not hard
// preemption of NVS, DNS, TLS, driver calls or cleanup.
esp_err_t FetchStorageRecoveryReceipts(const protocol::outbox::ReceiptQuery& query,
    const RecoveryReceiptBudget& budget, RecoveryReceiptSnapshot* result);
}  // namespace wqn::services
