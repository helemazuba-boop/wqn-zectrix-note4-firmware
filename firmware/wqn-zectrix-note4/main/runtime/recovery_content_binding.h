#pragma once
#include "runtime/recovery_journal.h"
#include "runtime/recovery_pack_source.h"

namespace wqn::runtime {
struct RecoveryBoundPack {
    RecoveryPackSourceRequest requested_content;
    uint64_t session_pack_revision=0; // Original session claim, NOT independently attested.
    RecoveryPackSourceProof source;
    uint32_t entry_count=0;
};
struct RecoveryContentBindingProof {
    esp_err_t error=ESP_FAIL;
    bool content_complete=false;
    size_t pack_count=0,candidates=0,source_observations=0,matching=0,other_sessions=0;
    size_t failed_pack=0,failed_reference=0;
    // Only owned fixed-width observations; allocate the enclosing state/proof
    // in checked PSRAM. Do not put this array on the storage owner's stack.
    std::array<RecoveryBoundPack,protocol::word_study_v1::kMaxDecks> packs{};
};
// Canonical ORIGINAL source and complete journal, material policy already
// validated by the joint native-state assembler. Within one StorageService
// owner transaction, read every ORIGINAL pinned content pack, one at a time.
// All candidate IDs and every same-session original observation, including
// covered older facts and history displaced from current partitions, require
// exactly one exact-byte member. Candidate scope must match that actual pack.
// Exact pending duplicates were already compared byte-for-byte by Feed and
// may share one retained observation; the source hash covers every raw record.
// Never reconstruct an original journal from this logical membership index.
// UUID aliases and referenced IDs duplicated across packs are held. Other
// sessions are explicitly counted and still need their own material/receipts.
// One checked <=16948-byte counter workspace plus ONE bounded pack index;
// no journal/session clone, standard C++ allocation, writes or network calls.
// Copies cooperative budget; recursion leaves active proof unchanged. This
// proves content membership, not canonical traversal/descriptor/eligibility,
// historical registry pack_revision, actor/receipts or repair authority.
// Always require ESP_OK AND content_complete. Recheck after networking.
esp_err_t BindRecoveryWordContentOnOwner(const BoundedWordSession&,const RecoveryJournal&,
    const RecoverySessionSourceBudget&,RecoveryContentBindingProof*);
esp_err_t BindRecoveryNoteContentOnOwner(const BoundedNoteSession&,const RecoveryJournal&,
    const RecoverySessionSourceBudget&,RecoveryContentBindingProof*);
} // namespace wqn::runtime
