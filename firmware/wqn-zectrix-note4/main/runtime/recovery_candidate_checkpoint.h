#pragma once

#include "runtime/recovery_native_state.h"

namespace wqn::runtime {

struct RecoveryCandidateCheckpointProof {
    uint64_t next_sequence = 0;
    uint32_t position = 0;
    bool relocated = false;
};

// Recompute the native checkpoint from the exact original and ordered ACK
// projection. Compare the complete staged file, and require the resulting
// continuation to equal the admitted original replay. For local Word, replay
// the pinned descriptor segment and derive its bounded storage window.
esp_err_t ReviewRecoveryCandidateCheckpoint(const RecoveryNativeState&,const RecoveryJournalAckProjection&,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget&,RecoveryCandidateCheckpointProof*);

// WQC2 admission already replayed the complete final native journal.
esp_err_t ReviewReconstructedRecoveryCheckpoint(const RecoveryNativeState&,const uint8_t*,size_t,
    const RecoveryJournalReplayBudget&,RecoveryCandidateCheckpointProof*);

} // namespace wqn::runtime
