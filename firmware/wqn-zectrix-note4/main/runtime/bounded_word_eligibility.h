#pragma once
#include "runtime/bounded_session_owner.h"
#include "word_study_store.h"

namespace wqn {
// Immutable WQEL round material, not the latest reusable welig cache. Allocate
// in checked PSRAM, never on the storage owner's stack. No owning strings.
struct BoundedWordEligibility {
    uint32_t deck_scope_generation=0;
    uint64_t progress_revision=0;
    storage_codec::Text<36> round_id,scope_deck_id;
    storage_codec::Text<64> actor_binding,item_ids_sha256;
    storage_codec::Text<10000> mastered_bitmap;
    storage_codec::Vector<StoredWordPackSnapshot,32> snapshot;
};
using BoundedWordEligibilityOwner=BoundedSessionOwner<BoundedWordEligibility>;
static_assert(sizeof(BoundedWordEligibility)<16U*1024U);
// Real 16-byte LE WQEL/version1/reserved0 header and complete native payload.
// Caller supplies discardable fixed scratch. No C++ allocation; unknown/future/
// reserved/CRC-valid unrepresentable or unsupported material is INVALID_STATE,
// never permission to use an old backup. Length/CRC errors remain distinct.
// No generation filter, current-cache substitution, source selection or writes.
// Format/shape alone proves neither historical actor nor bitmap/item-set/pins.
esp_err_t DecodeBoundedWordEligibilityBytes(const uint8_t*,size_t,BoundedWordEligibility*);
size_t RetainedWordEligibilityMaxBytes();
} // namespace wqn
