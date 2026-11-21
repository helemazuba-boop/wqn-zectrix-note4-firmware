#pragma once

#include "runtime/recovery_native_state.h"

namespace wqn::runtime {

// Recompute the native checkpoint from the exact original and ordered ACK
// projection. Compare the complete staged file, and require the resulting
// continuation to equal the admitted original replay. For local Word, replay
// both the persisted window and the independently pinned descriptor segment.
esp_err_t ReviewRecoveryCandidateCheckpoint(const RecoveryNativeState&,const RecoveryJournalAckProjection&,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget&);

} // namespace wqn::runtime
