#pragma once

#include <array>
#include <cstdint>
#include "services/storage_recovery_export.h"

namespace wqn::runtime { struct RecoveryCandidateStage; }

namespace wqn::services {

enum class RecoveryVerificationKind : uint8_t { kServerWord, kLocalWord, kNote };
enum class RecoveryVerificationPhase : uint8_t { kExport, kOriginals, kHistory, kRecheck, kComplete };

struct RecoveryVerificationFile {
    bool backup = false;
    uint32_t bytes = 0;
    std::array<uint8_t,32> sha256{};
};

struct RecoveryVerificationJournal {
    runtime::RecoveryJournalCopyRole role = runtime::RecoveryJournalCopyRole::kPrimary;
    uint32_t bytes = 0;
    std::array<uint8_t,32> sha256{};
};

// Fixed source pins and expected cloud owner from the confirmed recovery
// plan. Session ID and receipt IDs come exclusively from actual storage.
struct StorageRecoveryVerificationRequest {
    RecoveryVerificationKind kind = RecoveryVerificationKind::kServerWord;
    uint8_t mode = 0;
    std::array<char,37> user_id{}, device_id{}, expected_session_id{};
    std::array<uint8_t,16> capture_id{};
    std::array<uint8_t,32> manifest_sha256{};
    RecoveryVerificationFile session, descriptor, eligibility;
    RecoveryVerificationJournal journal;
};

struct StorageRecoveryVerificationResult {
    esp_err_t error = ESP_FAIL;
    RecoveryVerificationPhase phase = RecoveryVerificationPhase::kExport;
    int http_status = 0;
    uint16_t pins = 0, retained_candidates = 0, historical_candidates = 0;
    uint16_t found_receipts = 0, missing_receipts = 0, conflicting_receipts = 0;
    uint16_t duplicate_observations = 0, other_session_observations = 0;
    esp_err_t candidate_journal_error = ESP_ERR_NOT_FOUND;
    esp_err_t candidate_checkpoint_error = ESP_ERR_NOT_FOUND;
    esp_err_t candidate_metadata_error = ESP_ERR_NOT_FOUND;
    uint16_t candidate_acknowledgements = 0;
    bool candidate_reviewed = false;
    uint64_t server_next_sequence = 0;
    std::array<uint8_t,32> manifest_sha256{}, originals_fingerprint{};
    std::array<char,65> context_sha256{};
    bool complete = false;
};

// Synchronous coordinator worker. The caller supplies the last successful
// logical export obtained on this device. Route storage I/O to its owner, then
// compare cloud history and recheck the SAME admitted originals. Errors discard
// all partial evidence. A complete result is read-only evidence; missing,
// conflicting and other-session facts and any unseen candidates remain open.
esp_err_t RunStorageRecoveryVerification(const StorageRecoveryVerificationRequest&,
    const StorageRecoveryExportResult&, bool (*cancelled)(void*), void* context,
    int64_t deadline_us, StorageRecoveryVerificationResult*, const runtime::RecoveryCandidateStage* = nullptr);

} // namespace wqn::services
