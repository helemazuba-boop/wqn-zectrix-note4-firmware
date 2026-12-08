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
constexpr uint32_t kOutboxMagic = UINT32_C(0x424F4E51);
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
    uint8_t reserved;
    uint64_t sequence;
    uint64_t next_sequence;
    uint32_t next_position;
    char request_id[65];
    char session_id[37];
    char item_id[37];
    char occurred_at[33];
    uint32_t crc;
};
#pragma pack(pop)

static_assert(sizeof(OutboxRecord) == 206, "unexpected note OutboxRecord layout");

struct OutboxScan {
    std::vector<OutboxRecord, wqn::NoteStorePsramAllocator<OutboxRecord>> pending;
    std::vector<OutboxRecord, wqn::NoteStorePsramAllocator<OutboxRecord>> acknowledged;
    // Observations parked by a kSuspend marker: excluded from Peek/upload,
    // but still rewritten by compaction so the payload survives on device.
    std::vector<OutboxRecord, wqn::NoteStorePsramAllocator<OutboxRecord>> suspended;
    // Parallel to `suspended`: preserves the marker reason across compaction.
    std::vector<uint8_t, wqn::NoteStorePsramAllocator<uint8_t>> suspended_reasons;
    size_t total_records = 0;
    size_t ack_records = 0;
    size_t suspend_records = 0;
    size_t orphan_ack_records = 0;
    size_t orphan_suspend_records = 0;
    bool partial_tail = false;
    bool backup_source = false;
};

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
    if (value.empty()) return false;
    return CopyFixedText(output, output_size, value);
}
bool ValidMode(uint8_t value)
{
    return value <= static_cast<uint8_t>(wqn::protocol::note_study_v1::Mode::kRecent);
}
bool ValidAction(uint8_t value)
{
    return value <=
        static_cast<uint8_t>(wqn::protocol::note_study_v1::ObservationAction::kSessionPaused);
}
esp_err_t BuildObservationRecord(
    const wqn::DurableNoteObservation& observation,
    OutboxRecordKind kind,
    OutboxRecord* record)
{
    if (record == nullptr ||
        observation.sequence > wqn::protocol::v3::kMaxSafeJsonInteger ||
        observation.next_sequence > wqn::protocol::v3::kMaxSafeJsonInteger ||
        !ValidAction(static_cast<uint8_t>(observation.action)) ||
        !ValidMode(static_cast<uint8_t>(observation.mode))) {
        return ESP_ERR_INVALID_ARG;
    }
    *record = {};
    record->magic = kOutboxMagic;
    record->version = kOutboxSchemaVersion;
    record->kind = static_cast<uint8_t>(kind);
    record->action = static_cast<uint8_t>(observation.action);
    record->mode = static_cast<uint8_t>(observation.mode);
    record->sequence = observation.sequence;
    record->next_sequence = observation.next_sequence;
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
    if (record == nullptr || request_id.empty() || request_id.size() > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    *record = {};
    record->magic = kOutboxMagic;
    record->version = kOutboxSchemaVersion;
    record->kind = static_cast<uint8_t>(OutboxRecordKind::kSuspend);
    record->reserved = static_cast<uint8_t>(reason);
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
                record.occurred_at[32] != '\0' || !ValidMode(record.mode) ||
                !ValidAction(record.action)) {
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
                scan->pending.begin(), scan->pending.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            const auto acknowledged = std::find_if(
                scan->acknowledged.begin(), scan->acknowledged.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            if (pending != scan->pending.end()) {
                if (acknowledged == scan->acknowledged.end()) {
                    scan->acknowledged.push_back(*pending);
                }
                scan->pending.erase(pending);
            } else if (acknowledged == scan->acknowledged.end()) {
                // ACKs are idempotent tombstones; a crash between compaction
                // steps can leave one whose observation is already gone.
                ++scan->orphan_ack_records;
                ESP_LOGW(kTag, "ignoring orphan note outbox ACK: request=%s", request_id.c_str());
            }
        } else if (record.kind == static_cast<uint8_t>(OutboxRecordKind::kSuspend)) {
            // Suspend markers park their paired observation without
            // deleting it. Like ACKs they are idempotent: an orphaned
            // marker (observation already compacted away) is retained as a
            // diagnostic rather than poisoning the whole journal.
            ++scan->suspend_records;
            const auto pending = std::find_if(
                scan->pending.begin(), scan->pending.end(),
                [&](const auto& value) { return request_id == value.request_id; });
            const auto suspended = std::find_if(
                scan->suspended.begin(), scan->suspended.end(),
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
                    "ignoring orphan note outbox suspend marker: request=%s",
                    request_id.c_str());
            }
        } else {
            std::fclose(file);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    if (std::fclose(file) != 0) return ESP_FAIL;
    return scan->pending.size() + scan->suspended.size() <=
            wqn::kNoteObservationOutboxCapacity
        ? ESP_OK
        : ESP_ERR_INVALID_SIZE;
}
void ReconcileSession(
    const std::vector<OutboxRecord, wqn::NoteStorePsramAllocator<OutboxRecord>>& records,
    wqn::PersistedNoteSession* session,
    bool* changed)
{
    if (session == nullptr || changed == nullptr) return;
    for (const OutboxRecord& observation : records) {
        if (session->remote.session_id != observation.session_id) {
            continue;
        }
        if (observation.sequence < session->remote.next_sequence) {
            continue;
        }
        session->remote.next_sequence = observation.sequence + 1;
        if (observation.next_position <= session->remote.items.size()) {
            session->position = observation.next_position;
        }
        *changed = true;
    }
}
void ReconcileSessionFromOutbox(
    const OutboxScan& scan,
    wqn::PersistedNoteSession* session,
    bool* changed)
{
    if (session == nullptr || changed == nullptr) return;
    ReconcileSession(scan.acknowledged, session, changed);
    ReconcileSession(scan.pending, session, changed);
    ReconcileSession(scan.suspended, session, changed);
    for (auto& item : session->remote.items) {
        const OutboxRecord* latest = nullptr;
        const auto consider = [&](const auto& records) {
            for (const OutboxRecord& record : records) {
                if (record.action != static_cast<uint8_t>(
                        wqn::protocol::note_study_v1::ObservationAction::kOpened) ||
                    session->remote.session_id != record.session_id ||
                    std::strcmp(item.item_id, record.item_id) != 0) {
                    continue;
                }
                if (latest == nullptr || record.sequence > latest->sequence) {
                    latest = &record;
                }
            }
        };
        consider(scan.acknowledged);
        consider(scan.pending);
        consider(scan.suspended);
        if (latest != nullptr &&
            std::strcmp(item.last_opened_at, latest->occurred_at) != 0) {
            std::snprintf(item.last_opened_at, sizeof(item.last_opened_at),
                          "%s", latest->occurred_at);
            *changed = true;
        }
    }
}
}
std::vector<uint8_t> NativeNoteRecord(const wqn::DurableNoteObservation& o,unsigned kind,unsigned reason) {
 OutboxRecord r{};esp_err_t e=kind==3?BuildSuspendRecord(o.request_id,static_cast<wqn::OutboxSuspendReason>(reason),&r):BuildObservationRecord(o,static_cast<OutboxRecordKind>(kind),&r);
 if(e!=ESP_OK)std::abort();
 const auto* b=reinterpret_cast<const uint8_t*>(&r);return {b,b+sizeof(r)};
}
esp_err_t NativeNoteJournal(const char* path,wqn::PersistedNoteSession* session,JournalOracle* output) {
 OutboxScan scan;const auto e=ScanOutboxFile(path,&scan);if(e!=ESP_OK)return e;
 const auto copy=[&](const auto& rows,unsigned group){for(const auto& row:rows){std::array<uint8_t,206> bytes{};std::memcpy(bytes.data(),&row,sizeof(row));output->groups[group].push_back(bytes);}};
 copy(scan.pending,0);copy(scan.acknowledged,1);copy(scan.suspended,2);
 for(auto r:scan.suspended_reasons)output->reasons.push_back(r);
 output->records=scan.total_records;output->acks=scan.ack_records;output->suspends=scan.suspend_records;
 output->orphan_acks=scan.orphan_ack_records;output->orphan_suspends=scan.orphan_suspend_records;output->partial=scan.partial_tail;
 ReconcileSessionFromOutbox(scan,session,&output->changed);output->covered=true;
 return ESP_OK;
}
