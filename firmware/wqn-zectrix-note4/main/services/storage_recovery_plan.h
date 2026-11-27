#pragma once

#include "services/storage_recovery_verification.h"

namespace wqn::services {

struct StorageRecoveryPlanSessionSummary {
    RecoveryVerificationKind kind = RecoveryVerificationKind::kServerWord;
    uint8_t mode = 0;
    std::array<char,37> session_id{};
};
struct StorageRecoveryPlanSummary : StorageRecoveryPlanSessionSummary {
    runtime::RecoveryJournalCopyRole journal_role = runtime::RecoveryJournalCopyRole::kPrimary;
    bool review_candidate_journal = false;
    bool reconstructed = false;
    uint8_t damaged_observations = 0;
    uint8_t sessions = 1;
    std::array<StorageRecoveryPlanSessionSummary,runtime::kRecoveryCandidateReviewSessions-1> remaining{};
    const StorageRecoveryPlanSessionSummary& Session(uint8_t index) const {
        return index==0 ? static_cast<const StorageRecoveryPlanSessionSummary&>(*this) : remaining[index-1];
    }
};

// Use the same StorageService task that reserved USB for logical export.
// The challenge binds one bounded plan to that export. Admission here only
// checks framing and pins. The confirmed verification must read originals.
esp_err_t ReceiveStorageRecoveryPlanOnOwner(const StorageRecoveryExportResult&,
    bool (*cancelled)(void*), void* context, int64_t deadline, StorageRecoveryVerificationPlan*);

} // namespace wqn::services
