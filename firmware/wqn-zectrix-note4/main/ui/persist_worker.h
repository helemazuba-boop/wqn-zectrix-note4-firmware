#pragma once

#include <cstdint>

#include "esp_err.h"
#include "storage.h"

#include "note_store.h"
#include "problem_store.h"
#include "word_study_store.h"
#include "word_pack.h"

// [persist-worker] Dedicated local-write worker. Word/note observation commits
// and the problem verdict commit run here; settings saves follow (c4). It moves
// durable local writes OFF the UI task and OFF the cloud interactive lane.
//
// Ratified contract (do not weaken without re-review):
//  - The worker ONLY: pops an owned command, runs its storage transaction,
//    publishes a typed terminal result. It NEVER touches AppState or calls any
//    Apply*/reducer -- the UI task does that after consuming the result, so it
//    can also return the right UiUpdate/RefreshSchedule.
//  - Result delivery is an INDEPENDENT per-kind ACK mailbox (NOT the S3 cloud
//    result slot -> no double-writer race; NOT a plain queue -> a UI stall can
//    never lose a terminal result, and the worker never blocks publishing).
//  - SleepLease and per-kind busy have DIFFERENT lifetimes: the lease is held
//    from reservation until the storage write actually ends (released
//    worker-side); the busy stays set until the UI acks. Never cleared together.
//  - foreground storage only bounds the QUEUE wait; once a transaction starts
//    it degrades to portMAX_DELAY. This guarantees the UI/buttons/display keep
//    working, NOT that the worker can never stall or that a lease/next card
//    always frees within a fixed budget.
//
// Submit is TWO PHASE so a failed reservation never costs the caller its staged
// effect (the effect is pulled from UI state, which mutates it):
//   PersistTicket t = TryReservePersist(kind);   // busy + slot + lease, or invalid
//   if (!t.valid()) return;                       // UI state untouched; retry later
//   if (!Take...Effect(&state, ..., &payload)) {  // only now mutate UI state
//       CancelPersistReservation(t);              // nothing to commit
//       return;
//   }
//   EnqueueReserved...(t, std::move(payload));    // cannot fail after reserve
// Word batching additionally has an explicit UI-owned RAM acceptance stage.
// Its separate buffer lease and capacity include the in-flight prefix; this
// worker ACK proves durability only and never reinstalls an older RAM cursor.

namespace device_ui_internal {

enum class PersistKind : uint8_t {
    kWordObservation = 0,
    kNoteObservation,
    kProblemVerdict,
    kSettingsAutoSync,
    kSettingsImageRender,
    kSettingsVolume,
    kSettingsDefaultDeck,
    kSettingsAiFollow,
    kSettingsNightSleep,
    kSettingsAgentDetail,
    // [word-scope-reset] Word-page scope switch that does not change the
    // default deck. One foreground transaction: commit the new scope
    // generation, then the four session clears and the walk cursor.
    kWordSessionReset,
    // [persist-worker] Pause/resume cursor overlay for an existing session.
    // Same kWord domain as observation commits so a newer durable cursor can
    // never be overwritten by a stale pause snapshot.
    kWordSessionCursor,
    // Read-only, immutable pack speculation. Reuses the worker and ACK mailbox;
    // no word mutation domain and no additional task/storage owner.
    kWordCardPrefetch,
    kCount,
};

// [worker-domain-gate] Coarser gate over PersistKind. Two kinds in the same
// domain mutate the SAME durable session snapshot, so letting them overlap
// re-opens the lost-update window the persist worker exists to close: the
// per-kind busy flag alone allows kWordObservation and a future word session
// reset to run concurrently, and whichever writes second silently rolls the
// other back. Settings collapses to one domain on purpose -- the settings UI
// only ever arms one dialog at a time, so the domain gate is a no-op there and
// costs nothing.
enum class PersistDomain : uint8_t {
    kWord = 0,
    kNote,
    kProblem,
    kSettings,
    kCount,
};

// Which domain a kind belongs to. Public so the UI layer can ask "is this domain
// busy" without learning the kind list. kCount is rejected by ValidKind before
// this is reached.
PersistDomain DomainForKind(PersistKind kind);

// True while any kind in this domain is in flight. The per-kind flag is the
// narrow question; this is the one the UI's gates should ask.
bool IsPersistDomainBusy(PersistDomain domain);

// Handle to a reserved pool slot that already holds the per-kind busy gate and
// a storage SleepLease. Invalid when reservation failed.
struct PersistTicket {
    uint8_t slot_index = 0xFF;
    uint32_t operation_id = 0;
    PersistKind kind = PersistKind::kCount;
    bool valid() const { return slot_index != 0xFF; }
};

// Terminal result pulled from the mailbox. generation + operation_id let the
// ACK prove it matches the exact result just applied, so a stale/duplicate ACK
// can never free a slot that a later command reused.
struct PersistResultReceipt {
    esp_err_t result = ESP_FAIL;
    uint32_t operation_id = 0;
    uint32_t generation = 0;
};

// Starts the worker task + its fixed command pool. Idempotent.
esp_err_t StartPersistWorker();

// --- Submit side (UI task), two phase (see the file header). ---
// Phase 1: reserve busy + a pool slot + a storage SleepLease. Returns an
// invalid ticket if the kind is busy / the pool is full / the lease is
// unavailable -- the caller has NOT touched its UI state yet, so it just
// retries next pump.
PersistTicket TryReservePersist(PersistKind kind);
// Release a reservation whose effect turned out empty (frees lease + slot +
// busy). Safe no-op on an invalid ticket.
void CancelPersistReservation(const PersistTicket& ticket);
// Phase 2: move the payload into the reserved slot and enqueue. Must be paired
// with a valid ticket of the matching kind; cannot fail after a reservation.
void EnqueueReservedWordObservations(
    const PersistTicket& ticket,
    std::vector<wqn::DurableWordObservation> observations,
    wqn::PersistedWordSession advanced_session);
void EnqueueReservedWordCardPrefetch(const PersistTicket& ticket,
    const wqn::WordPackIndexEntry& index);
// [persist-worker] Typed pause/resume overlay. Takes the exact session as of
// the reservation, then installs paused/resumable/home only after its ACK.
void EnqueueReservedWordSessionCursor(
    const PersistTicket& ticket,
    wqn::PersistedWordSession session);
void EnqueueReservedNoteObservation(
    const PersistTicket& ticket,
    wqn::DurableNoteObservation observation,
    wqn::PersistedNoteSession advanced_session);
void EnqueueReservedProblemVerdict(
    const PersistTicket& ticket,
    wqn::DurableProblemObservation observation);

// --- Settings saves (c4). Unlike the observation kinds, the payload is a
//     plain value known at Confirm time -- nothing is pulled from UI state, so
//     a failed submit loses nothing (the caller keeps its value and the user
//     retries). One-shot: reserve + fill + enqueue. Returns the operation id,
//     or 0 when the kind is busy / the pool is full / the lease is
//     unavailable. The per-kind busy doubles as the duplicate-Confirm guard.
uint32_t SubmitAutoSyncIntervalSave(uint32_t minutes);
uint32_t SubmitImageRenderModeSave(wqn::ImageRenderMode mode);
uint32_t SubmitVolumeSave(int percent);
uint32_t SubmitNightSleepSave(wqn::NightSleepSettings settings);
uint32_t SubmitAiFollowSave(bool follow);
uint32_t SubmitAgentDetailLevelSave(uint8_t level);
// Default-deck switch (c5): runs the recoverable marker protocol
// (ChangeDefaultWordDeckForeground) on the worker. deck_id empty = all decks.
// The UI installs the new deck ONLY after the durable ACK.
uint32_t SubmitDefaultDeckChange(const std::string& deck_id);
// [word-scope-reset] Scope switch without a deck change. The durable half runs
// on the worker; the UI arms the scope and installs it only on the durable ACK,
// so the scope switch never blocks the UI task on storage.
uint32_t SubmitWordSessionReset(const std::string& deck_id);

// --- Consumer side (UI task). ---
// True when an unapplied terminal result is waiting for `kind`; copies it out.
bool TakePersistResultToApply(PersistKind kind, PersistResultReceipt* out);
// Copies the owned read result without consuming it. The slot retains it until
// the fully fenced ACK, so repeat reads and a delayed UI cannot lose the card.
bool TakeWordCardPrefetchResult(PersistResultReceipt* out, wqn::WqnWordEntry* entry);
// Validates generation + operation_id + slot ownership; only a fully matching
// ACK frees the slot and clears busy. Stale/duplicate ACKs are logged and
// ignored (returns false), never mutating state.
bool AckPersistResult(PersistKind kind, uint32_t generation, uint32_t operation_id);
// True while a command for `kind` is accepted-but-not-yet-acked (submit gate +
// duplicate-Confirm guard for settings).
bool IsPersistKindBusy(PersistKind kind);
// True while ANY kind is in flight. The periodic UI state reload and the
// synchronous scope-reset paths gate on this so they never queue a UI-thread
// storage read/clear behind an in-flight persist transaction.
bool IsAnyPersistBusy();

}  // namespace device_ui_internal
