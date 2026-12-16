#pragma once
#include "runtime/recovery_content_binding.h"
#include "runtime/bounded_word_descriptor.h"
#include "runtime/bounded_word_eligibility.h"

namespace wqn::runtime {
struct RecoveryWordTraversalOptions {
    bool has_eligibility_pin=false,eligibility_backup=false;
    uint32_t eligibility_bytes=0;
    std::array<uint8_t,32> eligibility_sha256{};
};
struct RecoveryWordTraversalProof {
    esp_err_t error=ESP_FAIL;
    bool traversal_complete=false,eligibility_bound=false;
    uint32_t universe_items=0,eligibility_items=0,selected_items=0,eligible_selected=0;
    uint32_t segment_start=0,segment_items=0;
    size_t pack_count=0,failed_pack=0,failed_item=0,workspace_bytes=0;
    std::array<uint8_t,32> item_set_sha256{};
    std::array<RecoveryBoundPack,32> packs{};
};
// Already decoded native descriptor, complete actual membership proof and (for
// mode5) immutable WQEL. Models remain immutable in the sole-owner transaction.
// Rereads all actual pins; only one pack index at a time plus one checked
// <=10000-entry PSRAM workspace. Global UUID aliases/duplicates include words
// outside the segment and selected scope. Bitmap SHA follows original UUID
// byte order across its full scope, then selects the descriptor scope; global
// cache -> single-deck reuse is supported. Exact original pins, generation,
// progress, seed/round and current pairing SHA must agree. Sequential comparison
// and seeded FNV shuffle mirror the native producer; start_index is added once.
// Deck rank is the descriptor's declared order: consistency is conditional on
// independently establishing historical scope/order/READY pins and origin.
// This is NOT historical actor proof or complete repair admission. Requires
// ESP_OK AND traversal_complete; no writes, networking or second journal clone.
// Copies small budget/pairing inputs. Reentry preserves active proof; failures
// publish no completion. Cooperative budget around bounded sort/SDK/VFS work.
esp_err_t BindRecoveryWordTraversalOnOwner(const BoundedWordDescriptor&,
    const BoundedWordEligibility*,const std::array<uint8_t,32>& current_pairing,
    const RecoveryContentBindingProof&,const RecoverySessionSourceBudget&,RecoveryWordTraversalProof*);
} // namespace wqn::runtime
