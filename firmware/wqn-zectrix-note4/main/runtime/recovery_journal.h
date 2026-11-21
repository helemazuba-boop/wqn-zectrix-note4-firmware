#pragma once
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "runtime/bounded_session.h"
#include "runtime/recovery_journal_roles.h"

namespace wqn::runtime {
enum class RecoveryJournalGroup : uint8_t { kPending, kAcknowledged, kSuspended };
// Matches the current export/analysis profile. Larger originals stay held;
// neither a prefix nor a truncated record can stand in for the complete file.
constexpr size_t kRecoveryJournalMaxRecords = 16448;
constexpr size_t kRecoveryWordRecordBytes = 200, kRecoveryNoteRecordBytes = 206;
// Check the fixed native header and CRC of one complete record. Boot checks
// use this without creating a replay workspace. A future version stays held.
esp_err_t CheckRecoveryJournalRecordHeader(RecoveryJournalDomain, const uint8_t*, size_t);
struct RecoveryJournalRecord {
    std::array<uint8_t,kRecoveryNoteRecordBytes> raw{};
    uint8_t kind() const { return raw[6]; }
    uint8_t action() const { return raw[7]; }
    uint8_t mode() const { return raw[8]; }
    uint64_t sequence(RecoveryJournalDomain) const;
    uint64_t next_sequence(RecoveryJournalDomain) const;
    uint32_t next_position(RecoveryJournalDomain) const;
    uint8_t next_phase() const { return raw[9]; }
    uint16_t reason(RecoveryJournalDomain) const;
    const char* request_id(RecoveryJournalDomain) const;
    const char* session_id(RecoveryJournalDomain) const;
    const char* item_id(RecoveryJournalDomain) const;
    const char* occurred_at(RecoveryJournalDomain) const;
};
// Native shape check for a fixed complete frame. This does not reduce marker
// order or establish the observation's identity or cloud receipt.
esp_err_t CheckRecoveryJournalRecordShape(RecoveryJournalDomain, const RecoveryJournalRecord&);
// Candidate suffixes use ID-only ACKs. The original journal may contain
// native ACKs carrying the numeric fields copied by the live store.
esp_err_t ValidateRecoveryCandidateAck(RecoveryJournalDomain, const RecoveryJournalRecord&);
struct RecoveryJournalSummary {
    size_t records = 0, acknowledgements = 0, suspensions = 0;
    size_t orphan_acknowledgements = 0, orphan_suspensions = 0;
    size_t pending = 0, acknowledged = 0, suspended = 0;
};

// One checked PSRAM workspace; no std::string/vector allocation, exceptions or
// legacy-container conversion. All original observation bytes remain owned.
// Feed is discardable scratch and latches failures. Finish is mandatory. This
// is a native decode/replay input, never actor/pack/receipt or repair authority.
// Fixed wire validation mirrors native scanners; future/reserved/noncanonical
// padding is held rather than normalized into a candidate checkpoint.
class RecoveryJournal {
public:
    RecoveryJournal() = default;
    ~RecoveryJournal();
    RecoveryJournal(const RecoveryJournal&) = delete;
    RecoveryJournal& operator=(const RecoveryJournal&) = delete;
    esp_err_t Begin(RecoveryJournalDomain, size_t declared_records);
    esp_err_t Feed(const uint8_t* record, size_t bytes);
    esp_err_t Finish();
    bool complete() const { return complete_; }
    RecoveryJournalDomain domain() const { return domain_; }
    size_t record_bytes() const;
    const RecoveryJournalSummary& summary() const { return summary_; }
    const RecoveryJournalRecord* record(RecoveryJournalGroup, size_t at) const;
    // Complete retained observation history, including facts displaced from
    // all current groups by later markers/reuse. Identical pending duplicates
    // already matched byte-for-byte in Feed. Never reencode the original file
    // from these observations: marker bytes remain in the original source.
    size_t source_observation_count() const { return complete_?facts_size_:0; }
    const RecoveryJournalRecord* source_observation(size_t at) const {
        return complete_ && at<facts_size_?facts_+at:nullptr;
    }
    uint16_t suspend_reason(size_t at) const;
    void Swap(RecoveryJournal&) noexcept;
private:
    esp_err_t Fail(esp_err_t);
    RecoveryJournalDomain domain_ = RecoveryJournalDomain::kWord;
    void* workspace_ = nullptr;
    RecoveryJournalRecord* facts_ = nullptr;
    std::array<uint32_t*,3> groups_{};
    uint16_t* reasons_ = nullptr;
    size_t capacity_ = 0, facts_size_ = 0;
    RecoveryJournalSummary summary_;
    esp_err_t error_ = ESP_ERR_INVALID_STATE;
    bool begun_ = false, complete_ = false;
};
struct RecoveryJournalReplayBudget {
    int64_t deadline_us=0;
    bool (*cancelled)(void*)=nullptr;
    void* context=nullptr;
};
struct RecoveryJournalReplayProof {
    esp_err_t error = ESP_FAIL;
    bool native_replay_complete = false, changed = false, all_groups_covered = false;
};
// Validated candidate ACKs in wire order. Only a pending observation can move.
// The caller owns the immutable journal and both bounded views for the call.
struct RecoveryJournalAckProjection {
    const RecoveryJournalRecord* const* appended;
    size_t count;
    const std::bitset<kWordObservationOutboxCapacity>& removed_pending;
};
// Clone into checked PSRAM; output owner is unchanged on failure. Preserves
// native partition order, Word ordinal/phase/completion and Note latest-opened
// pins across ALL partitions. Copies the cooperative budget; recursive calls
// leave the active proof untouched. Check cancellation/deadline every <=64 rows. Word pause overlay belongs AFTER replay. Source
// session must come from the canonical bounded decoder. No storage/network I/O.
esp_err_t ReplayRecoveryWordJournal(const RecoveryJournal&, const BoundedWordSession&,
    const RecoveryJournalReplayBudget&,BoundedWordSessionOwner*, RecoveryJournalReplayProof*,
    const RecoveryJournalAckProjection* = nullptr);
esp_err_t ReplayRecoveryNoteJournal(const RecoveryJournal&, const BoundedNoteSession&,
    const RecoveryJournalReplayBudget&,BoundedNoteSessionOwner*, RecoveryJournalReplayProof*,
    const RecoveryJournalAckProjection* = nullptr);
} // namespace wqn::runtime
