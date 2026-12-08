#pragma once

#include "device_protocol/outbox_recovery_context.h"
#include "services/storage_recovery_receipts.h"

namespace wqn::services {

enum class RecoveryHistoryDomain : uint8_t { kWord, kNote };

struct RecoveryHistoryQuery {
    RecoveryHistoryDomain domain = RecoveryHistoryDomain::kWord;
    protocol::outbox::ContextText<36> user_id{}, device_id{}, session_id{};
    std::array<uint8_t, 6> source_mac{};
    std::array<uint8_t, 32> manifest_sha256{}, elf_sha256{}, pairing_binding{};
    size_t receipt_count = 0;
};

struct RecoveryHistorySink {
    // Read an original request ID by index from the retained plan. A page's
    // IDs are copied before HTTPS. The plan must stay immutable for the round.
    esp_err_t (*receipt_id)(size_t, protocol::outbox::ContextText<64>*, void*) = nullptr;
    // Inspect a page (including session, before its dependent pages) or copy
    // it into discardable staging. The view expires on return. These callbacks
    // must not publish, ACK, install, or retain the page address.
    esp_err_t (*stage)(const protocol::outbox::RecoveryContextPage&, void*) = nullptr;
    void* context = nullptr;
};

struct RecoveryHistoryProof {
    esp_err_t error = ESP_FAIL;
    int http_status = 0;
    uint16_t pins = 0, candidates = 0, receipts = 0;
    protocol::outbox::ContextText<64> context_sha256{};
    bool complete = false;
};

// One read-only round outside the storage owner and UI. Identity comes from
// the pinned source and is checked against this device. Shares a single Wi-Fi
// demand, challenge and deadline. Failure requires discarding all provisional
// pages. Success proves complete receipt of bounded, correlated cloud pages.
// The coordinator still has to recheck all originals and adjudicate their
// contents before any repair. Callback work must honor the caller's deadline.
esp_err_t FetchStorageRecoveryHistory(const RecoveryHistoryQuery&, const RecoveryReceiptBudget&,
    const RecoveryHistorySink&, RecoveryHistoryProof*);

}  // namespace wqn::services
