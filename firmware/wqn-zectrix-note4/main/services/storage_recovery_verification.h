#pragma once

#include <array>
#include <cstdint>
#include "services/storage_recovery_export.h"
#include "runtime/recovery_candidate_scope.h"
#include "runtime/recovery_damaged_selection.h"
#include "device_protocol/receipt_values.h"

namespace wqn::runtime { struct RecoveryCandidateStage; }
namespace wqn::runtime { struct RecoveryInstallPlan; }
namespace wqn::runtime { class RecoveryInstallEvidence; }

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

// The per-session fields map to fixed native paths and an expected UUID.
// Shared evidence and journal pins bind every session in a batch.
struct RecoveryVerificationSession {
    RecoveryVerificationKind kind = RecoveryVerificationKind::kServerWord;
    uint8_t mode = 0;
    std::array<char,37> expected_session_id{};
    RecoveryVerificationFile session, descriptor, eligibility;
};
struct StorageRecoveryVerificationRequest : RecoveryVerificationSession {
    std::array<char,37> user_id{}, device_id{};
    std::array<uint8_t,16> capture_id{};
    std::array<uint8_t,32> manifest_sha256{};
    RecoveryVerificationJournal journal;
    // User-confirmed damaged input belongs to the single-session read-only
    // path. Copied into checked PSRAM before any source or network work.
    const runtime::RecoveryDamagedJournalSelection* damaged = nullptr;
};

struct StorageRecoveryVerificationPlan {
    StorageRecoveryVerificationRequest first;
    std::array<RecoveryVerificationSession,runtime::kRecoveryCandidateReviewSessions-1> remaining{};
    std::array<uint8_t,32> candidate_manifest_sha256{};
    runtime::RecoveryDamagedJournalSelection damaged;
    uint8_t sessions = 0;
    bool reconstructed = false;

    const RecoveryVerificationSession& Session(uint8_t index) const {
        return index==0 ? static_cast<const RecoveryVerificationSession&>(first) : remaining[index-1];
    }
    StorageRecoveryVerificationRequest Request(uint8_t index) const {
        auto request=first;
        static_cast<RecoveryVerificationSession&>(request)=Session(index);
        return request;
    }
    bool Add(const StorageRecoveryVerificationRequest& request) {
        if (sessions>=runtime::kRecoveryCandidateReviewSessions) return false;
        if (request.damaged) return false;
        if (sessions==0) {
            first=request;
        } else {
            if (request.kind==RecoveryVerificationKind::kNote || first.kind==RecoveryVerificationKind::kNote ||
                first.user_id!=request.user_id || first.device_id!=request.device_id ||
                first.capture_id!=request.capture_id || first.manifest_sha256!=request.manifest_sha256 ||
                first.journal.role!=request.journal.role || first.journal.bytes!=request.journal.bytes ||
                first.journal.sha256!=request.journal.sha256) return false;
            for (uint8_t i=0;i<sessions;++i) {
                const auto& previous=Session(i);
                if (previous.mode==request.mode || protocol::outbox::values::SameUuid(
                    {previous.expected_session_id.data(),36},{request.expected_session_id.data(),36})) return false;
            }
            remaining[sessions-1]=request;
        }
        ++sessions;
        return true;
    }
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
    bool reconstructed = false;
    uint8_t damaged_observations = 0;
    uint8_t verified_sessions = 0;
    uint64_t server_next_sequence = 0;
    std::array<uint8_t,32> manifest_sha256{}, originals_fingerprint{};
    std::array<uint8_t,32> candidate_manifest_sha256{}, candidate_wire_sha256{};
    std::array<uint8_t,32> dispositions_sha256{}, install_plan_sha256{};
    esp_err_t install_plan_error = ESP_ERR_NOT_FOUND;
    uint8_t install_targets = 0;
    std::array<char,65> context_sha256{};
    bool complete = false;
};

// Synchronous coordinator worker. The caller supplies the last successful
// logical export obtained on this device. Route storage I/O to its owner, then
// compare cloud history and recheck the SAME admitted originals. Errors discard
// all partial evidence. A complete result is read-only evidence; missing,
// conflicting and other-session facts and any unseen candidates remain open.
// The disposition digest covers actual authenticated decisions in source order.
// An install plan digest binds the ordered primary targets and rollback pins;
// these outputs convey no write authorization.
esp_err_t RunStorageRecoveryVerification(const StorageRecoveryVerificationRequest&,
    const StorageRecoveryExportResult&, bool (*cancelled)(void*), void* context,
    int64_t deadline_us, StorageRecoveryVerificationResult*, const runtime::RecoveryCandidateStage* = nullptr,
    runtime::RecoveryInstallPlan* = nullptr, runtime::RecoveryInstallEvidence* = nullptr);

esp_err_t RunStorageRecoveryVerificationBatch(const StorageRecoveryVerificationPlan&,
    const StorageRecoveryExportResult&, bool (*cancelled)(void*), void* context,
    int64_t deadline_us, StorageRecoveryVerificationResult*, const runtime::RecoveryCandidateStage&,
    runtime::RecoveryInstallPlan* = nullptr, runtime::RecoveryInstallEvidence* = nullptr);

} // namespace wqn::services
