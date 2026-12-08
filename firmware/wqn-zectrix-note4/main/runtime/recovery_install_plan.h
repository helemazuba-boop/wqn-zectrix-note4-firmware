#pragma once

#include <array>
#include <cstdint>

#include "runtime/recovery_candidate.h"
#include "runtime/recovery_candidate_scope.h"
#include "runtime/storage_evidence.h"

namespace wqn::runtime {

constexpr size_t kRecoveryInstallTargets = kRecoveryCandidateReviewSessions + 1;
constexpr size_t kRecoveryInstallPlanBytes = 1280;
inline constexpr char kRecoveryInstallPlanTag[] = "WQN-R08-INSTALL-PLAN-1";
inline constexpr char kRecoveryReconstructedInstallPlanTag[] = "WQN-R08-INSTALL-PLAN-2";
static_assert(sizeof(kRecoveryInstallPlanTag)==sizeof(kRecoveryReconstructedInstallPlanTag));

// Produced only after evidence verification. The digest covers the exact
// canonical bytes, including target identity and both byte pins.
struct RecoveryInstallPlan {
    std::array<uint8_t,kRecoveryInstallPlanBytes> wire{};
    std::array<uint8_t,32> sha256{};
    uint16_t bytes = 0;
};

struct RecoveryInstallTarget {
    const char* path = nullptr;
    StorageEvidenceFilePin original;
    uint32_t candidate_bytes = 0;
    std::array<uint8_t,32> candidate_sha256{};
};

struct RecoveryInstallPlanView {
    RecoveryCandidateDomain domain = RecoveryCandidateDomain::kWord;
    StorageEvidenceIdentity source;
    std::array<uint8_t,32> source_manifest_sha256{}, source_transcript_sha256{};
    std::array<uint8_t,32> candidate_manifest_sha256{}, candidate_wire_sha256{};
    std::array<uint8_t,32> dispositions_sha256{};
    uint32_t candidate_wire_bytes = 0;
    uint8_t count = 0;
    bool reconstructed = false;
    std::array<RecoveryInstallTarget,kRecoveryInstallTargets> targets;
};

// Validates the complete canonical plan, its digest and the native path
// allowlist. A decoded plan is material identity, not consent.
esp_err_t DecodeRecoveryInstallPlan(const RecoveryInstallPlan&, RecoveryInstallPlanView*);

} // namespace wqn::runtime
