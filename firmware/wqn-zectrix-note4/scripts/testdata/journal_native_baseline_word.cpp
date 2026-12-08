// Frozen production native journal scanner/builders/replay from b3ce42a7e9f4601675ff6d4a640bd3ec78687530.
// Oracle only: legacy allocations remain intentional; SDK CRC is real.
#include <algorithm>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include "journal_native_oracle.h"
#include "esp_rom_crc.h"
#define ESP_LOGW(...) do {} while(false)
namespace {
constexpr uint32_t kOutboxMagic = UINT32_C(0x424f5157);
constexpr uint16_t kOutboxSchemaVersion = 1;
#pragma pack(push, 1)
enum class OutboxRecordKind : uint8_t {
    kObservation = 1,
    kAck = 2,
    // Parked record: pairs with a preceding kObservation by request_id and
    // removes it from the upload queue WITHOUT deleting the payload. The
    // suspend reason rides in OutboxRecord::reserved. Old firmware builds
    // treat this kind as an invalid response and fall back to the .bak
    // journal (documented downgrade caveat; upgrades parse it natively).
    kSuspend = 3,
};

struct OutboxRecord {
    uint32_t magic;
    uint16_t version;
    uint8_t kind;
    uint8_t action;
    uint8_t mode;
    uint8_t next_phase;
    uint16_t reserved;
    uint64_t sequence;
    uint32_t next_position;
    char request_id[65];
    char session_id[37];
    char item_id[37];
    char occurred_at[33];
    uint32_t crc;
};
#pragma pack(pop)

static_assert(sizeof(OutboxRecord) == 200);

struct OutboxScan {
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> pending;
    // Preserve the observation paired with each ACK. ACK records only carry
    // request_id; their preceding observation carries the durable cursor.
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> acknowledged;
    // Observations parked by a kSuspend marker: excluded from Peek/upload,
    // but still rewritten by compaction so the payload survives on device.
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> suspended;
    // Parallel to `suspended`: preserves the marker reason across compaction.
    std::vector<uint16_t, wqn::WordStorePsramAllocator<uint16_t>> suspended_reasons;
    size_t total_records = 0;
    size_t ack_records = 0;
    size_t suspend_records = 0;
    size_t orphan_ack_records = 0;
    size_t orphan_suspend_records = 0;
    bool partial_tail = false;
    bool backup_source = false;
};

bool SetSessionCursorOrdinal(
    wqn::PersistedWordSession* session,
    uint32_t ordinal)
{
    if (session == nullptr) return false;
    const auto& items = session->remote.items;
    const auto match = std::find_if(
        items.begin(), items.end(),
        [&](const auto& item) { return item.ordinal == ordinal; });
    if (match != items.end()) {
        session->position = static_cast<uint32_t>(match - items.begin());
        return true;
    }
    if (items.empty()) {
        if (ordinal != 0) return false;
        session->position = 0;
        return true;
    }
    if (ordinal == items.back().ordinal + 1) {
        session->position = static_cast<uint32_t>(items.size());
        return true;
    }
    return false;
}
uint32_t Crc32(const void* bytes, size_t size)
{
    return esp_rom_crc32_le(
        UINT32_MAX,
        static_cast<const uint8_t*>(bytes),
        static_cast<uint32_t>(size)) ^ UINT32_MAX;
}
uint32_t RecordCrc(const OutboxRecord& record)
{
    return Crc32(&record, offsetof(OutboxRecord, crc));
}
bool CopyFixedText(char* output, size_t output_size, const std::string& value)
{
    if (output == nullptr || output_size == 0 || value.size() >= output_size) {
        return false;
    }
    std::memset(output, 0, output_size);
    std::memcpy(output, value.data(), value.size());
    return true;
}
bool CopyField(char* output, size_t output_size, const std::string& value)
{
    if (value.empty()) {
        return false;
    }
    return CopyFixedText(output, output_size, value);
}
bool ValidMode(uint8_t value)
{
    return value <= static_cast<uint8_t>(wqn::protocol::word_study_v1::Mode::kMistakes);
}
esp_err_t BuildObservationRecord(
    const wqn::DurableWordObservation& observation,
    OutboxRecordKind kind,
    OutboxRecord* record)
{
    using wqn::protocol::word_study_v1::Mode;
    using wqn::protocol::word_study_v1::ObservationAction;
    if (record == nullptr || observation.sequence > wqn::protocol::v3::kMaxSafeJsonInteger ||
        static_cast<uint8_t>(observation.action) > static_cast<uint8_t>(ObservationAction::kLookedUp) ||
        static_cast<uint8_t>(observation.mode) > static_cast<uint8_t>(Mode::kMistakes) ||
        static_cast<uint8_t>(observation.next_phase) > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    *record = {};
    record->magic = kOutboxMagic;
    record->version = kOutboxSchemaVersion;
    record->kind = static_cast<uint8_t>(kind);
    record->action = static_cast<uint8_t>(observation.action);
    record->mode = static_cast<uint8_t>(observation.mode);
    record->next_phase = static_cast<uint8_t>(observation.next_phase);
    record->sequence = observation.sequence;
    record->next_position = observation.next_position;
    if (!CopyField(record->request_id, sizeof(record->request_id), observation.request_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (kind == OutboxRecordKind::kObservation &&
        (!CopyField(record->session_id, sizeof(record->session_id), observation.session_id) ||
         !CopyField(record->item_id, sizeof(record->item_id), observation.item_id) ||
         !CopyField(record->occurred_at, sizeof(record->occurred_at), observation.occurred_at))) {
        return ESP_ERR_INVALID_ARG;
    }
    record->crc = RecordCrc(*record);
    return ESP_OK;
}
esp_err_t BuildSuspendRecord(
    const std::string& request_id,
    wqn::OutboxSuspendReason reason,
    OutboxRecord* record)
{
    if (record == nullptr || request_id.empty() ||
        request_id.size() > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    *record = {};
    record->magic = kOutboxMagic;
    record->version = kOutboxSchemaVersion;
    record->kind = static_cast<uint8_t>(OutboxRecordKind::kSuspend);
    record->reserved =
        static_cast<uint16_t>(static_cast<uint8_t>(reason));
    if (!CopyField(record->request_id, sizeof(record->request_id), request_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    record->crc = RecordCrc(*record);
    return ESP_OK;
}
esp_err_t ScanOutboxFile(const char* path, OutboxScan* scan)
{
    if (path == nullptr || scan == nullptr) return ESP_ERR_INVALID_ARG;
    *scan = {};
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    while (true) {
        OutboxRecord record = {};
        const size_t read = std::fread(&record, 1, sizeof(record), file);
        if (std::ferror(file)) {
            std::fclose(file);
            return ESP_FAIL;
        }
        if (read == 0 && std::feof(file)) break;
        if (read != sizeof(record)) {
            scan->partial_tail = true;
            break;
        }
        if (record.magic != kOutboxMagic ||
            record.version != kOutboxSchemaVersion ||
            record.crc != RecordCrc(record) || record.request_id[64] != '\0') {
            std::fclose(file);
            return ESP_ERR_INVALID_CRC;
        }
        ++scan->total_records;
        const std::string request_id(record.request_id);
        if (record.kind == static_cast<uint8_t>(OutboxRecordKind::kObservation)) {
            if (record.session_id[36] != '\0' || record.item_id[36] != '\0' ||
                record.occurred_at[32] != '\0' || record.next_phase > 1 ||
                !ValidMode(record.mode) ||
                record.action > static_cast<uint8_t>(
                    wqn::protocol::word_study_v1::ObservationAction::kLookedUp)) {
                std::fclose(file);
                return ESP_ERR_INVALID_RESPONSE;
            }
            const auto existing = std::find_if(
                scan->pending.begin(), scan->pending.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            if (existing == scan->pending.end()) {
                scan->pending.push_back(record);
            } else if (std::memcmp(&*existing, &record, sizeof(record)) != 0) {
                std::fclose(file);
                return ESP_ERR_INVALID_STATE;
            }
        } else if (record.kind == static_cast<uint8_t>(OutboxRecordKind::kAck)) {
            ++scan->ack_records;
            const auto pending = std::find_if(
                scan->pending.begin(),
                scan->pending.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            const auto acknowledged = std::find_if(
                scan->acknowledged.begin(),
                scan->acknowledged.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            if (pending != scan->pending.end()) {
                if (acknowledged == scan->acknowledged.end()) {
                    scan->acknowledged.push_back(*pending);
                }
                scan->pending.erase(pending);
            } else if (acknowledged == scan->acknowledged.end()) {
                // ACKs are idempotent tombstones. A crash between journal
                // replacement steps can leave a valid ACK whose observation
                // was already removed by an earlier compaction. There is no
                // state left to reconcile, so retain the diagnostic and
                // ignore it instead of treating the complete journal as
                // corrupt and entering a repair loop.
                ++scan->orphan_ack_records;
                ESP_LOGW(
                    kTag,
                    "ignoring orphan word outbox ACK: request=%s",
                    request_id.c_str());
            }
        } else if (record.kind == static_cast<uint8_t>(OutboxRecordKind::kSuspend)) {
            // Suspend markers park their paired observation without
            // deleting it. Like ACKs they are idempotent: an orphaned
            // marker (observation already compacted away) is retained as a
            // diagnostic rather than poisoning the whole journal.
            ++scan->suspend_records;
            const auto pending = std::find_if(
                scan->pending.begin(),
                scan->pending.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            const auto suspended = std::find_if(
                scan->suspended.begin(),
                scan->suspended.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            if (pending != scan->pending.end()) {
                if (suspended == scan->suspended.end()) {
                    scan->suspended.push_back(*pending);
                    scan->suspended_reasons.push_back(record.reserved);
                }
                scan->pending.erase(pending);
            } else if (suspended == scan->suspended.end()) {
                ++scan->orphan_suspend_records;
                ESP_LOGW(
                    kTag,
                    "ignoring orphan word outbox suspend marker: request=%s",
                    request_id.c_str());
            }
        } else {
            std::fclose(file);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    if (std::fclose(file) != 0) return ESP_FAIL;
    return scan->pending.size() + scan->suspended.size() <=
            wqn::kWordObservationOutboxCapacity
        ? ESP_OK
        : ESP_ERR_INVALID_SIZE;
}
void ReconcileSession(
    const std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>>& records,
    wqn::PersistedWordSession* session,
    bool* changed)
{
    if (session == nullptr || changed == nullptr) return;
    for (const OutboxRecord& observation : records) {
        if (static_cast<uint8_t>(session->remote.mode) != observation.mode ||
            session->remote.session_id != observation.session_id ||
            observation.sequence < session->remote.next_sequence) {
            continue;
        }
        if (!SetSessionCursorOrdinal(session, observation.next_position)) {
            continue;
        }
        session->phase = static_cast<wqn::WordPresentationPhase>(observation.next_phase);
        session->remote.next_sequence = observation.sequence + 1;
        // The final journal fact advances the cursor without rewriting the
        // session file. Restore segment completion as well as its position,
        // otherwise a reset at 500 resumes an active but exhausted window.
        if ((session->remote.mode == wqn::protocol::word_study_v1::Mode::kSequential ||
             session->remote.mode == wqn::protocol::word_study_v1::Mode::kShuffle) &&
            session->position == session->remote.items.size() &&
            !session->remote.has_more) {
            session->active = false;
            session->paused = false;
        }
        *changed = true;
    }
}

bool SessionCoversRecords(
    const std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>>& records,
    const wqn::PersistedWordSession& session)
{
    return std::none_of(records.begin(), records.end(), [&](const OutboxRecord& record) {
        return record.mode == static_cast<uint8_t>(session.remote.mode) &&
            session.remote.session_id == record.session_id &&
            record.sequence >= session.remote.next_sequence;
    });
}
}
std::vector<uint8_t> NativeWordRecord(const wqn::DurableWordObservation& o,unsigned kind,unsigned reason) {
 OutboxRecord r{};esp_err_t e=kind==3?BuildSuspendRecord(o.request_id,static_cast<wqn::OutboxSuspendReason>(reason),&r):BuildObservationRecord(o,static_cast<OutboxRecordKind>(kind),&r);
 if(e!=ESP_OK)std::abort();
 const auto* b=reinterpret_cast<const uint8_t*>(&r);return {b,b+sizeof(r)};
}
esp_err_t NativeWordJournal(const char* path,wqn::PersistedWordSession* session,JournalOracle* output) {
 OutboxScan scan;const auto e=ScanOutboxFile(path,&scan);if(e!=ESP_OK)return e;
 const auto copy=[&](const auto& rows,unsigned group){for(const auto& row:rows){std::array<uint8_t,206> bytes{};std::memcpy(bytes.data(),&row,sizeof(row));output->groups[group].push_back(bytes);}};
 copy(scan.pending,0);copy(scan.acknowledged,1);copy(scan.suspended,2);
 for(auto r:scan.suspended_reasons)output->reasons.push_back(r);
 output->records=scan.total_records;output->acks=scan.ack_records;output->suspends=scan.suspend_records;
 output->orphan_acks=scan.orphan_ack_records;output->orphan_suspends=scan.orphan_suspend_records;output->partial=scan.partial_tail;
 ReconcileSession(scan.acknowledged,session,&output->changed);ReconcileSession(scan.pending,session,&output->changed);ReconcileSession(scan.suspended,session,&output->changed);
 output->covered=SessionCoversRecords(scan.acknowledged,*session)&&SessionCoversRecords(scan.pending,*session)&&SessionCoversRecords(scan.suspended,*session);
 return ESP_OK;
}
