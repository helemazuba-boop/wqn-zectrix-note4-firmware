#pragma once
#include "runtime/recovery_journal_source.h"
#include "runtime/recovery_word_context.h"
#include "runtime/recovery_material_policy.h"
#include "runtime/recovery_content_binding.h"

namespace wqn::runtime {
struct RecoveryNativeStateRequest {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    RecoverySessionSourceRequest session;
    RecoveryJournalSourceRequest journal;
};
// Fixed context allocated in checked PSRAM, never on the owner task's stack.
// Models and original journal observations are owned; no borrowed input views.
struct RecoveryNativeState {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    RecoverySessionSourceProof session_source;
    RecoveryJournalSourceProof journal_source;
    StorageRecoveryDomainContext context, rechecked_context;
    RecoveryWordContext word_context, rechecked_word_context;
    RecoveryJournal journal;
    BoundedWordSessionOwner word;
    BoundedNoteSessionOwner note;
    RecoveryJournalReplayProof replay;
    RecoveryMaterialPolicyProof material_policy;
    RecoveryContentBindingProof content_binding;
};
struct RecoveryNativeStateDeleter { void operator()(RecoveryNativeState*) const; };
using RecoveryNativeStateOwner=std::unique_ptr<RecoveryNativeState,RecoveryNativeStateDeleter>;
struct RecoveryNativeStateProof {
    esp_err_t error=ESP_FAIL;
    bool native_state_complete=false, contexts_rechecked=false, content_source_complete=false;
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
} // namespace wqn::runtime
