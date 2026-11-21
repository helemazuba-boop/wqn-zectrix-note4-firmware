#pragma once
#include "word_study_store.h"
#include "runtime/bounded_session_owner.h"

namespace wqn {
struct BoundedWordSessionData {
    storage_codec::Text<36> session_id;
    protocol::word_study_v1::Mode mode = protocol::word_study_v1::Mode::kSequential;
    protocol::word_study_v1::Purpose purpose = protocol::word_study_v1::Purpose::kStudy;
    protocol::word_study_v1::Ordering ordering = protocol::word_study_v1::Ordering::kSequential;
    storage_codec::Text<64> seed;
    bool include_mastered = false;
    int optional_count = 500;
    uint64_t next_sequence = 0, progress_revision = 0;
    storage_codec::Vector<StoredWordDeckId, protocol::word_study_v1::kMaxDecks> deck_ids;
    storage_codec::Vector<StoredWordPackSnapshot, protocol::word_study_v1::kMaxDecks> snapshot;
    storage_codec::Vector<StoredWordSessionItem, protocol::word_study_v1::kMaxSessionItems> items;
    storage_codec::Text<256> cursor;
    bool has_more = false;
};
struct BoundedWordSession {
    bool active = false, paused = false;
    uint32_t position = 0, start_index = 0;
    WordPresentationPhase phase = WordPresentationPhase::kFront;
    uint32_t deck_scope_generation = 0;
    BoundedWordSessionData remote;
};
// Validate the native header and compare every payload byte using the same
// canonical encoder as ordinary persisted sessions. No allocation or I/O.
esp_err_t MatchBoundedRetainedWordSessionBytes(const uint8_t* bytes,size_t size,
    const BoundedWordSession& expected);
using BoundedWordSessionOwner = BoundedSessionOwner<BoundedWordSession>;
// Allocate this large scratch object in checked PSRAM; never on the owner stack.
static_assert(sizeof(BoundedWordSession) < 64U*1024U);
} // namespace wqn
