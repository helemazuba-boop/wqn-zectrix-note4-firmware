#pragma once
#include <bitset>
#include "runtime/recovery_journal.h"

namespace wqn::runtime {
enum class RecoveryMaterialFailure : uint8_t {
    kNone, kArgument, kBudget, kSession, kObservation, kIdentityAlias,
    kModeMismatch, kConflictingRequest, kConflictingSequence, kWindow, kCheckpoint, kMemory,
};
struct RecoveryMaterialPolicyProof {
    esp_err_t error=ESP_FAIL;
    RecoveryMaterialFailure failure=RecoveryMaterialFailure::kNone;
    bool session_policy_complete=false, observation_policy_complete=false;
    size_t observations=0, matching=0, other_sessions=0, covered_older=0;
    size_t identical_duplicates=0, partition_observations=0, failed_observation=0;
    // Later byte-identical occurrences, indexed in source observation order.
    // Valid only after observation_policy_complete. No raw record is removed.
    std::bitset<kRecoveryJournalMaxRecords> duplicate_observations;
};
// Canonical original source model + complete native journal, immutable for the
// whole call. No I/O or standard C++ allocation; one bounded checked PSRAM index
// (<=256 KiB) detects conflicting request IDs and session/sequence identities
// across ALL retained source observations, even those no longer in the three
// native partitions. Identical native observations may recur.
// Validates all retained observation shapes; matching source facts additionally
// require exact mode/SID bytes and a representable checkpoint. Older matching
// facts may have left the retained candidate window. Nonmatching sessions are
// counted explicitly and still need their own source/receipt disposition.
// Uses the receipt wire's exact UUID/request/timestamp rules, safe JSON counter
// limits, no UUID/time rewriting. Preserves native codecs' wider retained data
// policy: unsupported material stays held instead of being normalized/dropped.
// Word default scope, actual packs/descriptor/eligibility, authenticated actor,
// receipts, replay coverage and repair authority remain separate checks.
// Always require ESP_OK AND both completion flags. Copies cooperative budget,
// checks it every <=64 inner iterations; recursive calls leave active proof.
esp_err_t ValidateRecoveryWordMaterial(const BoundedWordSession&,const RecoveryJournal&,
    const RecoveryJournalReplayBudget&,RecoveryMaterialPolicyProof*);
// Only for a descriptor-bound complete local segment: even checkpoint-covered
// matching observations must name a member and checkpoint inside that segment.
esp_err_t ValidateRecoveryLocalWordMaterial(const BoundedWordSession&,const RecoveryJournal&,
    const RecoveryJournalReplayBudget&,RecoveryMaterialPolicyProof*);
esp_err_t ValidateRecoveryNoteMaterial(const BoundedNoteSession&,const RecoveryJournal&,
    const RecoveryJournalReplayBudget&,RecoveryMaterialPolicyProof*);
// Validate the ORIGINAL retained Word model before a descriptor can expand its
// candidate window. Same strict session rules and cooperative budget; no
// journal, allocation or model mutation. Does not validate observations.
esp_err_t ValidateRecoveryWordSessionPolicy(const BoundedWordSession&,const RecoveryJournalReplayBudget&);
} // namespace wqn::runtime
