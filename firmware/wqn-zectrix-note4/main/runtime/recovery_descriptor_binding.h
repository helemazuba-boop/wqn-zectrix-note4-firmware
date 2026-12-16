#pragma once
#include "runtime/bounded_word_descriptor.h"
#include "runtime/recovery_material_policy.h"

namespace wqn::runtime {
struct RecoveryDescriptorBindingProof {
    esp_err_t error=ESP_FAIL;
    bool descriptor_bound=false;
    uint32_t window_first=0, window_items=0, segment_items=0, segment_position=0;
    uint32_t start_index=0, total_count=0;
};
// Bind an ORIGINAL <=96-item local source window to its full <=500-item native
// descriptor. Checks both original models, exact immutable config/pins/order,
// every window item, dense ordinals and canonical paging cursor. Expands a
// separate checked-PSRAM replay view; segment ordinals remain relative and
// start_index is preserved exactly once. Inputs remain immutable. No I/O or
// standard C++ allocation; copies budget and rejects recursive calls without
// touching active proof. Failure retains the previous output owner.
// This proves only consistency of local source claims. It does not attest
// local/registered origin, actor, total/order from real packs or shuffle round
// eligibility. The expanded replay view is NOT an installable 96-item UI
// checkpoint. Full admission and future bounded checkpoint construction remain
// required. Require ESP_OK AND descriptor_bound.
esp_err_t BindRecoveryWordDescriptor(const BoundedWordSession&,const BoundedWordDescriptor&,
    const RecoveryJournalReplayBudget&,BoundedWordSessionOwner*,RecoveryDescriptorBindingProof*);
} // namespace wqn::runtime
