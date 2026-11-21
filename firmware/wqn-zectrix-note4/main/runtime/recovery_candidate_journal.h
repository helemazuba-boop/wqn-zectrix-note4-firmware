#pragma once

#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_native_state.h"

namespace wqn::runtime {

struct RecoveryCandidateAckDeleter {
    void operator()(const RecoveryJournalRecord** records) const;
};

struct RecoveryCandidateJournalReview {
    // Sorted references into the same immutable admitted journal. Ownership of
    // the original and its proof must span the complete receipt verification.
    std::unique_ptr<const RecoveryJournalRecord*[],RecoveryCandidateAckDeleter> proposed;
    uint16_t acknowledgements = 0;
    bool Contains(const char* request_id, RecoveryJournalDomain) const;
};

// Read the actual staged spool. Bind its journal to the exact admitted source
// and allow only unique, ID-only ACKs of pending facts for the selected
// session. A successful review still requires authenticated receipts and
// independent checkpoint/manifest review; it provides no install authority.
esp_err_t ReviewRecoveryCandidateJournalOnOwner(const RecoveryCandidateStage&,
    const RecoveryNativeState&, const RecoveryNativeStateProof&, const RecoveryCandidateBudget&,
    RecoveryCandidateJournalReview*);

} // namespace wqn::runtime
