#pragma once

#include <cstddef>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "device_protocol/word_study.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "outbox_suspend_reason.h"
#include "runtime/session_codec_storage.h"

namespace wqn {

// Upload selection is read-only and may span a full protocol batch. Journal
// appends/ACK writes remain small, independently bounded storage operations.
inline constexpr size_t kWordOutboxReadExclusionCapacity = 64;
inline constexpr size_t kWordOutboxJournalBatchCapacity = 10;

// Allocation-free, strict retained cursor decoding for recovery verification.
// Uses the production cursor layout/version/CRC; does no I/O or migration.
struct RetainedWordCursor {
    std::array<char, 37> session_id{};
    bool paused = false;
};
bool IsRetainedWordSessionId(const std::array<char, 37>& session_id);
esp_err_t DecodeRetainedWordCursor(const uint8_t* bytes, size_t size, RetainedWordCursor* cursor);

enum class WordPresentationPhase : uint8_t {
    kFront = 0,
    kBack = 1,
};

template <typename T>
struct WordStorePsramAllocator {
    using value_type = T;
    WordStorePsramAllocator() noexcept = default;
    template <typename U>
    WordStorePsramAllocator(const WordStorePsramAllocator<U>&) noexcept {}
    T* allocate(std::size_t count)
    {
        if (count == 0) {
            return nullptr;
        }
        void* memory = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_SPIRAM);
        if (memory == nullptr) abort();
        return static_cast<T*>(memory);
    }
    void deallocate(T* memory, std::size_t) noexcept { heap_caps_free(memory); }
};

template <typename A, typename B>
bool operator==(const WordStorePsramAllocator<A>&, const WordStorePsramAllocator<B>&) noexcept
{
    return true;
}

template <typename A, typename B>
bool operator!=(const WordStorePsramAllocator<A>&, const WordStorePsramAllocator<B>&) noexcept
{
    return false;
}

struct StoredWordDeckId {
    char value[37] = {};
};

struct StoredWordPackSnapshot {
    char deck_id[37] = {};
    uint64_t content_revision = 0;
    uint64_t pack_revision = 0;
    char sha256[65] = {};
};

struct StoredWordSessionItem {
    char item_id[37] = {};
    char deck_id[37] = {};
    uint64_t ordinal = 0;
};

struct StoredWordSessionData {
    std::string session_id;
    protocol::word_study_v1::Mode mode =
        protocol::word_study_v1::Mode::kSequential;
    protocol::word_study_v1::Purpose purpose =
        protocol::word_study_v1::Purpose::kStudy;
    protocol::word_study_v1::Ordering ordering =
        protocol::word_study_v1::Ordering::kSequential;
    std::string seed;
    bool include_mastered = false;
    int optional_count = 500;
    uint64_t next_sequence = 0;
    uint64_t progress_revision = 0;
    std::vector<StoredWordDeckId, WordStorePsramAllocator<StoredWordDeckId>> deck_ids;
    std::vector<StoredWordPackSnapshot, WordStorePsramAllocator<StoredWordPackSnapshot>> snapshot;
    std::vector<StoredWordSessionItem, WordStorePsramAllocator<StoredWordSessionItem>> items;
    std::string cursor;
    bool has_more = false;
};

// The server-issued session plus the exact local cursor/phase that may be
// resumed after reset. Content revisions in remote.snapshot remain pinned for
// the lifetime of this record.
struct PersistedWordSession {
    bool active = false;
    bool paused = false;
    uint32_t position = 0;
    // [word-sequential-chain] Library index this session was created at, so a
    // resumed walk can still report "#N / total". Zero for every other mode.
    uint32_t start_index = 0;
    WordPresentationPhase phase = WordPresentationPhase::kFront;
    // [deck-scope] Generation of the default-deck scope this session was built
    // under. Stamped automatically on save (from GetDeckScopeGeneration) and
    // validated on load: a mismatch means the deck scope changed after this
    // snapshot was written, so the load reports NOT_FOUND instead of resuming
    // a session pinned to the old scope (second line of defense behind the
    // recoverable-marker protocol in storage.cpp).
    uint32_t deck_scope_generation = 0;
    StoredWordSessionData remote;
};

// [ui-gates] Validates a candidate page against the snapshot it was fetched for
// and returns the extended snapshot (answered prefix trimmed, page items
// appended, cursor advanced). Pure, so the cloud runner can persist the result
// and the UI can merge it. Error codes: INVALID_RESPONSE = snapshot mismatch,
// INVALID_STATE = cursor past the window, INVALID_SIZE = window overflow,
// INVALID_ARG = page ordering invalid.
esp_err_t ExtendPersistedWordSessionWithPage(
    const PersistedWordSession& persisted,
    const protocol::word_study_v1::CandidatePageData& page,
    PersistedWordSession* updated);
// Legacy container codec/oracle. Its vectors/strings retain their allocation
// policy, including abort on PSRAM exhaustion. Maintenance uses the bounded
// scratch API below. Pure: no storage I/O, overlays or backup repair; output
// is unchanged on failure.
// INVALID_STATE holds future/reserved/noncanonical data; decoding alone grants
// no pack/scope/actor/replay/receipt validity or repair authority.
esp_err_t DecodeRetainedWordSessionBytes(const uint8_t* bytes, size_t size,
    PersistedWordSession* output);
// No allocations. Large caller-provided scratch is discardable and may be
// modified on failure; only ESP_OK grants decoded/canonical bytes, not repair.
struct BoundedWordSession;
esp_err_t DecodeBoundedRetainedWordSessionBytes(const uint8_t* bytes, size_t size,
    BoundedWordSession* scratch);
size_t RetainedWordSessionMaxBytes();
const char* RetainedWordSessionPath(protocol::word_study_v1::Mode mode, bool backup);

esp_err_t CompactWordSessionData(
    const protocol::word_study_v1::SessionData& source,
    StoredWordSessionData* destination);

struct DurableWordObservation {
    std::string request_id;
    std::string session_id;
    uint64_t sequence = 0;
    std::string item_id;
    protocol::word_study_v1::ObservationAction action =
        protocol::word_study_v1::ObservationAction::kShown;
    protocol::word_study_v1::Mode mode =
        protocol::word_study_v1::Mode::kSequential;
    std::string occurred_at;
    // Absolute candidate ordinal.  The on-disk field kept its original name
    // so v1 outbox records remain readable after the local window rolls.
    uint32_t next_position = 0;
    WordPresentationPhase next_phase = WordPresentationPhase::kFront;
};

struct WordOutboxSnapshot {
    size_t pending_count = 0;
    // Records parked by SuspendPendingWordObservation: excluded from the
    // upload queue but still resident on device awaiting intervention.
    size_t suspended_count = 0;
    // Pending successors held because an earlier record in their session is
    // suspended. Other sessions remain eligible for upload.
    size_t blocked_count = 0;
    size_t capacity = 0;
};

// Live capacity counts pending + parked observations, not historical ACKs.
// A separate physical-byte bound reserves their terminal-marker slots. New
// submissions can return INVALID_SIZE under unreclaimed space pressure; no
// accepted observation is silently evicted to make room.
//
// 8192 (was 1000): a 3507-word local round can produce 7014 durable ~200 B
// observations (reveal + judgment), in addition to terminal markers. Physical
// budget (derived below in the .cpp, NOT a guarantee of free space):
//   kOutboxMaxRecords = 2*8192 + 64 = 16448 records
//   kOutboxMaxBytes   = 16448 * 200 = 3,289,600 B (~3.14 MiB) per journal
// A compaction briefly holds primary + backup + temp (up to ~3x that), and the
// 8 MiB SPIFFS partition also holds a full ~4 MiB pack and other journals.  The
// partition is NOT guaranteed to fit all of that: under genuine ENOSPC / flush
// / fsync / close / rename pressure the write fails with ESP_FAIL / ENOSPC and
// the caller must RETRY, preserving every accepted fact (pending + suspended,
// plus the descriptor and original journal).  Nothing is evicted or deleted to
// make room, and a storage error is never reinterpreted as a deletable proof.
// The v1 200 B record layout and CRC are unchanged, so old journals still read.
inline constexpr size_t kWordObservationOutboxCapacity = 8192;

// Every resumable word mode (sequential, review, shuffle, mistakes) has its own
// durable slot. This is part of the product contract: changing entry mode must
// not destroy the user's paused session in another mode.
esp_err_t LoadPersistedWordSession(
    protocol::word_study_v1::Mode mode,
    PersistedWordSession* session);
esp_err_t SavePersistedWordSession(const PersistedWordSession& session);
// Persists only the mutable paused flag for an existing session (a tiny write),
// instead of rewriting the full candidate snapshot. Use for pause/resume; the
// value is overlaid on load after outbox reconciliation.
esp_err_t SaveWordSessionCursor(const PersistedWordSession& session);
esp_err_t ClearPersistedWordSession(protocol::word_study_v1::Mode mode);
esp_err_t ClearPersistedWordSessionIfMatches(protocol::word_study_v1::Mode mode,
    const std::string& session_id, uint32_t generation);

// A normal new observation durably includes the advanced position/phase/sequence
// in its outbox record; it does not rewrite the complete candidate snapshot or
// the pause-only NVS cursor. Retrying the same request_id is idempotent (existing
// record retries may checkpoint the supplied session). Loads replay retained
// observations, and maintenance checkpoints before reclaiming their progress.
esp_err_t CommitWordObservation(
    const DurableWordObservation& observation,
    const PersistedWordSession& advanced_session);
// Bounded, same-session consecutive events share one journal flush. Success
// means every supplied event is durable (possibly already present on retry).
// Failure may leave a complete prefix; retry the SAME identities, never mint
// new request_ids. This API does not accept RAM-only events or upload them.
esp_err_t CommitWordObservations(
    const std::vector<DurableWordObservation>& observations,
    const PersistedWordSession& advanced_session);
esp_err_t PeekPendingWordObservation(DurableWordObservation* observation);
// Read-only selection skips at most kWordOutboxReadExclusionCapacity identities
// already selected or accepted in this upload round. They stay durable pending
// records until their separately bounded journal ACK succeeds.
esp_err_t PeekPendingWordObservationExcluding(
    const std::vector<std::string>& request_ids, DurableWordObservation* observation);
// Advisory admission for routine maintenance only. StorageService invokes
// this at each step, including after queue wait. The callback/context remain
// caller-owned until this synchronous call returns; they must be thread-safe
// and perform no I/O. It cannot cancel a VFS operation already in progress.
// Space/repair work and sleep preparation bypass this advisory gate.
struct WordOutboxMaintenanceGate {
    bool (*should_defer)(void* context) = nullptr;
    void* context = nullptr;
};
esp_err_t AcknowledgeWordObservations(
    const std::vector<std::string>& request_ids,
    const WordOutboxMaintenanceGate& maintenance_gate);
// Retries deferred maintenance even when no new ACK remains to trigger it.
// Deferral retains the journal and returns ESP_OK; actual I/O errors propagate.
esp_err_t MaintainWordObservationOutbox(
    const WordOutboxMaintenanceGate& maintenance_gate, bool* deferred);
// Moves one permanently rejected observation to the bounded forensic journal
// before removing it from the upload queue. Other sessions and observations
// remain available and no restart is required.
esp_err_t QuarantinePendingWordObservation(const std::string& request_id);
// Parks one observation whose server-side disposition forbids unilateral
// deletion (idempotency conflict, actor ownership conflict, corrupt
// identity, protocol block). The head is durably marked and skipped by
// PeekPendingWordObservation so the queue keeps advancing, but the payload
// stays recoverable on device pending human intervention.
esp_err_t SuspendPendingWordObservation(
    const std::string& request_id,
    OutboxSuspendReason reason);
esp_err_t ReadWordOutboxSnapshot(WordOutboxSnapshot* snapshot);
esp_err_t PrepareWordObservationOutboxForSleep(int64_t deadline_us, uint32_t generation);

}  // namespace wqn
