#pragma once
#include "runtime/bounded_word_descriptor.h"
#include "runtime/recovery_session_source.h"

namespace wqn::runtime {
struct RecoveryDescriptorPin {
    bool backup=false;
    uint32_t expected_bytes=0;
    std::array<uint8_t,32> expected_sha256{};
};
struct RecoveryDescriptorSourceRequest {
    std::array<char,37> session_id{};
    uint8_t mode=0; // Local sequential(0) or shuffle(5), never a caller path.
    RecoveryDescriptorPin pin;
};
// Same sole-owner/recovery/current-schema/mount/lease/budget/guard as native
// session source reading. Fixed wl<first24UUIDhex>.v1/.bak, original case;
// validates the FULL decoded SID, mode and whole-file size/SHA. Never .tmp.
// Backup independently requires proven primary absence or known CRC/length
// corruption, not caller-pin mismatch, unknown/future/reserved/semantics,
// I/O/close/OOM/cap or another valid SID sharing the short filename token.
// Historical descriptor generations are retained, not replaced with current
// NVS generation. Caller binds to a source/round/actor separately. Copies
// request/budget; previous owner unchanged on every failure; cross-entry
// recursion leaves active proof untouched. Require ESP_OK AND decoded flag.
esp_err_t ReadRecoveryWordDescriptorOnOwner(const RecoveryDescriptorSourceRequest&,
    const RecoverySessionSourceBudget&,BoundedWordDescriptorOwner*,RecoverySessionSourceProof*);
} // namespace wqn::runtime
