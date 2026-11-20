#pragma once
#include "runtime/storage_evidence.h"
namespace wqn::services {
enum class StorageRecoveryExportKind : uint8_t { kLogical, kRaw };
struct StorageRecoveryExportResult {
    esp_err_t error = ESP_FAIL, source_error = ESP_FAIL, transfer_error = ESP_FAIL;
    uint32_t persisted_data_bytes = 0, persisted_frames = 0;
    bool source_complete = false, commit_acknowledged = false;
    bool identity_available = false;
    bool logical_manifest_verified = false;
    std::array<uint8_t, 16> capture_id{};
    std::array<uint8_t, 6> mac{};
    std::array<uint8_t, 32> firmware_elf_sha256{};
    std::array<uint8_t, 32> manifest_sha256{};
    std::array<uint8_t, 32> transcript_sha256{};
    esp_err_t outbox_inspection_error = ESP_FAIL;
    runtime::StorageEvidenceOutboxStatuses outbox;
};
// Boot-recovery owner only. Caller must already validate fresh device consent.
esp_err_t RunStorageRecoveryExportOnOwner(StorageRecoveryExportKind kind,
    bool (*cancelled)(void*), void* context, int64_t deadline_us,
    void (*progress)(uint32_t, void*), StorageRecoveryExportResult* result);
// Revalidate current device identity and the full logical export evidence
// against the original, device-verified delivery receipt. Read-only on owner.
esp_err_t RecheckStorageRecoveryExportOnOwner(const StorageRecoveryExportResult&,
    bool (*cancelled)(void*),void* context,int64_t deadline_us);
}
