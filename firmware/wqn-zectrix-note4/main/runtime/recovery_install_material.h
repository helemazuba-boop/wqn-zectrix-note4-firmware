#pragma once

#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_install_plan.h"
#include "runtime/recovery_install_evidence.h"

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

} // namespace wqn::runtime
