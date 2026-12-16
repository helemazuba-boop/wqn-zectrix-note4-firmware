#pragma once

#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_install_plan.h"
#include "runtime/recovery_install_evidence.h"
#include "runtime/storage_repair_intent.h"

namespace wqn::runtime {

// An explicit local preservation confirmation is required. The caller owns
// the storage transaction and rechecks the complete verified logical export
// first. Creates one isolated, WQC-and-originals bundle and verifies it after
// publication. Never opens a learning file for writing or records consent to
// modify it. A different retained bundle is held for inspection.
esp_err_t PreserveRecoveryInstallMaterialOnOwner(const RecoveryInstallPlan&,
    const RecoveryCandidateStage&, const RecoveryInstallEvidence&, const RecoveryCandidateBudget&);

// Uses the plan identity supplied by the caller, without transient stage state.
// Read-only and admissible while a recorded repair is pending.
esp_err_t VerifyRetainedRecoveryInstallMaterialOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget&);

// Call only after separate device-local confirmation of the exact full plan
// SHA. Rechecks originals and commissions one durable intent before any write.
esp_err_t AuthorizeRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget&);

struct RecoveryInstallSummary {
    std::array<uint8_t,32> sha256{};
    StorageRepairStatus status;
    struct Target { const char* path = nullptr; bool original_present = false; };
    std::array<Target,kRecoveryInstallTargets> targets;
};

esp_err_t PreviewRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget&,RecoveryInstallSummary*);

enum class RecoveryInstallAction : uint8_t { kPublish, kRollback, kFinish };

// Finish clears the boot hold only after the terminal bytes verify again.
esp_err_t ExecuteRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    RecoveryInstallAction,const RecoveryCandidateBudget&);

} // namespace wqn::runtime
