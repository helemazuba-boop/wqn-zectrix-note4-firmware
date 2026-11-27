#pragma once
#include "runtime/recovery_journal_source.h"
#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_word_context.h"
#include "runtime/recovery_material_policy.h"
#include "runtime/recovery_content_binding.h"
#include "runtime/recovery_descriptor_source.h"
#include "runtime/recovery_descriptor_binding.h"
#include "runtime/recovery_eligibility_source.h"
#include "runtime/recovery_word_traversal.h"

namespace wqn::runtime {
struct RecoveryNativeStateRequest {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    RecoverySessionSourceRequest session;
    RecoveryJournalSourceRequest journal;
    bool retain_checkpoint_source=false;
    // Content verification may use a selected damaged-frame set. In that
    // path the retained session is never replayed and the journal source
    // proof remains unset. The selection must remain owned by the caller.
    const RecoveryDamagedJournalSelection* damaged=nullptr;
    std::array<char,37> damaged_session_id{};
    const RecoveryCandidateStage* reconstructed=nullptr;
    uint16_t checkpoint_slot=0;
};
// Fixed context allocated in checked PSRAM, never on the owner task's stack.
// Models and original journal observations are owned; no borrowed input views.
struct RecoveryNativeState {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    uint8_t session_mode=0;
    RecoveryWordContextBinding word_binding;
    RecoverySessionSourceProof session_source;
    RecoveryJournalSourceProof journal_source;
    bool damaged_selection=false;
    std::array<uint8_t,32> damaged_fingerprint{};
    std::array<uint8_t,32> reconstructed_wire_sha256{};
    RecoveryCandidateFile reconstructed_journal{},reconstructed_checkpoint{};
    esp_err_t reconstructed_checkpoint_error=ESP_ERR_NOT_FOUND;
    std::bitset<kRecoveryJournalMaxRecords> reconstructed_pending, reconstructed_acked;
    StorageRecoveryDomainContext context, rechecked_context;
    RecoveryWordContext word_context, rechecked_word_context;
    RecoveryJournal journal;
    BoundedWordSessionOwner word;
    BoundedNoteSessionOwner note;
    // Exact canonical disk window before any descriptor expansion, replay or
    // pause overlay. Keep it only for a device-confirmed candidate review.
    BoundedWordSessionOwner checkpoint_word_source;
    BoundedNoteSessionOwner checkpoint_note_source;
    RecoveryJournalReplayProof replay;
    RecoveryMaterialPolicyProof material_policy;
    RecoveryContentBindingProof content_binding;
    BoundedWordDescriptorOwner descriptor;
    RecoverySessionSourceProof descriptor_source;
    RecoveryDescriptorBindingProof descriptor_binding;
    BoundedWordEligibilityOwner eligibility;
    RecoverySessionSourceProof eligibility_source;
    RecoveryWordTraversalProof word_traversal;
};
struct RecoveryNativeStateDeleter { void operator()(RecoveryNativeState*) const; };
using RecoveryNativeStateOwner=std::unique_ptr<RecoveryNativeState,RecoveryNativeStateDeleter>;
struct RecoveryNativeStateProof {
    esp_err_t error=ESP_FAIL;
    bool native_state_complete=false, contexts_rechecked=false, content_source_complete=false;
    bool local_descriptor_complete=false;
    bool word_traversal_complete=false;
    std::array<uint8_t,32> fingerprint{};
};
struct RecoverySourceRecheckProof {
    esp_err_t error=ESP_FAIL;
    bool originals_rechecked=false;
    uint16_t source_files=0, pack_rechecks=0;
    std::array<uint8_t,32> fingerprint{};
};
// Caller holds one StorageService transaction in recovery mode. Actual pinned
// session -> derived NVS binding -> pinned complete journal -> native replay ->
// authoritative Word pause overlay -> NVS recheck. Note ignores Word metadata.
// Uses checked PSRAM and no application std::string/vector allocation. Copies
// request/budget; recursive calls leave active proof untouched. Previous output
// remains owned on every failure. Requires ESP_OK AND native_state_complete.
// Fingerprint encodes selected AND primary source observations, domain/mode,
// default scope, committed generation, pending marker, pairing-token hash and
// actual Word pause context. Source/context must be revalidated after network
// work; this is neither a filesystem freeze nor a MAC. The future coordinator
// must budget owner lifetimes: two maximum journal states plus content scratch
// can exceed PSRAM. Streaming post-network recheck orchestration is pending.
// Enforces retained session/observation policy before replay. This stage does
// NOT validate actual pack contents/pins, descriptor/eligibility,
// default-deck-to-session semantics, authenticated server actors/receipts or
// full domain admission. Native success does not grant repair/installation authority.
esp_err_t ReadRecoveryNativeStateOnOwner(const RecoveryNativeStateRequest&,
    const RecoverySessionSourceBudget&,RecoveryNativeStateOwner*,RecoveryNativeStateProof*);
// Stronger prerequisite: actual ORIGINAL-source pack members and ALL matching
// retained facts are bound before native replay; NVS is checked again after
// content work. Same guard/ownership/preservation as the native-only entry.
// Fingerprint additionally covers actual selected content names/bytes/digests,
// member counts and original session-declared pins. Require ESP_OK AND all
// three completion flags. Holds at most one pack index at a time. Neither
// entry proves historical registry pack_revision, descriptor/round eligibility,
// authenticated actor/receipts or full repair admission/installation authority.
esp_err_t ReadRecoveryContentStateOnOwner(const RecoveryNativeStateRequest&,
    const RecoverySessionSourceBudget&,RecoveryNativeStateOwner*,RecoveryNativeStateProof*);
// Local-claim prerequisite, Word modes 0/5 only. Derives the FULL descriptor SID
// from the actual pinned source, binds its original window/config to the
// pinned descriptor, expands an internal full-segment replay view, then checks
// ALL retained facts, actual pack members, native replay and NVS again. The
// fingerprint also covers descriptor primary/selected observations and window
// mapping. All four flags are required. This entry is not an origin selector
// or complete admission: canonical content order/total, immutable shuffle
// eligibility/round, independent actor/origin/READY pins/receipts, post-network
// recheck, UI-sized checkpoint construction and repair authority remain due.
esp_err_t ReadRecoveryLocalWordStateOnOwner(const RecoveryNativeStateRequest&,const RecoveryDescriptorPin&,
    const RecoverySessionSourceBudget&,RecoveryNativeStateOwner*,RecoveryNativeStateProof*);
// Stronger local consistency: full pinned universe/global duplicates, immutable
// shuffle bitmap and original native traversal/segment/total before replay and
// NVS recheck. Mode5 requires a pinned immutable eligibility source, whose full
// round UUID is derived from the ORIGINAL descriptor seed. Mode0 rejects that
// extra pin. All five flags are required. Fingerprint includes complete actual
// traversal sources and primary/selected eligibility observations. Historical
// scope/order/origin/actor/READY proof, post-network recheck, final96 checkpoint,
// controlled repair/publication/rollback and HIL remain independent requirements.
esp_err_t ReadRecoveryWordTraversalStateOnOwner(const RecoveryNativeStateRequest&,const RecoveryDescriptorPin&,
    const RecoveryWordTraversalOptions&,const RecoverySessionSourceBudget&,RecoveryNativeStateOwner*,RecoveryNativeStateProof*);

// Recheck the complete material admitted by an earlier content/traversal
// read, including an originally absent primary or a fully read damaged one
// with an eligible backup. The coordinator owns the immutable state/proof and
// must pin them to the same online round. One owner transaction, hash-only
// streaming, no new journal/pack index, writes or promotion. No additional
// authority for material that was absent from the original admission, cloud
// outcomes, or installation. Return ESP_OK AND originals_rechecked.
esp_err_t RecheckRecoverySourcesOnOwner(const RecoveryNativeState&,const RecoveryNativeStateProof&,
    const RecoverySessionSourceBudget&,RecoverySourceRecheckProof*);
} // namespace wqn::runtime
