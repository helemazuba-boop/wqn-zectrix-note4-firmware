#pragma once

#include "runtime/recovery_candidate_checkpoint.h"
#include "runtime/recovery_candidate.h"
#include "runtime/recovery_candidate_scope.h"

namespace wqn::runtime {

// Metadata is supplied by the offline producer. Compare its claims to the
// independently read spool and admitted originals before publishing evidence.
struct RecoveryCandidateMetadata {
    static constexpr size_t kManifestBytes = 16U * 1024U;
    static constexpr size_t ProofBytes(size_t pending) {
        // A generated request ID has up to 64 ASCII characters, plus quotes
        // and separator. Keep separate space for the fixed diagnostic fields.
        return kManifestBytes + 68U * pending;
    }

    esp_err_t ReadManifest(std::string_view, RecoveryJournalDomain, RecoveryCandidateReviewSlot);
    esp_err_t ReadProof(std::string_view, const RecoveryNativeState&, std::string_view session,
        const RecoveryCandidateBudget&);
    bool MatchesFile(const RecoveryCandidateFile&) const;
    bool MatchesJournal(const std::array<uint8_t,32>& ordered_ids, size_t selected, size_t total) const;
    bool MatchesCheckpoint(const RecoveryNativeState&, const RecoveryCandidateCheckpointProof&) const;

private:
    std::array<RecoveryCandidateFile,2+kRecoveryCandidateReviewSessions> files_{};
    RecoveryCandidateReviewSlot slot_{};
    std::array<uint8_t,32> ordered_ids_{};
    uint64_t next_sequence_ = 0, position_ = 0;
    size_t proposals_ = 0, matching_ = 0;
    bool with_nvs_ = false, descriptor_bound_ = false, eligibility_bound_ = false;
};

} // namespace wqn::runtime
