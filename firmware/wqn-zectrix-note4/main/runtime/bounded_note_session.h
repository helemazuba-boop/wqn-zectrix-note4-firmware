#pragma once
#include "note_store.h"
#include "runtime/bounded_session_owner.h"

namespace wqn {
struct BoundedNoteSessionData {
    storage_codec::Text<36> session_id;
    protocol::note_study_v1::Mode mode = protocol::note_study_v1::Mode::kSequential;
    protocol::note_study_v1::Ordering ordering = protocol::note_study_v1::Ordering::kSequentialNoteV1;
    storage_codec::Text<64> seed;
    storage_codec::Text<36> notebook_id;
    bool include_archived = false;
    int optional_count = 500;
    uint64_t next_sequence = 0, progress_revision = 0;
    storage_codec::Vector<StoredNotePackSnapshot, protocol::note_study_v1::kMaxNotebooks> snapshot;
    storage_codec::Vector<StoredNoteSessionItem, protocol::note_study_v1::kMaxSessionItems> items;
    storage_codec::Text<256> cursor;
    bool has_more = false;
};
struct BoundedNoteSession {
    bool active = false, paused = false;
    uint32_t position = 0;
    BoundedNoteSessionData remote;
};
// Validate the native header and compare every payload byte using the same
// canonical encoder as ordinary persisted sessions. No allocation or I/O.
esp_err_t MatchBoundedRetainedNoteSessionBytes(const uint8_t* bytes,size_t size,
    const BoundedNoteSession& expected);
using BoundedNoteSessionOwner = BoundedSessionOwner<BoundedNoteSession>;
// Allocate this large scratch object in checked PSRAM; never on the owner stack.
static_assert(sizeof(BoundedNoteSession) < 80U*1024U);
} // namespace wqn
