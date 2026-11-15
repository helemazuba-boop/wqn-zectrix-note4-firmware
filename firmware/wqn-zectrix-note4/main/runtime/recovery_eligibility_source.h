#pragma once
#include "runtime/bounded_word_eligibility.h"
#include "runtime/recovery_session_source.h"

namespace wqn::runtime {
struct RecoveryEligibilitySourceRequest {
    std::array<char,37> round_id{};
    bool backup=false;
    uint32_t expected_bytes=0;
    std::array<uint8_t,32> expected_sha256{};
};
// Sole-owner recovery/current-schema/mounted/no active leases transaction.
// Only we<first24UUIDhex>.v1/.bak; FULL original-case round UUID must agree.
// Never welig (latest reusable cache) or .tmp. Whole bytes/size/SHA and native
// canonical shape checked. Backup independently needs proven primary absence
// or CRC/length damage; unknown format/semantics/identity, I/O/close/OOM/cap or
// caller-pin mismatch cannot authorize it. Shared cross-entry reentry guard.
// Request/budget copied, previous owner/proof preserved on recursive call;
// ordinary failure preserves owner and originals. Require ESP_OK AND decoded.
// This does not prove actor/origin, item-set digest, bitmap eligibility, current
// generation, history/READY pins or descriptor/seed/round binding. Those and
// post-network recheck remain required before full repair admission.
esp_err_t ReadRecoveryWordEligibilityOnOwner(const RecoveryEligibilitySourceRequest&,
    const RecoverySessionSourceBudget&,BoundedWordEligibilityOwner*,RecoverySessionSourceProof*);
} // namespace wqn::runtime
