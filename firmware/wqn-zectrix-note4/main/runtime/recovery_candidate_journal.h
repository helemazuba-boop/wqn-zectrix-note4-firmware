#pragma once

#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_candidate_metadata.h"
#include "runtime/recovery_native_state.h"

namespace wqn::runtime {

struct RecoveryCandidateAckDeleter {
    void operator()(const RecoveryJournalRecord** records) const;
};

struct RecoveryCandidateJournalReview {
    // Sorted references into the same immutable admitted journal. Ownership of
    // the original and its proof must span the complete receipt verification.
    std::unique_ptr<const RecoveryJournalRecord*[],RecoveryCandidateAckDeleter> proposed;
    uint16_t acknowledgements = 0, total_acknowledgements = 0;
    // With a retained pre-replay session, the single actual staged checkpoint
    // is compared too. This status is independent of ACK receipt verification.
    esp_err_t checkpoint_error = ESP_ERR_NOT_FOUND;
    esp_err_t metadata_error = ESP_ERR_NOT_FOUND;
    RecoveryCandidateFile journal_file, checkpoint_file;
    bool Contains(const char* request_id, RecoveryJournalDomain) const;
};

// Read the actual staged spool. Bind its journal to the exact admitted source
// and allow only unique, ID-only ACKs of pending facts. Review one admitted
// session and its designated checkpoint while projecting the entire journal.
// A multi-session caller must prove that all suffix ACKs are accounted for.
// Success still requires authenticated receipts and separate installation consent.
esp_err_t ReviewRecoveryCandidateJournalOnOwner(const RecoveryCandidateStage&,
    const RecoveryNativeState&, const RecoveryNativeStateProof&, const RecoveryCandidateBudget&,
    RecoveryCandidateJournalReview*, RecoveryCandidateReviewSlot = {});

} // namespace wqn::runtime
