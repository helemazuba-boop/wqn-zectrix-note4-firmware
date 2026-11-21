#pragma once

#include "services/storage_recovery_verification.h"

namespace wqn::services {

struct StorageRecoveryPlanSummary {
    RecoveryVerificationKind kind = RecoveryVerificationKind::kServerWord;
    uint8_t mode = 0;
    std::array<char,37> session_id{};
    runtime::RecoveryJournalCopyRole journal_role = runtime::RecoveryJournalCopyRole::kPrimary;
    bool review_candidate_journal = false;
};

// Use the same StorageService task that reserved USB for logical export.
// The challenge binds one bounded plan to that export. Admission here only
// checks framing and pins. The confirmed verification must read originals.
esp_err_t ReceiveStorageRecoveryPlanOnOwner(const StorageRecoveryExportResult&,
    bool (*cancelled)(void*), void* context, int64_t deadline, StorageRecoveryVerificationRequest*);

} // namespace wqn::services
