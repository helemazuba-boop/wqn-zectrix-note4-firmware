#include "word_study_store.h"
#include "runtime/bounded_word_session.h"
#include "runtime/bounded_word_descriptor.h"
#include "device_protocol/receipt_values.h"
#include "device_protocol/word_edition.h"
#include <new>
#include "word_local_session.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <iterator>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "storage.h"  // GetDeckScopeGeneration (deck-scope session validation)
#include "esp_timer.h"
#include "runtime/sleep_coordinator.h"
#include "services/storage_service.h"

namespace {

constexpr char kTag[] = "word_store";
constexpr char kOutboxPath[] = "/storage/wout.v1";
constexpr char kOutboxTempPath[] = "/storage/wout.tmp";
constexpr char kOutboxBackupPath[] = "/storage/wout.bak";
constexpr char kOutboxRecoveryPath[] = "/storage/wout.rec";
constexpr char kRejectedOutboxPath[] = "/storage/wrej.v1";
constexpr char kRejectedOutboxTempPath[] = "/storage/wrej.tmp";
constexpr char kRejectedOutboxBackupPath[] = "/storage/wrej.bak";
constexpr uint32_t kSessionMagic = UINT32_C(0x53535157);  // WQSS
constexpr uint32_t kOutboxMagic = UINT32_C(0x424f5157);  // WQOB
// v3 appends deck_scope_generation after next_sequence: sessions are pinned to
// the default-deck scope they were built under, and a load whose stamp no
// longer matches the committed scope generation reports NOT_FOUND. Bumping the
// version discards v2 snapshots once at upgrade -- acceptable, they are only
// browse cursors (the observation outbox is a separate, versioned store).
// v4 appends start_index (the 顺序过词库 continuation point) for the same
// reason: it is a browse cursor, and a v3 file simply loses its label.
constexpr uint16_t kSessionSchemaVersion = 4;
constexpr uint16_t kOutboxSchemaVersion = 1;
constexpr size_t kMaxSessionPayloadBytes = 96U * 1024U;
constexpr size_t kMaxSessionCursorBytes = 256;
constexpr size_t kRuntimeCompactAckThreshold = 128;
constexpr size_t kRejectedOutboxCapacity = 256;
constexpr wqn::protocol::word_study_v1::Mode kPersistedSessionModes[] = {
    wqn::protocol::word_study_v1::Mode::kSequential,
    wqn::protocol::word_study_v1::Mode::kRandom,
    wqn::protocol::word_study_v1::Mode::kDictionary,
    wqn::protocol::word_study_v1::Mode::kReview,
    wqn::protocol::word_study_v1::Mode::kIntake,
    wqn::protocol::word_study_v1::Mode::kShuffle,
    wqn::protocol::word_study_v1::Mode::kMistakes,
};

#pragma pack(push, 1)
struct SessionHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t payload_size;
    uint32_t payload_crc;
};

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

// Every public operation below runs on StorageService's sole owner task. Keep
// the parsed journal resident there so card actions do not re-read and CRC the
// complete SPIFFS file. The cache is rebuilt after boot and updated only after
// the corresponding append/compaction has become durable.
OutboxScan g_outbox_cache;
bool g_outbox_cache_loaded = false;
// Storage-owner-only. A failed write/partial clear also invalidates an older
// checkpoint proof: the disk may have changed before an error was returned.
uint64_t g_session_mutation_generation = 0;

struct SessionPaths {
    const char* primary;
    const char* temporary;
    const char* backup;
};

bool GetSessionPaths(
    wqn::protocol::word_study_v1::Mode mode,
    SessionPaths* paths,
    bool japanese =
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
        true
#else
        false
#endif
    )
{
    if (paths == nullptr) return false;
    switch (mode) {
        case wqn::protocol::word_study_v1::Mode::kSequential:
            *paths = japanese
                ? SessionPaths{"/storage/wjq.v1", "/storage/wjq.tmp", "/storage/wjq.bak"}
                : SessionPaths{"/storage/wsq.v1", "/storage/wsq.tmp", "/storage/wsq.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kRandom:
            *paths = japanese
                ? SessionPaths{"/storage/wjr.v1", "/storage/wjr.tmp", "/storage/wjr.bak"}
                : SessionPaths{"/storage/wsr.v1", "/storage/wsr.tmp", "/storage/wsr.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kDictionary:
            *paths = japanese
                ? SessionPaths{"/storage/wjd.v1", "/storage/wjd.tmp", "/storage/wjd.bak"}
                : SessionPaths{"/storage/wsd.v1", "/storage/wsd.tmp", "/storage/wsd.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kReview:
            *paths = japanese
                ? SessionPaths{"/storage/wjv.v1", "/storage/wjv.tmp", "/storage/wjv.bak"}
                : SessionPaths{"/storage/wsv.v1", "/storage/wsv.tmp", "/storage/wsv.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kIntake:
            *paths = japanese
                ? SessionPaths{"/storage/wji.v1", "/storage/wji.tmp", "/storage/wji.bak"}
                : SessionPaths{"/storage/wsi.v1", "/storage/wsi.tmp", "/storage/wsi.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kShuffle:
            *paths = japanese
                ? SessionPaths{"/storage/wjh.v1", "/storage/wjh.tmp", "/storage/wjh.bak"}
                : SessionPaths{"/storage/wsh.v1", "/storage/wsh.tmp", "/storage/wsh.bak"};
            return true;
        case wqn::protocol::word_study_v1::Mode::kMistakes:
            *paths = japanese
                ? SessionPaths{"/storage/wjm.v1", "/storage/wjm.tmp", "/storage/wjm.bak"}
                : SessionPaths{"/storage/wsm.v1", "/storage/wsm.tmp", "/storage/wsm.bak"};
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

bool CopyFixedText(char* output, size_t output_size, const std::string& value)
{
    if (output == nullptr || output_size == 0 || value.size() >= output_size) {
        return false;
    }
    std::memset(output, 0, output_size);
    std::memcpy(output, value.data(), value.size());
    return true;
}

bool FileExists(const char* path)
{
    struct stat status = {};
    return path != nullptr && stat(path, &status) == 0 && S_ISREG(status.st_mode);
}

template <typename T>
void AppendScalar(std::vector<uint8_t>* output, T value)
{
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&value);
    output->insert(output->end(), bytes, bytes + sizeof(value));
}

bool AppendString(std::vector<uint8_t>* output, const std::string& value, size_t maximum)
{
    if (output == nullptr || value.size() > maximum || value.size() > UINT16_MAX) {
        return false;
    }
    AppendScalar<uint16_t>(output, static_cast<uint16_t>(value.size()));
    output->insert(output->end(), value.begin(), value.end());
    return output->size() <= kMaxSessionPayloadBytes;
}


template<class T>
void AppendScalar(wqn::storage_codec::Comparator* output, T value)
{
    output->Append(&value, sizeof(value));
}
template<class Text>
bool AppendString(wqn::storage_codec::Comparator* output, const Text& value, size_t maximum)
{
    const std::string_view text = wqn::storage_codec::View(value);
    if (output == nullptr || text.size() > maximum || text.size() > UINT16_MAX) return false;
    AppendScalar<uint16_t>(output, static_cast<uint16_t>(text.size()));
    output->Append(text.data(), text.size());
    return output->size() <= kMaxSessionPayloadBytes;
}
// Only the recovery comparator needs fixed text; normal vector encoding keeps
// its established std::string conversion and allocation policy.
template<size_t N>
bool CopySessionText(char* output, size_t output_size, const wqn::storage_codec::Text<N>& value)
{
    if (output == nullptr || output_size == 0 || value.size() >= output_size) return false;
    std::memset(output, 0, output_size);
    std::memcpy(output, value.data(), value.size());
    return true;
}

class PayloadReader {
public:
    PayloadReader(const uint8_t* bytes, size_t size) : bytes_(bytes), size_(size) {}

    template <typename T>
    bool Scalar(T* value)
    {
        if (value == nullptr || offset_ + sizeof(T) > size_) return false;
        std::memcpy(value, bytes_ + offset_, sizeof(T));
        offset_ += sizeof(T);
        return true;
    }

    bool String(std::string* value, size_t maximum)
    {
        uint16_t length = 0;
        if (value == nullptr || !Scalar(&length) || length > maximum ||
            offset_ + length > size_) {
            return false;
        }
        value->assign(reinterpret_cast<const char*>(bytes_ + offset_), length);
        offset_ += length;
        return true;
    }

    template<size_t N>
    bool String(wqn::storage_codec::Text<N>* value, size_t maximum)
    {
        uint16_t length = 0;
        if (value == nullptr || !Scalar(&length) || length > maximum ||
            offset_ + length > size_ || !value->assign(reinterpret_cast<const char*>(bytes_ + offset_), length)) return false;
        offset_ += length;
        return true;
    }

    bool finished() const { return offset_ == size_; }

private:
    const uint8_t* bytes_ = nullptr;
    size_t size_ = 0;
    size_t offset_ = 0;
};

bool ValidMode(uint8_t value)
{
    return value <= static_cast<uint8_t>(wqn::protocol::word_study_v1::Mode::kMistakes);
}

bool ValidPurpose(uint8_t value)
{
    return value <= static_cast<uint8_t>(wqn::protocol::word_study_v1::Purpose::kLookup);
}

bool ValidOrdering(uint8_t value)
{
    return value <=
        static_cast<uint8_t>(wqn::protocol::word_study_v1::Ordering::kMistakeWordsV1);
}

template <typename Session>
bool DecodeSessionPayloadInto(
    const uint8_t* bytes, size_t size,
    Session* session)
{
    using namespace wqn::protocol::word_study_v1;
    if (session == nullptr) return false;
    if (bytes == nullptr) return false;
    PayloadReader reader(bytes, size);
    uint8_t active = 0;
    uint8_t paused = 0;
    uint8_t phase = 0;
    uint8_t mode = 0;
    uint8_t purpose = 0;
    uint8_t ordering = 0;
    uint8_t include_mastered = 0;
    uint8_t has_more = 0;
    uint32_t optional_count = 0;
    Session& parsed = *session;
    if (!reader.Scalar(&active) || !reader.Scalar(&paused) ||
        !reader.Scalar(&phase) || !reader.Scalar(&mode) ||
        !reader.Scalar(&purpose) || !reader.Scalar(&ordering) ||
        !reader.Scalar(&include_mastered) || !reader.Scalar(&has_more) ||
        !reader.Scalar(&parsed.position) ||
        !reader.Scalar(&parsed.start_index) ||
        !reader.Scalar(&optional_count) ||
        !reader.Scalar(&parsed.remote.next_sequence) ||
        !reader.Scalar(&parsed.deck_scope_generation) ||
        !reader.String(&parsed.remote.session_id, 36) ||
        !reader.String(&parsed.remote.seed, 64) ||
        !reader.String(&parsed.remote.cursor, kMaxSessionCursorBytes) || phase > 1 ||
        !ValidMode(mode) || !ValidPurpose(purpose) || !ValidOrdering(ordering) ||
        optional_count > 500) {
        return false;
    }
    parsed.active = active == 1;
    parsed.paused = paused == 1;
    parsed.phase = static_cast<wqn::WordPresentationPhase>(phase);
    parsed.remote.mode = static_cast<Mode>(mode);
    parsed.remote.purpose = static_cast<Purpose>(purpose);
    parsed.remote.ordering = static_cast<Ordering>(ordering);
    if (active > 1 || paused > 1 || include_mastered > 1 || has_more > 1) {
        return false;
    }
    parsed.remote.include_mastered = include_mastered == 1;
    parsed.remote.has_more = has_more == 1;
    parsed.remote.optional_count = static_cast<int>(optional_count);

    uint16_t count = 0;
    if (!reader.Scalar(&count) || count > kMaxDecks) return false;
    parsed.remote.deck_ids.reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        wqn::storage_codec::Text<64> value;
        if (!reader.String(&value, 36)) return false;
        wqn::StoredWordDeckId deck;
        if (!CopySessionText(deck.value, sizeof(deck.value), value)) return false;
        parsed.remote.deck_ids.push_back(deck);
    }
    if (!reader.Scalar(&count) || count > kMaxDecks) return false;
    parsed.remote.snapshot.reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        wqn::StoredWordPackSnapshot snapshot;
        wqn::storage_codec::Text<64> deck_id;
        wqn::storage_codec::Text<64> sha256;
        if (!reader.String(&deck_id, 36) ||
            !reader.Scalar(&snapshot.content_revision) ||
            !reader.Scalar(&snapshot.pack_revision) ||
            !reader.String(&sha256, 64) ||
            !CopySessionText(snapshot.deck_id, sizeof(snapshot.deck_id), deck_id) ||
            !CopySessionText(snapshot.sha256, sizeof(snapshot.sha256), sha256)) {
            return false;
        }
        parsed.remote.snapshot.push_back(std::move(snapshot));
    }
    if (!reader.Scalar(&count) || count > kMaxSessionItems) return false;
    parsed.remote.items.reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        wqn::StoredWordSessionItem item;
        wqn::storage_codec::Text<64> item_id;
        wqn::storage_codec::Text<64> deck_id;
        if (!reader.String(&item_id, 36) ||
            !reader.String(&deck_id, 36) ||
            !CopySessionText(item.item_id, sizeof(item.item_id), item_id) ||
            !CopySessionText(item.deck_id, sizeof(item.deck_id), deck_id) ||
            !reader.Scalar(&item.ordinal)) {
            return false;
        }
        parsed.remote.items.push_back(std::move(item));
    }
    if (!reader.Scalar(&parsed.remote.progress_revision)) {
        return false;
    }
    if (!reader.finished() || parsed.position > parsed.remote.items.size()) return false;
    if (!wqn::storage_codec::Complete(parsed.remote.deck_ids)) return false;
    if (!wqn::storage_codec::Complete(parsed.remote.snapshot)) return false;
    if (!wqn::storage_codec::Complete(parsed.remote.items)) return false;
    return true;
}

bool DecodeSessionPayload(const uint8_t* bytes, size_t size,
    wqn::PersistedWordSession* session)
{
    if (session == nullptr) return false;
    wqn::PersistedWordSession parsed;
    if (!DecodeSessionPayloadInto(bytes, size, &parsed)) return false;
    *session = std::move(parsed);
    return true;
}

template <typename Session, typename Output>
bool EncodeSessionInto(
    const Session& session,
    Output* payload)
{
    using namespace wqn::protocol::word_study_v1;
    if (payload == nullptr || session.remote.snapshot.size() > kMaxDecks ||
        session.remote.deck_ids.size() > kMaxDecks ||
        session.remote.items.size() > kMaxSessionItems ||
        session.position > session.remote.items.size() ||
        session.remote.optional_count < 0 || session.remote.optional_count > 500) {
        return false;
    }
    payload->clear();
    payload->reserve(4096);
    AppendScalar<uint8_t>(payload, session.active ? 1 : 0);
    AppendScalar<uint8_t>(payload, session.paused ? 1 : 0);
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.phase));
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.remote.mode));
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.remote.purpose));
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.remote.ordering));
    AppendScalar<uint8_t>(payload, session.remote.include_mastered ? 1 : 0);
    AppendScalar<uint8_t>(payload, session.remote.has_more ? 1 : 0);
    AppendScalar<uint32_t>(payload, session.position);
    AppendScalar<uint32_t>(payload, session.start_index);
    AppendScalar<uint32_t>(payload, static_cast<uint32_t>(session.remote.optional_count));
    AppendScalar<uint64_t>(payload, session.remote.next_sequence);
    // [deck-scope] The session's OWN scope stamp (assigned when the session
    // was created, inherited by every advanced copy). Deliberately NOT the
    // current global generation: a stale runner-side save must fail the
    // SaveSessionRaw validation below, not get re-stamped as current.
    AppendScalar<uint32_t>(payload, session.deck_scope_generation);
    if (!AppendString(payload, session.remote.session_id, 36) ||
        !AppendString(payload, session.remote.seed, 64) ||
        !AppendString(payload, session.remote.cursor, kMaxSessionCursorBytes)) {
        return false;
    }
    AppendScalar<uint16_t>(payload, static_cast<uint16_t>(session.remote.deck_ids.size()));
    for (const wqn::StoredWordDeckId& deck_id : session.remote.deck_ids) {
        if (!AppendString(payload, deck_id.value, 36)) return false;
    }
    AppendScalar<uint16_t>(payload, static_cast<uint16_t>(session.remote.snapshot.size()));
    for (const wqn::StoredWordPackSnapshot& snapshot : session.remote.snapshot) {
        if (!AppendString(payload, snapshot.deck_id, 36)) return false;
        AppendScalar<uint64_t>(payload, snapshot.content_revision);
        AppendScalar<uint64_t>(payload, snapshot.pack_revision);
        if (!AppendString(payload, snapshot.sha256, 64)) return false;
    }
    AppendScalar<uint16_t>(payload, static_cast<uint16_t>(session.remote.items.size()));
    for (const wqn::StoredWordSessionItem& item : session.remote.items) {
        if (!AppendString(payload, item.item_id, 36) ||
            !AppendString(payload, item.deck_id, 36)) {
            return false;
        }
        AppendScalar<uint64_t>(payload, item.ordinal);
    }
    AppendScalar<uint64_t>(payload, session.remote.progress_revision);
    return payload->size() <= kMaxSessionPayloadBytes;
}

bool EncodeSession(const wqn::PersistedWordSession& session, std::vector<uint8_t>* payload)
{
    return EncodeSessionInto(session, payload);
}

bool DecodeSession(
    const std::vector<uint8_t>& payload,
    wqn::PersistedWordSession* session)
{
    return DecodeSessionPayload(payload.data(), payload.size(), session);
}

esp_err_t AtomicWrite(
    const char* primary,
    const char* temporary,
    const char* backup,
    const void* bytes,
    size_t size,
    bool preserve_backup = false)
{
    FILE* file = std::fopen(temporary, "wb");
    if (file == nullptr) return ESP_FAIL;
    const bool written = std::fwrite(bytes, 1, size, file) == size;
    const bool durable = written && std::fflush(file) == 0 && ::fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!durable || !closed) {
        std::remove(temporary);
        return ESP_FAIL;
    }
    const bool had_primary = FileExists(primary);
    if (preserve_backup) {
        if (had_primary && std::remove(primary) != 0 && errno != ENOENT) {
            std::remove(temporary);
            return ESP_FAIL;
        }
        if (std::rename(temporary, primary) != 0) {
            std::remove(temporary);
            return ESP_FAIL;
        }
        return ESP_OK;
    }
    if (had_primary) {
        if (std::remove(backup) != 0 && errno != ENOENT) {
            std::remove(temporary);
            return ESP_FAIL;
        }
        if (std::rename(primary, backup) != 0) {
            std::remove(temporary);
            return ESP_FAIL;
        }
    }
    if (std::rename(temporary, primary) != 0) {
        if (had_primary) std::rename(backup, primary);
        std::remove(temporary);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t SaveSessionRaw(
    const wqn::PersistedWordSession& session,
    bool preserve_backup = false)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    SessionPaths paths = {};
    if (!GetSessionPaths(session.remote.mode, &paths)) {
        return ESP_ERR_INVALID_ARG;
    }
    // [deck-scope] Refuse to persist a session built under a different scope.
    // A deck switch can land between a session request being queued and the
    // runner-side save executing; without this gate the stale session would
    // re-materialize on disk right after the switch wiped it.
    if (session.deck_scope_generation != wqn::GetDeckScopeGeneration()) {
        ESP_LOGW(kTag,
                 "word session save rejected: scope generation %u != committed %u",
                 static_cast<unsigned>(session.deck_scope_generation),
                 static_cast<unsigned>(wqn::GetDeckScopeGeneration()));
        return ESP_ERR_INVALID_STATE;
    }
    std::vector<uint8_t> payload;
    if (!EncodeSession(session, &payload)) return ESP_ERR_INVALID_ARG;
    SessionHeader header = {};
    header.magic = kSessionMagic;
    header.version = kSessionSchemaVersion;
    header.payload_size = static_cast<uint32_t>(payload.size());
    header.payload_crc = Crc32(payload.data(), payload.size());
    std::vector<uint8_t> file_bytes(sizeof(header) + payload.size());
    std::memcpy(file_bytes.data(), &header, sizeof(header));
    std::memcpy(file_bytes.data() + sizeof(header), payload.data(), payload.size());
    ++g_session_mutation_generation;
    return AtomicWrite(
        paths.primary,
        paths.temporary,
        paths.backup,
        file_bytes.data(),
        file_bytes.size(),
        preserve_backup);
}

// Small mutable companion to the per-mode session snapshot. Pause/resume only
// flip PersistedWordSession::paused, but rewriting the whole candidate snapshot
// (up to 500 items) to persist that one bit cost ~2-3 s on the UI thread. The
// cursor records just the flag; LoadSessionTransaction overlays it after outbox
// reconciliation, so pause/resume no longer rewrite the snapshot.
constexpr uint32_t kSessionCursorMagic = 0x57435552;  // 'WCUR'
constexpr uint16_t kSessionCursorVersion = 1;

struct SessionCursorRecord {
    uint32_t magic;
    uint16_t version;
    uint16_t paused;
    char session_id[37];
    char reserved[3];
    uint32_t crc;
};
static_assert(sizeof(SessionCursorRecord) == 52, "cursor record must be tightly packed");

// [word-session-cursor-nvs] NVS keys for the same seven modes. NVS keys are
// capped at NVS_KEY_NAME_MAX_SIZE (15 usable characters) and must be stable
// across firmware versions, because a rename orphans the stored value and the
// cursor silently falls back to the legacy file for every mode.
const char* GetSessionCursorNvsKey(wqn::protocol::word_study_v1::Mode mode)
{
    switch (mode) {
        case wqn::protocol::word_study_v1::Mode::kSequential:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_seq";
#else
            return "cur_seq";
#endif
        case wqn::protocol::word_study_v1::Mode::kRandom:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_rnd";
#else
            return "cur_rnd";
#endif
        case wqn::protocol::word_study_v1::Mode::kDictionary:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_dic";
#else
            return "cur_dic";
#endif
        case wqn::protocol::word_study_v1::Mode::kReview:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_rev";
#else
            return "cur_rev";
#endif
        case wqn::protocol::word_study_v1::Mode::kIntake:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_int";
#else
            return "cur_int";
#endif
        case wqn::protocol::word_study_v1::Mode::kShuffle:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_shf";
#else
            return "cur_shf";
#endif
        case wqn::protocol::word_study_v1::Mode::kMistakes:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            return "jcur_mis";
#else
            return "cur_mis";
#endif
    }
    return nullptr;
}

bool GetSessionCursorPaths(
    wqn::protocol::word_study_v1::Mode mode,
    SessionPaths* paths)
{
    if (paths == nullptr) return false;
    switch (mode) {
        case wqn::protocol::word_study_v1::Mode::kSequential:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjq.cur", "/storage/wjq.ctp", "/storage/wjq.cbk"};
#else
            *paths = {"/storage/wsq.cur", "/storage/wsq.ctp", "/storage/wsq.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kRandom:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjr.cur", "/storage/wjr.ctp", "/storage/wjr.cbk"};
#else
            *paths = {"/storage/wsr.cur", "/storage/wsr.ctp", "/storage/wsr.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kDictionary:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjd.cur", "/storage/wjd.ctp", "/storage/wjd.cbk"};
#else
            *paths = {"/storage/wsd.cur", "/storage/wsd.ctp", "/storage/wsd.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kReview:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjv.cur", "/storage/wjv.ctp", "/storage/wjv.cbk"};
#else
            *paths = {"/storage/wsv.cur", "/storage/wsv.ctp", "/storage/wsv.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kIntake:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wji.cur", "/storage/wji.ctp", "/storage/wji.cbk"};
#else
            *paths = {"/storage/wsi.cur", "/storage/wsi.ctp", "/storage/wsi.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kShuffle:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjh.cur", "/storage/wjh.ctp", "/storage/wjh.cbk"};
#else
            *paths = {"/storage/wsh.cur", "/storage/wsh.ctp", "/storage/wsh.cbk"};
#endif
            return true;
        case wqn::protocol::word_study_v1::Mode::kMistakes:
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            *paths = {"/storage/wjm.cur", "/storage/wjm.ctp", "/storage/wjm.cbk"};
#else
            *paths = {"/storage/wsm.cur", "/storage/wsm.ctp", "/storage/wsm.cbk"};
#endif
            return true;
    }
    return false;
}

esp_err_t WriteSessionCursor(const wqn::PersistedWordSession& session)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    // [word-session-cursor-nvs] The .cur/.ctp/.cbk paths are no longer written;
    // they are only read, and only as the one-time migration fallback below.
    // GetSessionCursorNvsKey covers the same seven modes, so it is also the
    // invalid-mode check that GetSessionCursorPaths used to be.
    const char* nvs_key = GetSessionCursorNvsKey(session.remote.mode);
    if (nvs_key == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // [deck-scope] Same guard as SaveSessionRaw: a stale pause/resume cursor
    // for an old-scope session must not be written after a deck switch.
    if (session.deck_scope_generation != wqn::GetDeckScopeGeneration()) {
        ESP_LOGW(kTag,
                 "word session cursor rejected: scope generation %u != committed %u",
                 static_cast<unsigned>(session.deck_scope_generation),
                 static_cast<unsigned>(wqn::GetDeckScopeGeneration()));
        return ESP_ERR_INVALID_STATE;
    }
    SessionCursorRecord record = {};
    record.magic = kSessionCursorMagic;
    record.version = kSessionCursorVersion;
    record.paused = session.paused ? 1 : 0;
    std::snprintf(
        record.session_id,
        sizeof(record.session_id),
        "%s",
        session.remote.session_id.c_str());
    record.crc = Crc32(&record, sizeof(record) - sizeof(record.crc));
    // [word-session-cursor-nvs] One NVS blob instead of an AtomicWrite on
    // SPIFFS. NVS uses its own entry/GC recovery protocol, not an AtomicWrite
    // backup rotation. Do not claim stronger power-loss semantics without HIL.
    // Keep the CRC for size/schema/corruption checks across firmware versions.
    return wqn::SaveWordSessionCursorNvs(nvs_key, &record, sizeof(record));
}

bool ReadSessionCursorPaused(
    wqn::protocol::word_study_v1::Mode mode,
    const std::string& session_id,
    bool* paused,
    esp_err_t* error = nullptr)
{
    if (error != nullptr) *error = ESP_OK;
    const auto reject = [error](esp_err_t code) {
        if (error != nullptr) *error = code;
        return false;
    };
    SessionPaths paths = {};
    if (paused == nullptr || !GetSessionCursorPaths(mode, &paths)) return reject(ESP_ERR_INVALID_ARG);
    const char* nvs_key = GetSessionCursorNvsKey(mode);
    if (nvs_key == nullptr) return reject(ESP_ERR_INVALID_ARG);

    // [word-session-cursor-nvs] NVS first. The legacy .cur file is still read
    // because devices that ran the SPIFFS cursor have one on disk and nothing
    // else: without this fallback the first cold boot after this change would
    // resume every paused session as unpaused. That is a one-time migration,
    // not a permanent second source -- the writer no longer touches SPIFFS, so
    // after the first successful read NVS is the only copy.
    SessionCursorRecord record = {};
    bool have_nvs_cursor = false;
    const esp_err_t loaded = wqn::LoadWordSessionCursorNvs(
        nvs_key, &record, sizeof(record), &have_nvs_cursor);
    if (loaded != ESP_OK) return reject(loaded);
    if (!have_nvs_cursor) {
        FILE* file = std::fopen(paths.primary, "rb");
        if (file == nullptr) return errno == ENOENT ? false : reject(ESP_FAIL);
        const bool read_ok =
            std::fread(&record, 1, sizeof(record), file) == sizeof(record);
        const int trailing = std::fgetc(file);
        const bool io_error = std::ferror(file) != 0;
        const bool closed = std::fclose(file) == 0;
        if (io_error || !closed) return reject(ESP_FAIL);
        if (!read_ok || trailing != EOF) return reject(ESP_ERR_INVALID_SIZE);
    }
    if (record.magic != kSessionCursorMagic ||
        record.version != kSessionCursorVersion ||
        record.paused > 1 ||
        record.session_id[sizeof(record.session_id) - 1] != '\0' ||
        Crc32(&record, sizeof(record) - sizeof(record.crc)) != record.crc) {
        return reject(ESP_ERR_INVALID_CRC);
    }
    // Reject a leftover cursor from a previous session in the same mode slot.
    if (session_id != record.session_id) return false;
    // [word-session-cursor-nvs] Validate ALL fields and the session binding
    // before migration. Otherwise a corrupt/old legacy record gets installed
    // as NVS's preferred source even though this load subsequently rejects it.
    // A failed migration may still use the valid legacy value in memory; it
    // leaves the file intact for a later retry, not a claimed durable upgrade.
    if (!have_nvs_cursor &&
        wqn::SaveWordSessionCursorNvs(nvs_key, &record, sizeof(record)) != ESP_OK) {
        ESP_LOGW(kTag, "word session cursor migration to NVS deferred");
    }
    *paused = record.paused != 0;
    return true;
}

esp_err_t LoadSessionFile(const char* path, wqn::PersistedWordSession* session,
    bool check_scope = true)
{
    if (check_scope && !wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    if (session == nullptr) return ESP_ERR_INVALID_ARG;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : errno == ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    SessionHeader header = {};
    const bool header_ok = std::fread(&header, 1, sizeof(header), file) == sizeof(header);
    const bool header_io_error = std::ferror(file) != 0 || (!header_ok && !std::feof(file));
    if (header_io_error || !header_ok || header.magic != kSessionMagic ||
        header.version != kSessionSchemaVersion ||
        header.payload_size > kMaxSessionPayloadBytes) {
        const bool closed = std::fclose(file) == 0;
        return header_io_error || !closed ? ESP_FAIL : ESP_ERR_INVALID_VERSION;
    }
    std::vector<uint8_t> payload(header.payload_size);
    const bool payload_ok = payload.empty() ||
        std::fread(payload.data(), 1, payload.size(), file) == payload.size();
    const bool unknown_payload_short_read = !payload_ok && !std::feof(file);
    const int trailing = std::fgetc(file);
    const bool read_error = std::ferror(file) != 0 || unknown_payload_short_read ||
        (trailing == EOF && !std::feof(file));
    const bool closed = std::fclose(file) == 0;
    if (read_error || !closed) return ESP_FAIL;
    if (!payload_ok || trailing != EOF || Crc32(payload.data(), payload.size()) != header.payload_crc) {
        return ESP_ERR_INVALID_CRC;
    }
    if (!DecodeSession(payload, session)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    // [deck-scope] Second line of defense behind the marker protocol: a
    // snapshot stamped under an older scope generation must not resume after
    // a deck switch (e.g. a switch replayed by boot recovery while this file
    // survived a torn clear). NOT_FOUND matches the "unused mode" contract.
    if (check_scope && session->deck_scope_generation != wqn::GetDeckScopeGeneration()) {
        ESP_LOGW(kTag,
                 "word session rejected: scope generation %u != committed %u",
                 static_cast<unsigned>(session->deck_scope_generation),
                 static_cast<unsigned>(wqn::GetDeckScopeGeneration()));
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

// [load-repair] Writes: when the primary session file is torn (a power cut
// mid-commit) and the backup is intact, this promotes the backup back to primary
// so the next read is served by one file. That is the healing of the read it
// just performed, and it has to run on the storage task that owns the file,
// which is why it lives inside the load instead of in a separate repair pass.
esp_err_t LoadSessionSlotRaw(
    wqn::protocol::word_study_v1::Mode mode,
    wqn::PersistedWordSession* session)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    SessionPaths paths = {};
    if (session == nullptr || !GetSessionPaths(mode, &paths)) {
        return ESP_ERR_INVALID_ARG;
    }
    // Only established absence or a recognized format/CRC/decode failure may
    // repair from backup. I/O, allocation, admission and unknown errors retain
    // both originals; they never authorize a destructive backup promotion.
    const auto recoverable = [](esp_err_t error) {
        return error == ESP_ERR_NOT_FOUND || error == ESP_ERR_INVALID_VERSION ||
            error == ESP_ERR_INVALID_CRC || error == ESP_ERR_INVALID_RESPONSE;
    };
    esp_err_t result = LoadSessionFile(paths.primary, session);
    if (result == ESP_OK) {
        return session->remote.mode == mode ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    if (!recoverable(result)) return result;
    const esp_err_t backup_result = LoadSessionFile(paths.backup, session);
    if (backup_result == ESP_OK) {
        if (session->remote.mode != mode) return ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW(kTag, "recovered word session from backup");
        return SaveSessionRaw(*session, true);
    }
    // A missing primary does not establish an unused slot when its backup
    // exists but is unreadable/corrupt. Propagate that failure so checkpoint
    // and compaction callers cannot skip this session as NOT_FOUND.
    if (result == ESP_ERR_NOT_FOUND) return backup_result;
    return recoverable(backup_result) ? result : backup_result;
}

esp_err_t LoadSessionRaw(
    wqn::protocol::word_study_v1::Mode mode,
    wqn::PersistedWordSession* session)
{
    return LoadSessionSlotRaw(mode, session);
}

uint32_t RecordCrc(const OutboxRecord& record)
{
    return Crc32(&record, offsetof(OutboxRecord, crc));
}

bool CopyField(char* output, size_t output_size, const std::string& value)
{
    if (value.empty()) {
        return false;
    }
    return CopyFixedText(output, output_size, value);
}

wqn::DurableWordObservation ObservationFromRecord(const OutboxRecord& record)
{
    wqn::DurableWordObservation observation;
    observation.request_id = record.request_id;
    observation.session_id = record.session_id;
    observation.sequence = record.sequence;
    observation.item_id = record.item_id;
    observation.action = static_cast<wqn::protocol::word_study_v1::ObservationAction>(record.action);
    observation.mode = static_cast<wqn::protocol::word_study_v1::Mode>(record.mode);
    observation.occurred_at = record.occurred_at;
    observation.next_position = record.next_position;
    observation.next_phase = static_cast<wqn::WordPresentationPhase>(record.next_phase);
    return observation;
}

bool SameObservation(
    const wqn::DurableWordObservation& left,
    const wqn::DurableWordObservation& right)
{
    return left.request_id == right.request_id &&
        left.session_id == right.session_id && left.sequence == right.sequence &&
        left.item_id == right.item_id && left.action == right.action &&
        left.mode == right.mode && left.occurred_at == right.occurred_at &&
        left.next_position == right.next_position && left.next_phase == right.next_phase;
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

// Encodes a park marker for `request_id`. Only the identity and the reason
// are stored; the paired kObservation record keeps the full payload.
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

#ifdef WORD_LOCAL_DESCRIPTOR_HOST_SEAM
// Host-test seam: the descriptor I/O fixture links this translation unit and
// must mint REAL v1 200B outbox facts (observation + paired suspend) rather
// than hand-rolled bytes. These wrappers expose the production builders only
// for that host build; firmware builds are byte-for-byte unaffected.
extern "C" esp_err_t WqnHostBuildObservationRecord(
    const wqn::DurableWordObservation* observation, void* record)
{
    return BuildObservationRecord(
        *observation, OutboxRecordKind::kObservation,
        static_cast<OutboxRecord*>(record));
}
extern "C" esp_err_t WqnHostBuildSuspendRecord(
    const char* request_id, wqn::OutboxSuspendReason reason, void* record)
{
    return BuildSuspendRecord(std::string(request_id), reason,
                              static_cast<OutboxRecord*>(record));
}
extern "C" size_t WqnHostOutboxRecordSize() { return sizeof(OutboxRecord); }
extern "C" void WqnHostResetWordOutboxCache()
{
    g_outbox_cache = {};
    g_outbox_cache_loaded = false;
}
#endif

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

esp_err_t ScanOutbox(OutboxScan* scan)
{
    if (scan == nullptr) return ESP_ERR_INVALID_ARG;
    esp_err_t primary_result = ScanOutboxFile(kOutboxPath, scan);
    if (primary_result == ESP_OK) return ESP_OK;
    if (primary_result == ESP_FAIL) return primary_result;
    // A protected publication may have moved the latest primary aside while
    // retaining the older, downgrade-readable backup. Prefer that latest copy.
    OutboxScan recovery;
    const esp_err_t recovery_result = ScanOutboxFile(kOutboxRecoveryPath, &recovery);
    if (recovery_result == ESP_OK) {
        recovery.backup_source = true;
        *scan = std::move(recovery);
        ESP_LOGW(kTag, "recovered word outbox from interrupted publication");
        return ESP_OK;
    }
    if (recovery_result == ESP_FAIL) return recovery_result;
    if (!FileExists(kOutboxBackupPath)) {
        if (primary_result == ESP_ERR_NOT_FOUND) {
            *scan = {};
            return ESP_OK;
        }
        return primary_result;
    }

    OutboxScan backup;
    const esp_err_t backup_result = ScanOutboxFile(kOutboxBackupPath, &backup);
    if (backup_result != ESP_OK) {
        return primary_result == ESP_ERR_NOT_FOUND ? backup_result : primary_result;
    }
    backup.backup_source = true;
    *scan = std::move(backup);
    ESP_LOGW(
        kTag,
        "recovered word outbox from backup: primary_error=%s pending=%u",
        esp_err_to_name(primary_result),
        static_cast<unsigned>(scan->pending.size()));
    return ESP_OK;
}

esp_err_t EnsureOutboxCache(OutboxScan** scan)
{
    if (scan == nullptr) return ESP_ERR_INVALID_ARG;
    if (!g_outbox_cache_loaded) {
        OutboxScan loaded;
        ESP_RETURN_ON_ERROR(
            ScanOutbox(&loaded), kTag, "load word outbox cache");
        g_outbox_cache = std::move(loaded);
        g_outbox_cache_loaded = true;
        ESP_LOGI(
            kTag,
            "word outbox cache loaded: total=%u pending=%u ack=%u orphan_ack=%u",
            static_cast<unsigned>(g_outbox_cache.total_records),
            static_cast<unsigned>(g_outbox_cache.pending.size()),
            static_cast<unsigned>(g_outbox_cache.ack_records),
            static_cast<unsigned>(g_outbox_cache.orphan_ack_records));
    }
    *scan = &g_outbox_cache;
    return ESP_OK;
}

// Live capacity is now 8192 (header). A parked observation needs two records;
// retain the EXISTING 64-record maintenance slack, independent of maintenance
// frequency. Reserve one terminal slot for EVERY pending event. Derived:
//   kOutboxMaxRecords = 2*8192 + 64   = 16448 records
//   kOutboxMaxBytes   = 16448 * 200   = 3,289,600 B (~3.14 MiB) per journal
// Compaction can briefly hold primary+backup+temp (~3x) and a full ~4 MiB pack
// also lives on the 8 MiB partition, so this byte bound is an admission cap,
// NOT a free-space guarantee. Real ENOSPC/flush/fsync/close/rename failures
// propagate (ESP_FAIL) and are retryable; no fact is evicted or deleted.
constexpr size_t kOutboxMaxRecords =
    2 * wqn::kWordObservationOutboxCapacity + 64;
constexpr size_t kOutboxMaxBytes = kOutboxMaxRecords * sizeof(OutboxRecord);

esp_err_t CheckOutboxAppendBudget(const OutboxScan& scan, bool observation)
{
    // Subtraction form avoids overflow on a legacy/corrupt counter. Terminal
    // records consume a reserved slot, so total + pending stays unchanged.
    if (scan.total_records > kOutboxMaxRecords ||
        scan.pending.size() > kOutboxMaxRecords - scan.total_records ||
        (observation && kOutboxMaxRecords - scan.total_records - scan.pending.size() < 2) ||
        (!observation && (scan.pending.empty() || scan.total_records == kOutboxMaxRecords))) {
        ESP_LOGW(kTag, "word outbox quota reached: records=%u pending=%u max_bytes=%u",
                 static_cast<unsigned>(scan.total_records),
                 static_cast<unsigned>(scan.pending.size()),
                 static_cast<unsigned>(kOutboxMaxBytes));
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

// [word-batch] One open/write/flush/sync/close for a bounded contiguous batch.
// Every record keeps the existing v1 CRC and identity. A failed call may leave
// a complete prefix plus a torn tail: callers must rescan before any retry.
constexpr size_t kOutboxAppendBatchCapacity = wqn::kWordOutboxJournalBatchCapacity;

esp_err_t AppendOutboxRecordsTo(
    const char* path,
    const OutboxRecord* records,
    size_t count,
    size_t* bytes = nullptr,
    size_t max_bytes = 0)
{
    if (bytes != nullptr) *bytes = 0;
    if (path == nullptr || records == nullptr || count == 0 ||
        count > kOutboxAppendBatchCapacity) return ESP_ERR_INVALID_ARG;
    const size_t requested_bytes = count * sizeof(OutboxRecord);
    FILE* file = std::fopen(path, "ab");
    if (file == nullptr) return ESP_FAIL;
    if (max_bytes != 0) {
        struct stat info = {};
        if (::fstat(fileno(file), &info) != 0 || info.st_size < 0) {
            std::fclose(file);
            return ESP_FAIL;
        }
        if (max_bytes < requested_bytes ||
            static_cast<uint64_t>(info.st_size) > max_bytes - requested_bytes ||
            static_cast<uint64_t>(info.st_size) % sizeof(OutboxRecord) != 0) {
            ESP_LOGW(kTag, "word outbox physical bound: bytes=%llu max_bytes=%u",
                     static_cast<unsigned long long>(info.st_size),
                     static_cast<unsigned>(max_bytes));
            return std::fclose(file) == 0 ? ESP_ERR_INVALID_SIZE : ESP_FAIL;
        }
    }
    const size_t written_bytes = std::fwrite(records, 1, requested_bytes, file);
    const bool written = written_bytes == requested_bytes;
    const bool durable = written && std::fflush(file) == 0 && ::fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (bytes != nullptr) *bytes = written_bytes;
    return durable && closed ? ESP_OK : ESP_FAIL;
}

esp_err_t AppendOutboxRecordTo(
    const char* path,
    const OutboxRecord& record,
    size_t* bytes = nullptr,
    size_t max_bytes = 0)
{
    return AppendOutboxRecordsTo(path, &record, 1, bytes, max_bytes);
}

// The rejected journal is forensic data, not another upload queue. Keep it as
// a bounded rolling file so a long run of terminal server errors cannot make
// quarantine itself the reason the durable upload head stops progressing.
esp_err_t AppendRejectedOutboxRecord(const OutboxRecord& record)
{
    size_t complete_records = 0;
    bool discarded_partial_tail = false;
    struct stat existing = {};
    if (stat(kRejectedOutboxPath, &existing) == 0 &&
        S_ISREG(existing.st_mode) && existing.st_size >= 0) {
        const size_t bytes = static_cast<size_t>(existing.st_size);
        complete_records = bytes / sizeof(OutboxRecord);
        discarded_partial_tail = bytes % sizeof(OutboxRecord) != 0;
    }
    const size_t keep_existing = std::min(
        complete_records, kRejectedOutboxCapacity - static_cast<size_t>(1));
    const size_t skip_records = complete_records - keep_existing;

    FILE* source = nullptr;
    if (keep_existing > 0) {
        source = std::fopen(kRejectedOutboxPath, "rb");
        if (source == nullptr ||
            std::fseek(
                source,
                static_cast<long>(skip_records * sizeof(OutboxRecord)),
                SEEK_SET) != 0) {
            if (source != nullptr) std::fclose(source);
            return ESP_FAIL;
        }
    }
    FILE* output = std::fopen(kRejectedOutboxTempPath, "wb");
    if (output == nullptr) {
        if (source != nullptr) std::fclose(source);
        return ESP_FAIL;
    }
    bool ok = true;
    OutboxRecord copied = {};
    for (size_t i = 0; ok && i < keep_existing; ++i) {
        ok = std::fread(&copied, 1, sizeof(copied), source) == sizeof(copied) &&
             std::fwrite(&copied, 1, sizeof(copied), output) == sizeof(copied);
    }
    if (source != nullptr) std::fclose(source);
    ok = ok && std::fwrite(&record, 1, sizeof(record), output) == sizeof(record);
    const bool durable =
        ok && std::fflush(output) == 0 && ::fsync(fileno(output)) == 0;
    const bool closed = std::fclose(output) == 0;
    if (!durable || !closed) {
        std::remove(kRejectedOutboxTempPath);
        return ESP_FAIL;
    }

    const bool had_existing = FileExists(kRejectedOutboxPath);
    if (had_existing) {
        std::remove(kRejectedOutboxBackupPath);
        if (std::rename(kRejectedOutboxPath, kRejectedOutboxBackupPath) != 0) {
            std::remove(kRejectedOutboxTempPath);
            return ESP_FAIL;
        }
    }
    if (std::rename(kRejectedOutboxTempPath, kRejectedOutboxPath) != 0) {
        if (had_existing) std::rename(kRejectedOutboxBackupPath, kRejectedOutboxPath);
        std::remove(kRejectedOutboxTempPath);
        return ESP_FAIL;
    }
    if (had_existing) std::remove(kRejectedOutboxBackupPath);
    if (skip_records > 0 || discarded_partial_tail) {
        ESP_LOGW(
            kTag,
            "word observation quarantine rolled over: discarded=%u partial_tail=%d capacity=%u",
            static_cast<unsigned>(skip_records),
            discarded_partial_tail ? 1 : 0,
            static_cast<unsigned>(kRejectedOutboxCapacity));
    }
    return ESP_OK;
}

esp_err_t AppendOutboxRecords(
    const OutboxRecord* records, size_t count,
    size_t* bytes = nullptr)
{
    const esp_err_t result = AppendOutboxRecordsTo(
        kOutboxPath, records, count, bytes, kOutboxMaxBytes);
    // A failed sync/close can still have written a whole record or a bad tail.
    // Never use pre-write counters for the next budget or idempotence check.
    if (result != ESP_OK) g_outbox_cache_loaded = false;
    return result;
}

esp_err_t AppendOutboxRecord(
    const OutboxRecord& record, size_t* bytes = nullptr)
{
    const esp_err_t result = AppendOutboxRecordTo(
        kOutboxPath, record, bytes, kOutboxMaxBytes);
    if (result != ESP_OK) g_outbox_cache_loaded = false;
    return result;
}

esp_err_t CompactOutbox(
    const std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>>& pending,
    bool preserve_backup = false,
    bool primary_authoritative = true)
{
    if (pending.size() > kOutboxMaxRecords) return ESP_ERR_INVALID_SIZE;
    FILE* file = std::fopen(kOutboxTempPath, "wb");
    if (file == nullptr) return ESP_FAIL;
    bool ok = true;
    for (const OutboxRecord& record : pending) {
        if (std::fwrite(&record, 1, sizeof(record), file) != sizeof(record)) {
            ok = false;
            break;
        }
    }
    const bool durable = ok && std::fflush(file) == 0 && ::fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!durable || !closed) {
        std::remove(kOutboxTempPath);
        return ESP_FAIL;
    }
    const bool had_primary = FileExists(kOutboxPath);
    if (primary_authoritative && had_primary &&
        std::remove(kOutboxRecoveryPath) != 0 && errno != ENOENT) {
        std::remove(kOutboxTempPath);
        return ESP_FAIL;
    }
    if (preserve_backup) {
        if (had_primary) {
            // A normal primary can be newer than the preserved backup. Keep
            // it recoverable until publication succeeds. A recovery-sourced
            // scan instead keeps its .rec/.bak and discards only the bad primary.
            const int result = primary_authoritative
                ? std::rename(kOutboxPath, kOutboxRecoveryPath)
                : std::remove(kOutboxPath);
            if (result != 0) {
                std::remove(kOutboxTempPath);
                return ESP_FAIL;
            }
        }
        if (std::rename(kOutboxTempPath, kOutboxPath) != 0) {
            std::remove(kOutboxTempPath);
            return ESP_FAIL;
        }
        if (std::remove(kOutboxRecoveryPath) != 0 && errno != ENOENT) {
            ESP_LOGW(kTag, "word outbox published; recovery copy cleanup deferred");
        }
        return ESP_OK;
    }
    if (had_primary) {
        if (std::remove(kOutboxBackupPath) != 0 && errno != ENOENT) {
            std::remove(kOutboxTempPath);
            return ESP_FAIL;
        }
        if (std::rename(kOutboxPath, kOutboxBackupPath) != 0) {
            std::remove(kOutboxTempPath);
            return ESP_FAIL;
        }
    }
    if (std::rename(kOutboxTempPath, kOutboxPath) != 0) {
        if (had_primary) std::rename(kOutboxBackupPath, kOutboxPath);
        std::remove(kOutboxTempPath);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t CompactCachedOutbox(OutboxScan* scan)
{
    if (scan == nullptr) return ESP_ERR_INVALID_ARG;
    // Suspended records are part of the durable rewrite set: compaction
    // replaces the whole journal, so dropping them here would silently
    // destroy parked payloads that still await intervention.
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>>
        rewrite;
    if (scan->suspended.size() != scan->suspended_reasons.size()) {
        return ESP_ERR_INVALID_STATE;
    }
    rewrite.reserve(scan->pending.size() + 2 * scan->suspended.size());
    rewrite.insert(
        rewrite.end(), scan->pending.begin(), scan->pending.end());
    for (size_t i = 0; i < scan->suspended.size(); ++i) {
        rewrite.push_back(scan->suspended[i]);
        OutboxRecord marker = {};
        ESP_RETURN_ON_ERROR(
            BuildSuspendRecord(
                scan->suspended[i].request_id,
                static_cast<wqn::OutboxSuspendReason>(
                    static_cast<uint8_t>(scan->suspended_reasons[i])),
                &marker),
            kTag,
            "rebuild word suspend marker");
        rewrite.push_back(marker);
    }
    const esp_err_t compacted = CompactOutbox(
        rewrite, scan->backup_source || !scan->suspended.empty(), !scan->backup_source);
    if (compacted != ESP_OK) {
        g_outbox_cache_loaded = false;
        return compacted;
    }
    scan->acknowledged.clear();
    scan->total_records = rewrite.size();
    scan->ack_records = 0;
    scan->suspend_records = scan->suspended.size();
    scan->orphan_ack_records = 0;
    scan->orphan_suspend_records = 0;
    scan->partial_tail = false;
    scan->backup_source = false;
    return ESP_OK;
}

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

bool SessionCursorOrdinal(
    const wqn::PersistedWordSession& session,
    uint32_t* ordinal)
{
    if (ordinal == nullptr) return false;
    if (session.position < session.remote.items.size()) {
        const uint64_t value = session.remote.items[session.position].ordinal;
        if (value > UINT32_MAX) return false;
        *ordinal = static_cast<uint32_t>(value);
        return true;
    }
    if (session.position == session.remote.items.size()) {
        const uint64_t value = session.remote.items.empty()
            ? 0
            : session.remote.items.back().ordinal + 1;
        if (value > UINT32_MAX) return false;
        *ordinal = static_cast<uint32_t>(value);
        return true;
    }
    return false;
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

esp_err_t CheckpointSessionFromOutbox(
    const OutboxScan& scan,
    wqn::protocol::word_study_v1::Mode mode)
{
    // All seven slots can be persisted, but avoid opening absent modes.
    const auto contains_mode = [mode](const auto& records) {
        return std::any_of(records.begin(), records.end(), [&](const OutboxRecord& record) {
            return record.mode == static_cast<uint8_t>(mode);
        });
    };
    if (!contains_mode(scan.acknowledged) && !contains_mode(scan.pending) &&
        !contains_mode(scan.suspended)) {
        return ESP_OK;
    }
    wqn::PersistedWordSession session;
    const esp_err_t load_result = LoadSessionRaw(mode, &session);
    if (load_result == ESP_ERR_NOT_FOUND) return ESP_OK;
    ESP_RETURN_ON_ERROR(load_result, kTag, "load session for outbox checkpoint");
    bool changed = false;
    ReconcileSession(scan.acknowledged, &session, &changed);
    ReconcileSession(scan.pending, &session, &changed);
    ReconcileSession(scan.suspended, &session, &changed);
    // A cursor missing from this candidate window is not a checkpoint proof.
    if (!SessionCoversRecords(scan.acknowledged, session)) {
        return ESP_ERR_INVALID_STATE;
    }
    return changed ? SaveSessionRaw(session) : ESP_OK;
}

esp_err_t CheckpointSessionsFromOutbox(const OutboxScan& scan)
{
    for (const auto mode : kPersistedSessionModes) {
        ESP_RETURN_ON_ERROR(
            CheckpointSessionFromOutbox(scan, mode), kTag,
            "checkpoint session before outbox compaction");
    }
    return ESP_OK;
}

esp_err_t MaybeCompactCachedOutbox(OutboxScan* scan)
{
    // Active suspend markers must survive every compaction, so they are not
    // reclaimable records and must not continuously retrigger maintenance.
    if (scan == nullptr || (scan->ack_records < kRuntimeCompactAckThreshold &&
                           CheckOutboxAppendBudget(*scan, true) == ESP_OK)) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(
        CheckpointSessionsFromOutbox(*scan),
        kTag,
        "checkpoint runtime word outbox");
    ESP_RETURN_ON_ERROR(
        CompactCachedOutbox(scan),
        kTag,
        "compact runtime word outbox");
    ESP_LOGI(
        kTag,
        "word outbox runtime compaction complete: pending=%u",
        static_cast<unsigned>(scan->pending.size()));
    return ESP_OK;
}

struct OutboxMaintenanceContext {
    wqn::WordOutboxMaintenanceGate maintenance_gate;
    // This caller-owned payload is touched only while its synchronous owner
    // transaction is running. No cache pointer escapes the owner between steps.
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> acknowledged;
    size_t ack_records = 0;
    size_t next_mode = 0;
    uint64_t session_generation = 0;
    uint32_t scope_generation = 0;
    int64_t deadline_us = 0;
    bool for_sleep = false;
    bool force_compact = false;
    bool started = false;
    bool done = false;
    bool deferred = false;
    bool partial_tail = false;
    bool backup_source = false;
};

esp_err_t OutboxMaintenanceStepTransaction(void* opaque)
{
    auto* context = static_cast<OutboxMaintenanceContext*>(opaque);
    if (context == nullptr) return ESP_ERR_INVALID_ARG;
    if (!wqn::IsWordDeckScopeReady()) {
        context->done = context->deferred = true;
        return ESP_OK;  // ACK facts stay durable; unknown scope cannot authorize GC.
    }
    if (context->done) return ESP_OK;
    const auto deadline_reached = [context]() {
        if (context->deadline_us <= 0 || esp_timer_get_time() < context->deadline_us) return false;
        context->done = context->deferred = true;
        ESP_LOGI(kTag, "word outbox maintenance deferred: reason=deadline step=%u",
                 static_cast<unsigned>(context->next_mode));
        return true;
    };
    if (deadline_reached()) return ESP_OK;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(EnsureOutboxCache(&scan), kTag, "load outbox maintenance step");
    if (deadline_reached()) return ESP_OK;
    if (!context->started) {
        if (!context->force_compact && (context->for_sleep
                ? scan->ack_records < kRuntimeCompactAckThreshold && !scan->partial_tail && !scan->backup_source &&
                      CheckOutboxAppendBudget(*scan, true) == ESP_OK
                : scan->ack_records < kRuntimeCompactAckThreshold &&
                      CheckOutboxAppendBudget(*scan, true) == ESP_OK)) {
            context->done = true;
            return ESP_OK;
        }
        context->acknowledged = scan->acknowledged;
        context->ack_records = scan->ack_records;
        context->session_generation = g_session_mutation_generation;
        context->scope_generation = wqn::GetDeckScopeGeneration();
        context->partial_tail = scan->partial_tail;
        context->backup_source = scan->backup_source;
        context->started = true;
    } else if (context->session_generation != g_session_mutation_generation ||
               context->scope_generation != wqn::GetDeckScopeGeneration() ||
               context->ack_records != scan->ack_records ||
               context->partial_tail != scan->partial_tail ||
               context->backup_source != scan->backup_source ||
               context->acknowledged.size() != scan->acknowledged.size() ||
               !std::equal(context->acknowledged.begin(), context->acknowledged.end(),
                           scan->acknowledged.begin(), [](const auto& left, const auto& right) {
                               return std::memcmp(&left, &right, sizeof(OutboxRecord)) == 0;
                           })) {
        // New ACKs, a changed slot/scope or another compaction invalidate the
        // proof. Keep the complete journal; the next call starts a fresh pass.
        context->done = context->deferred = true;
        ESP_LOGI(kTag, "word outbox maintenance deferred: reason=changed step=%u",
                 static_cast<unsigned>(context->next_mode));
        return ESP_OK;
    }
    if (!context->force_compact && !context->for_sleep &&
        !scan->partial_tail && !scan->backup_source &&
        CheckOutboxAppendBudget(*scan, true) == ESP_OK &&
        context->maintenance_gate.should_defer != nullptr &&
        context->maintenance_gate.should_defer(context->maintenance_gate.context)) {
        // [batch-maintenance] ACK durability precedes maintenance admission.
        // Check on the owner AFTER queue wait, before each checkpoint/reclaim;
        // new interaction must not start the remaining long VFS steps. The
        // retained journal still proves any progress already checkpointed.
        context->done = context->deferred = true;
        ESP_LOGI(kTag, "word outbox maintenance deferred: reason=interaction step=%u",
                 static_cast<unsigned>(context->next_mode));
        return ESP_OK;
    }
    if (deadline_reached()) return ESP_OK;
    constexpr size_t mode_count = sizeof(kPersistedSessionModes) / sizeof(kPersistedSessionModes[0]);
    if (context->next_mode < mode_count) {
        const auto mode = kPersistedSessionModes[context->next_mode];
        ESP_RETURN_ON_ERROR(
            CheckpointSessionFromOutbox(*scan, mode), kTag, "checkpoint outbox maintenance step");
        context->session_generation = g_session_mutation_generation;
        ++context->next_mode;
        ESP_LOGI(kTag, "word outbox maintenance checkpoint: mode=%u step=%u",
                 static_cast<unsigned>(mode), static_cast<unsigned>(context->next_mode));
        return ESP_OK;
    }
    // Foreground may have appended NEW pending/parked data between steps.
    // Rewrite the live cache, not a stale copy captured at the beginning.
    ESP_RETURN_ON_ERROR(CompactCachedOutbox(scan), kTag, "reclaim outbox maintenance step");
    context->done = true;
    ESP_LOGI(kTag, "word outbox maintenance complete: sleep=%u pending=%u suspended=%u",
             static_cast<unsigned>(context->for_sleep),
             static_cast<unsigned>(scan->pending.size()),
             static_cast<unsigned>(scan->suspended.size()));
    return ESP_OK;
}

struct LoadSessionContext {
    wqn::protocol::word_study_v1::Mode mode;
    wqn::PersistedWordSession* session;
};

// [load-repair] Ordinary replay derives the returned cursor in RAM from the durable journal;
// it need not rewrite the complete candidate snapshot. Keeping both on-disk
// inputs intact lets the next boot repeat the same reconciliation. This is not
// a promise of a write-free load: LoadSessionRaw can promote a backup, the
// paused-cursor reader can migrate legacy data, and a damaged journal still
// needs repair below. Before repair discards any acknowledged observations,
// checkpoint their progress, then compact, within the same owner transaction.
esp_err_t LoadSessionTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<LoadSessionContext*>(opaque);
    if (context == nullptr || context->session == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* session = context->session;
    const esp_err_t session_result = LoadSessionRaw(context->mode, session);
    if (session_result != ESP_OK) {
        // An unused mode has no file by design. Let the caller distinguish
        // NOT_FOUND without emitting an error-level log on every index load.
        return session_result;
    }
    const uint64_t snapshot_sequence = session->remote.next_sequence;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load word outbox");
    bool changed = false;
    ReconcileSession(scan->acknowledged, session, &changed);
    ReconcileSession(scan->pending, session, &changed);
    ReconcileSession(scan->suspended, session, &changed);
    // Do not report an older card as successfully restored when newer durable
    // progress exists but cannot be represented in this candidate window.
    if (!SessionCoversRecords(scan->acknowledged, *session) ||
        !SessionCoversRecords(scan->pending, *session) ||
        !SessionCoversRecords(scan->suspended, *session)) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool needs_repair = scan->partial_tail || scan->backup_source;
    if (needs_repair) {
        // Preserve this already-loaded mode first; checkpointing the remaining
        // represented slots below then verifies ACK coverage before reclaim.
        // Ordinary replay above still stays in RAM.
        if (changed) {
            ESP_RETURN_ON_ERROR(
                SaveSessionRaw(*session), kTag, "checkpoint loaded mode before repair");
        }
        ESP_RETURN_ON_ERROR(
            CheckpointSessionsFromOutbox(*scan),
            kTag,
            "checkpoint before word outbox repair");
        ESP_RETURN_ON_ERROR(
            CompactCachedOutbox(scan),
            kTag,
            "repair word outbox tail");
    }
    if (changed) {
        ESP_LOGI(
            kTag,
            "word session replay: mode=%u next_sequence=%llu checkpoint_deferred=%u",
            static_cast<unsigned>(context->mode),
            static_cast<unsigned long long>(session->remote.next_sequence),
            static_cast<unsigned>(!needs_repair));
    }
    // Overlay the cheap cursor. Pause/resume persist only this flag, so the
    // snapshot on disk may still read unpaused; position/phase/sequence were
    // already reconciled from the outbox above.
    bool cursor_paused = false;
    esp_err_t cursor_error = ESP_OK;
    const bool cursor_found = ReadSessionCursorPaused(
        context->mode, session->remote.session_id, &cursor_paused, &cursor_error);
    ESP_RETURN_ON_ERROR(cursor_error, kTag, "read authoritative word pause cursor");
    if (cursor_found) {
        session->paused = cursor_paused;
    }
    ESP_LOGI(
        kTag,
        "word session loaded: mode=%u next_sequence=%llu snapshot_sequence=%llu "
        "scope=%u paused=%u session=%s",
        static_cast<unsigned>(context->mode),
        static_cast<unsigned long long>(session->remote.next_sequence),
        static_cast<unsigned long long>(snapshot_sequence),
        static_cast<unsigned>(session->deck_scope_generation),
        static_cast<unsigned>(session->paused), session->remote.session_id.c_str());
    return ESP_OK;
}

bool SameEncodedSessionSnapshot(const wqn::PersistedWordSession& left,
                               const wqn::PersistedWordSession& right)
{
    // Compare the complete existing codec, not just SID/sequence or a hash.
    // A new candidate window, pinned revision or paused flag is a real change.
    std::vector<uint8_t> left_bytes, right_bytes;
    return EncodeSession(left, &left_bytes) && EncodeSession(right, &right_bytes) &&
        left_bytes == right_bytes;
}

esp_err_t SaveSessionProgressProtected(
    const wqn::PersistedWordSession& incoming,
    bool refresh_cursor)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    // The runner may have captured this candidate-page snapshot before newer
    // observations were committed and checkpointed. A late save or old retry
    // must not overwrite their only durable progress after ACK reclamation.
    if (incoming.deck_scope_generation != wqn::GetDeckScopeGeneration()) {
        return ESP_ERR_INVALID_STATE;
    }
    wqn::PersistedWordSession session = incoming;
    wqn::PersistedWordSession current;
    const esp_err_t loaded = LoadSessionRaw(session.remote.mode, &current);
    if (loaded != ESP_OK && loaded != ESP_ERR_NOT_FOUND) return loaded;
    if (loaded == ESP_OK && current.remote.session_id == session.remote.session_id &&
        current.remote.next_sequence > session.remote.next_sequence) {
        uint32_t ordinal = 0;
        if (!SessionCursorOrdinal(current, &ordinal) ||
            !SetSessionCursorOrdinal(&session, ordinal)) {
            return ESP_ERR_INVALID_STATE;
        }
        session.remote.next_sequence = current.remote.next_sequence;
        session.phase = current.phase;
    }
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load journal before word snapshot save");
    bool changed = false;
    ReconcileSession(scan->acknowledged, &session, &changed);
    ReconcileSession(scan->pending, &session, &changed);
    ReconcileSession(scan->suspended, &session, &changed);
    if (!SessionCoversRecords(scan->acknowledged, session) ||
        !SessionCoversRecords(scan->pending, session) ||
        !SessionCoversRecords(scan->suspended, session)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (loaded == ESP_OK && SameEncodedSessionSnapshot(session, current)) {
        ESP_LOGI(kTag, "word snapshot coalesced: mode=%u sequence=%llu session=%s",
            static_cast<unsigned>(session.remote.mode),
            static_cast<unsigned long long>(session.remote.next_sequence), session.remote.session_id.c_str());
    } else {
        ESP_RETURN_ON_ERROR(SaveSessionRaw(session), kTag, "save word session snapshot");
    }
    if (session.remote.next_sequence > incoming.remote.next_sequence) {
        ESP_LOGI(
            kTag,
            "word session progress merge: mode=%u incoming_sequence=%llu saved_sequence=%llu session=%s",
            static_cast<unsigned>(session.remote.mode),
            static_cast<unsigned long long>(incoming.remote.next_sequence),
            static_cast<unsigned long long>(session.remote.next_sequence),
            session.remote.session_id.c_str());
    }
    // Refresh the cursor so it always agrees with the snapshot's paused flag,
    // preventing a stale cursor from a prior session in this slot.
    return refresh_cursor ? WriteSessionCursor(session) : ESP_OK;
}

esp_err_t SaveSessionTransaction(void* context)
{
    if (context == nullptr) return ESP_ERR_INVALID_ARG;
    return SaveSessionProgressProtected(
        *static_cast<const wqn::PersistedWordSession*>(context), true);
}

esp_err_t SaveCursorTransaction(void* context)
{
    return WriteSessionCursor(
        *static_cast<const wqn::PersistedWordSession*>(context));
}

struct ClearSessionContext {
    wqn::protocol::word_study_v1::Mode mode;
};

esp_err_t ClearSessionTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady() && !wqn::IsDeckScopeCleanupOnStorageOwner())
        return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<ClearSessionContext*>(opaque);
    SessionPaths paths = {};
    if (context == nullptr || !GetSessionPaths(context->mode, &paths)) {
        return ESP_ERR_INVALID_ARG;
    }
    ++g_session_mutation_generation;
    if (std::remove(paths.primary) != 0 && errno != ENOENT) return ESP_FAIL;
    if (std::remove(paths.temporary) != 0 && errno != ENOENT) return ESP_FAIL;
    if (std::remove(paths.backup) != 0 && errno != ENOENT) return ESP_FAIL;
    SessionPaths cursor_paths = {};
    if (GetSessionCursorPaths(context->mode, &cursor_paths)) {
        // Legacy cursors remain a read fallback during migration. A failed
        // unlink is not "already absent" and must not be reported as a fully
        // successful clear, nor proceed to erasing the NVS cursor.
        for (const char* path : {cursor_paths.primary, cursor_paths.temporary,
                                 cursor_paths.backup}) {
            if (std::remove(path) != 0 && errno != ENOENT) return ESP_FAIL;
        }
    }
    // [word-session-cursor-nvs] The cursor is an NVS blob now, so removing the
    // three legacy files above is no longer what clears it. Erase the key too,
    // or every cleared session retains 4 of NVS's 504 entries (52 B blob:
    // one chunk header + two data entries + one BLOB_IDX). The
    // legacy removals stay for the one-time migration window.
    const char* cursor_key = GetSessionCursorNvsKey(context->mode);
    if (cursor_key != nullptr) {
        const esp_err_t cleared = wqn::ClearWordSessionCursorNvs(cursor_key);
        if (cleared != ESP_OK) {
            ESP_LOGW(
                kTag, "word session cursor erase failed: %s", esp_err_to_name(cleared));
            return cleared;
        }
    }
    return ESP_OK;
}

struct CommitContext {
    const wqn::DurableWordObservation* observation;
    const wqn::PersistedWordSession* advanced_session;
};

esp_err_t CommitObservationTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<CommitContext*>(opaque);
    if (context == nullptr || context->observation == nullptr ||
        context->advanced_session == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto& observation = *context->observation;
    const auto& session = *context->advanced_session;
    uint32_t session_ordinal = 0;
    if (session.remote.session_id != observation.session_id ||
        session.remote.mode != observation.mode ||
        session.remote.next_sequence != observation.sequence + 1 ||
        !SessionCursorOrdinal(session, &session_ordinal) ||
        session_ordinal != observation.next_position ||
        session.phase != observation.next_phase) {
        return ESP_ERR_INVALID_ARG;
    }
    if (session.deck_scope_generation != wqn::GetDeckScopeGeneration()) {
        return ESP_ERR_INVALID_STATE;
    }
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load outbox before word observation");
    const auto existing = std::find_if(
        scan->pending.begin(), scan->pending.end(),
        [&](const auto& value) { return observation.request_id == value.request_id; });
    if (existing != scan->pending.end()) {
        if (!SameObservation(ObservationFromRecord(*existing), observation)) {
            return ESP_ERR_INVALID_STATE;
        }
        return SaveSessionProgressProtected(session, false);
    }
    const auto acknowledged = std::find_if(
        scan->acknowledged.begin(), scan->acknowledged.end(),
        [&](const auto& value) { return observation.request_id == value.request_id; });
    if (acknowledged != scan->acknowledged.end()) {
        if (!SameObservation(ObservationFromRecord(*acknowledged), observation)) {
            return ESP_ERR_INVALID_STATE;
        }
        return SaveSessionProgressProtected(session, false);
    }
    const auto suspended = std::find_if(
        scan->suspended.begin(), scan->suspended.end(),
        [&](const auto& value) { return observation.request_id == value.request_id; });
    if (suspended != scan->suspended.end()) {
        return SameObservation(ObservationFromRecord(*suspended), observation)
            ? SaveSessionProgressProtected(session, false)
            : ESP_ERR_INVALID_STATE;
    }
    if (scan->pending.size() + scan->suspended.size() >=
        wqn::kWordObservationOutboxCapacity) {
        return ESP_ERR_NO_MEM;
    }
    if (scan->partial_tail || scan->backup_source) {
        ESP_RETURN_ON_ERROR(
            CheckpointSessionsFromOutbox(*scan),
            kTag,
            "checkpoint before append repair");
        ESP_RETURN_ON_ERROR(
            CompactCachedOutbox(scan),
            kTag,
            "repair before append");
    }
    OutboxRecord record = {};
    ESP_RETURN_ON_ERROR(
        BuildObservationRecord(observation, OutboxRecordKind::kObservation, &record),
        kTag,
        "encode word observation");
    ESP_RETURN_ON_ERROR(CheckOutboxAppendBudget(*scan, true), kTag, "word observation quota");
    ESP_RETURN_ON_ERROR(
        AppendOutboxRecord(record), kTag,
        "append word observation");
    scan->pending.push_back(record);
    ++scan->total_records;
    // Summary traces deliberately use a different prefix from the retired
    // measurement schema consumed by hil_check.py (no duration/byte fields).
    ESP_LOGD(kTag, "word observation committed: sequence=%llu mode=%u session=%s",
        static_cast<unsigned long long>(observation.sequence),
        static_cast<unsigned>(observation.mode), observation.session_id.c_str());
    // The durable record includes next_position, next_phase, and sequence.
    // LoadSessionTransaction and sleep preparation reconcile an older session
    // file from these records. Rewriting and fsyncing the complete session
    // here added ~2 seconds to every card action without increasing power-loss
    // safety.
    return ESP_OK;
}

struct CommitBatchContext {
    const std::vector<wqn::DurableWordObservation>* observations;
    const wqn::PersistedWordSession* advanced_session;
    bool maintenance_required = false;
};

esp_err_t CommitObservationBatchTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<CommitBatchContext*>(opaque);
    if (context == nullptr || context->observations == nullptr ||
        context->advanced_session == nullptr || context->observations->empty() ||
        context->observations->size() > kOutboxAppendBatchCapacity) return ESP_ERR_INVALID_ARG;
    const auto& observations = *context->observations;
    const auto& session = *context->advanced_session;
    context->maintenance_required = false;
    uint32_t ordinal = 0;
    if (session.deck_scope_generation != wqn::GetDeckScopeGeneration()) return ESP_ERR_INVALID_STATE;
    if (!SessionCursorOrdinal(session, &ordinal)) return ESP_ERR_INVALID_ARG;
    const auto& last = observations.back();
    if (last.sequence == UINT64_MAX || session.remote.next_sequence != last.sequence + 1 ||
        ordinal != last.next_position || session.phase != last.next_phase) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < observations.size(); ++i) {
        const auto& value = observations[i];
        if (value.session_id != session.remote.session_id || value.mode != session.remote.mode ||
            (i != 0 && (observations[i - 1].sequence == UINT64_MAX ||
                        value.sequence != observations[i - 1].sequence + 1))) return ESP_ERR_INVALID_ARG;
        for (size_t j = 0; j < i; ++j) {
            if (observations[j].request_id == value.request_id) return ESP_ERR_INVALID_ARG;
        }
    }
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(EnsureOutboxCache(&scan), kTag, "load outbox before batch");
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> records;
    records.reserve(observations.size());
    // Preflight the WHOLE batch before repair or append. Idempotence covers a
    // complete prefix left by a short/failed earlier flush, including ACK/park.
    for (const auto& value : observations) {
        bool exists = false;
        for (const auto* values : {&scan->pending, &scan->acknowledged, &scan->suspended}) {
            const auto found = std::find_if(values->begin(), values->end(),
                [&](const auto& record) { return value.request_id == record.request_id; });
            if (found == values->end()) continue;
            if (!SameObservation(ObservationFromRecord(*found), value)) return ESP_ERR_INVALID_STATE;
            exists = true;
        }
        OutboxRecord record = {};
        ESP_RETURN_ON_ERROR(BuildObservationRecord(value, OutboxRecordKind::kObservation, &record),
                            kTag, "encode batch observation");
        if (!exists) records.push_back(record);
    }
    if (records.empty()) return SaveSessionProgressProtected(session, false);
    if (scan->pending.size() + scan->suspended.size() > wqn::kWordObservationOutboxCapacity ||
        records.size() > wqn::kWordObservationOutboxCapacity -
                         scan->pending.size() - scan->suspended.size()) return ESP_ERR_NO_MEM;
    if (scan->partial_tail || scan->backup_source) {
        ESP_RETURN_ON_ERROR(CheckpointSessionsFromOutbox(*scan), kTag, "checkpoint batch repair");
        ESP_RETURN_ON_ERROR(CompactCachedOutbox(scan), kTag, "repair before batch");
    }
    if (CheckOutboxAppendBudget(*scan, true) != ESP_OK) {
        context->maintenance_required = true;
        return ESP_ERR_INVALID_SIZE;
    }
    if (records.size() > (kOutboxMaxRecords - scan->total_records - scan->pending.size()) / 2) {
        context->maintenance_required = true;
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_err_t appended = AppendOutboxRecords(records.data(), records.size());
    if (appended != ESP_OK) {
        context->maintenance_required = appended == ESP_ERR_INVALID_SIZE;
        return appended;
    }
    scan->pending.insert(scan->pending.end(), records.begin(), records.end());
    scan->total_records += records.size();
    ESP_LOGD(kTag, "word observation batch committed: count=%u appended=%u "
                  "first_sequence=%llu last_sequence=%llu mode=%u session=%s",
        static_cast<unsigned>(observations.size()), static_cast<unsigned>(records.size()),
        static_cast<unsigned long long>(observations.front().sequence),
        static_cast<unsigned long long>(last.sequence), static_cast<unsigned>(last.mode),
        last.session_id.c_str());
    return ESP_OK;
}

struct PeekBatchContext {
    const std::vector<std::string>* excluded;
    wqn::DurableWordObservation* observation;
};

esp_err_t PeekObservationExcludingTransaction(void* opaque)
{
    auto* context = static_cast<PeekBatchContext*>(opaque);
    if (context == nullptr || context->observation == nullptr ||
        (context->excluded != nullptr && context->excluded->size() > wqn::kWordOutboxReadExclusionCapacity))
        return ESP_ERR_INVALID_ARG;
    auto* observation = context->observation;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load word outbox");
    if (scan->partial_tail || scan->backup_source) {
        ESP_RETURN_ON_ERROR(
            CheckpointSessionsFromOutbox(*scan),
            kTag,
            "checkpoint before outbox peek repair");
        ESP_RETURN_ON_ERROR(
            CompactCachedOutbox(scan),
            kTag,
            "repair word outbox tail");
    }
    const auto pending = std::find_if(
        scan->pending.begin(), scan->pending.end(),
        [&](const OutboxRecord& candidate) {
            if (context->excluded != nullptr && std::find(
                    context->excluded->begin(), context->excluded->end(),
                    candidate.request_id) != context->excluded->end()) return false;
            return std::none_of(
                scan->suspended.begin(), scan->suspended.end(),
                [&](const OutboxRecord& parked) {
                    return std::strcmp(candidate.session_id, parked.session_id) == 0;
                });
        });
    if (pending == scan->pending.end()) return ESP_ERR_NOT_FOUND;
    *observation = ObservationFromRecord(*pending);
    return ESP_OK;
}

esp_err_t PeekObservationTransaction(void* context)
{
    PeekBatchContext batch{nullptr, static_cast<wqn::DurableWordObservation*>(context)};
    return PeekObservationExcludingTransaction(&batch);
}

struct AckBatchContext {
    const std::vector<std::string>* request_ids;
    bool maintenance_required = false;
};

esp_err_t AckObservationBatchTransaction(void* opaque)
{
    auto* context = static_cast<AckBatchContext*>(opaque);
    if (context == nullptr || context->request_ids == nullptr || context->request_ids->empty() ||
        context->request_ids->size() > kOutboxAppendBatchCapacity) return ESP_ERR_INVALID_ARG;
    context->maintenance_required = false;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(EnsureOutboxCache(&scan), kTag, "load outbox before ACK batch");
    std::vector<OutboxRecord, wqn::WordStorePsramAllocator<OutboxRecord>> records, acknowledged;
    for (const auto& request_id : *context->request_ids) {
        if (request_id.empty()) return ESP_ERR_INVALID_ARG;
        if (std::any_of(acknowledged.begin(), acknowledged.end(),
                [&](const auto& value) { return request_id == value.request_id; })) continue;
        const auto found = std::find_if(scan->pending.begin(), scan->pending.end(),
            [&](const auto& value) { return request_id == value.request_id; });
        if (found == scan->pending.end()) {
            if (std::none_of(scan->acknowledged.begin(), scan->acknowledged.end(),
                    [&](const auto& value) { return request_id == value.request_id; }))
                return ESP_ERR_NOT_FOUND;
            continue;
        }
        OutboxRecord record = {};
        ESP_RETURN_ON_ERROR(BuildObservationRecord(ObservationFromRecord(*found),
            OutboxRecordKind::kAck, &record), kTag, "encode batch ACK");
        records.push_back(record);
        acknowledged.push_back(*found);
    }
    if (records.empty()) return ESP_OK;
    if (scan->partial_tail || scan->backup_source ||
        CheckOutboxAppendBudget(*scan, false) != ESP_OK ||
        records.size() > kOutboxMaxRecords - scan->total_records) {
        context->maintenance_required = true;
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_err_t result = AppendOutboxRecords(records.data(), records.size());
    if (result != ESP_OK) {
        context->maintenance_required = result == ESP_ERR_INVALID_SIZE;
        return result;
    }
    for (const auto& value : acknowledged) {
        scan->pending.erase(std::remove_if(scan->pending.begin(), scan->pending.end(),
            [&](const auto& pending) { return std::strcmp(pending.request_id, value.request_id) == 0; }),
            scan->pending.end());
        scan->acknowledged.push_back(value);
    }
    scan->ack_records += records.size();
    scan->total_records += records.size();
    ESP_LOGD(kTag, "word ACK batch committed: count=%u", static_cast<unsigned>(records.size()));
    return ESP_OK;
}

struct QuarantineContext {
    const std::string* request_id;
    bool maintenance_required = false;
};

esp_err_t QuarantineObservationTransaction(void* opaque)
{
    auto* context = static_cast<QuarantineContext*>(opaque);
    if (context == nullptr || context->request_id == nullptr ||
        context->request_id->empty()) {
        return ESP_ERR_INVALID_ARG;
    }
    context->maintenance_required = false;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load outbox before quarantine");
    const auto pending = std::find_if(
        scan->pending.begin(), scan->pending.end(),
        [&](const auto& value) {
            return *context->request_id == value.request_id;
        });
    if (pending == scan->pending.end()) {
        return std::find_if(
                   scan->acknowledged.begin(),
                   scan->acknowledged.end(),
                   [&](const auto& value) {
                       return *context->request_id == value.request_id;
                   }) != scan->acknowledged.end()
            ? ESP_OK
            : ESP_ERR_NOT_FOUND;
    }

    if (scan->partial_tail || scan->backup_source || CheckOutboxAppendBudget(*scan, false) != ESP_OK) {
        context->maintenance_required = true;
        return ESP_ERR_INVALID_SIZE;
    }
    // Preserve the complete observation in a separate durable journal before
    // removing it from the upload head. If the ACK append fails, a retry may
    // duplicate this forensic record, but it can never lose the observation.
    const OutboxRecord rejected_record = *pending;
    ESP_RETURN_ON_ERROR(
        AppendRejectedOutboxRecord(rejected_record),
        kTag,
        "append rejected word observation");
    OutboxRecord ack_record = {};
    ESP_RETURN_ON_ERROR(
        BuildObservationRecord(
            ObservationFromRecord(rejected_record),
            OutboxRecordKind::kAck,
            &ack_record),
        kTag,
        "encode quarantined word ack");
    const esp_err_t appended = AppendOutboxRecord(ack_record);
    if (appended != ESP_OK) {
        context->maintenance_required = appended == ESP_ERR_INVALID_SIZE;
        return appended;
    }

    scan->acknowledged.push_back(rejected_record);
    scan->pending.erase(pending);
    ++scan->ack_records;
    ++scan->total_records;
    ESP_LOGW(
        kTag,
        "word observation quarantined: request=%s",
        context->request_id->c_str());
    return ESP_OK;
}

struct SuspendContext {
    const std::string* request_id;
    wqn::OutboxSuspendReason reason;
};

esp_err_t SuspendObservationTransaction(void* opaque)
{
    auto* context = static_cast<SuspendContext*>(opaque);
    if (context == nullptr || context->request_id == nullptr ||
        context->request_id->empty()) {
        return ESP_ERR_INVALID_ARG;
    }
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load outbox before suspend");
    auto pending = std::find_if(
        scan->pending.begin(),
        scan->pending.end(),
        [&](const auto& value) {
            return *context->request_id == value.request_id;
        });
    if (pending == scan->pending.end()) {
        // Idempotent: already parked (or already gone) is success, matching
        // the quarantine transaction's replay tolerance.
        return std::find_if(
                   scan->suspended.begin(),
                   scan->suspended.end(),
                   [&](const auto& value) {
                       return *context->request_id == value.request_id;
                   }) != scan->suspended.end()
                ? ESP_OK
                : ESP_ERR_NOT_FOUND;
    }

    const bool first_suspend = scan->suspended.empty();
    if (first_suspend || scan->partial_tail || scan->backup_source ||
        CheckOutboxAppendBudget(*scan, false) != ESP_OK) {
        // First park establishes a marker-free fallback with two rewrites.
        // Later parks need only one healing/reclaim pass if the source or
        // budget is invalid. Existing parked payloads keep their backup.
        ESP_RETURN_ON_ERROR(
            CheckpointSessionsFromOutbox(*scan),
            kTag,
            "checkpoint before first word suspend");
        ESP_RETURN_ON_ERROR(
            CompactCachedOutbox(scan),
            kTag,
            "prepare word suspend fallback");
        if (first_suspend) {
            ESP_RETURN_ON_ERROR(
                CompactCachedOutbox(scan),
                kTag,
                "refresh word suspend fallback");
        }
        pending = std::find_if(
            scan->pending.begin(), scan->pending.end(),
            [&](const auto& value) {
                return *context->request_id == value.request_id;
            });
        if (pending == scan->pending.end()) return ESP_ERR_NOT_FOUND;
    }

    // Park the head durably first: the marker append is fsync'd before the
    // cache mutates, so a crash mid-transaction replays the marker against
    // the still-present observation on the next scan.
    OutboxRecord suspend_record = {};
    ESP_RETURN_ON_ERROR(CheckOutboxAppendBudget(*scan, false), kTag, "word suspend quota");
    ESP_RETURN_ON_ERROR(
        BuildSuspendRecord(*context->request_id, context->reason, &suspend_record),
        kTag,
        "encode word suspend record");
    ESP_RETURN_ON_ERROR(
        AppendOutboxRecord(suspend_record),
        kTag,
        "append word suspend record");

    scan->suspended.push_back(*pending);
    scan->suspended_reasons.push_back(
        static_cast<uint16_t>(static_cast<uint8_t>(context->reason)));
    scan->pending.erase(pending);
    ++scan->total_records;
    ++scan->suspend_records;
    ESP_LOGE(
        kTag,
        "word observation parked (%s): request=%s",
        wqn::OutboxSuspendReasonName(context->reason),
        context->request_id->c_str());
    return MaybeCompactCachedOutbox(scan);
}

esp_err_t SnapshotTransaction(void* context)
{
    auto* snapshot = static_cast<wqn::WordOutboxSnapshot*>(context);
    if (snapshot == nullptr) return ESP_ERR_INVALID_ARG;
    OutboxScan* scan = nullptr;
    ESP_RETURN_ON_ERROR(
        EnsureOutboxCache(&scan), kTag, "load word outbox snapshot");
    snapshot->pending_count = scan->pending.size();
    snapshot->suspended_count = scan->suspended.size();
    snapshot->blocked_count = static_cast<size_t>(std::count_if(
        scan->pending.begin(), scan->pending.end(),
        [&](const OutboxRecord& candidate) {
            return std::any_of(
                scan->suspended.begin(), scan->suspended.end(),
                [&](const OutboxRecord& parked) {
                    return std::strcmp(candidate.session_id, parked.session_id) == 0;
                });
        }));
    snapshot->capacity = wqn::kWordObservationOutboxCapacity;
    return ESP_OK;
}

// ===========================================================================
// Local (offline) long-sequence descriptor storage.
//
// Independent per-segment file family, deliberately NOT the per-mode session
// slots: the PersistedWordSession v4 disk format is unchanged, and a descriptor
// keeps ALL <=500 candidates of its segment forever (until safe GC), even after
// the current published session snapshot advances.  Old-scope descriptors must
// remain loadable/registerable for pending upload facts, so LOAD does NOT apply
// the current deck-scope generation filter; only NEW SAVE rejects a stale gen.
// ===========================================================================
constexpr uint32_t kLocalDescriptorMagic = UINT32_C(0x534c4457);  // WDLS
constexpr uint16_t kLocalDescriptorVersion = 1;
constexpr size_t kLocalDescriptorTokenChars = 24;  // first 24 hex of UUID
constexpr size_t kLocalDescriptorMaxFiles = 32;
constexpr size_t kLocalDescriptorMaxFileBytes = 96U * 1024U;
// 32 descriptors * 96 KiB ceiling. The real 8 MiB partition also holds a pack
// and journals; this is an admission cap, not a free-space guarantee.
constexpr size_t kLocalDescriptorMaxTotalBytes =
    kLocalDescriptorMaxFiles * kLocalDescriptorMaxFileBytes;

esp_err_t PruneLocalDescriptorsImpl(const std::string& active_session_id);

// The descriptor header is serialized MANUALLY as fixed little-endian scalars
// into a byte vector (no #pragma pack, so the file's single existing
// #pragma pack(push,1) / SessionHeader boundary stays unique for the existing
// host-test section() extractors). Layout (all little-endian, no padding):
//   [0..3]   magic (u32)      [4..5]  version (u16)   [6..7]  reserved (u16)
//   [8..11]  session_size u32 [12..15] session_crc u32 [16..19] total_count u32
//   [20..56] session_uuid[37] (36 hex+hyphen + NUL)
//   [57..60] header_crc u32   (CRC32 over bytes [0..56])
constexpr size_t kLocalDescriptorHeaderBytes = 61;
constexpr size_t kLocalDescriptorCrcOffset = 57;
static_assert(kLocalDescriptorCrcOffset + 4 == kLocalDescriptorHeaderBytes,
              "descriptor header layout");

void AppendLe(std::vector<uint8_t>* out, uint64_t value, size_t width)
{
    for (size_t i = 0; i < width; ++i) {
        out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xff));
    }
}

uint64_t ReadLe(const uint8_t* bytes, size_t width)
{
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) {
        value |= static_cast<uint64_t>(bytes[i]) << (8 * i);
    }
    return value;
}

std::vector<uint8_t> EncodeLocalDescriptorHeaderBytes(
    uint32_t session_size, uint32_t session_crc, uint32_t total_count,
    const std::string& session_uuid)
{
    std::vector<uint8_t> out;
    out.reserve(kLocalDescriptorHeaderBytes);
    AppendLe(&out, kLocalDescriptorMagic, 4);
    AppendLe(&out, kLocalDescriptorVersion, 2);
    AppendLe(&out, 0, 2);  // reserved
    AppendLe(&out, session_size, 4);
    AppendLe(&out, session_crc, 4);
    AppendLe(&out, total_count, 4);
    for (size_t i = 0; i < 37; ++i) {
        out.push_back(i < session_uuid.size()
            ? static_cast<uint8_t>(session_uuid[i]) : 0);
    }
    const uint32_t crc = Crc32(out.data(), out.size());
    AppendLe(&out, crc, 4);
    return out;
}

// Basename is "/storage/wl" + 24 hex + 3-char ext = 29 (<=31 SPIFFS
// SPIFFS_OBJ_NAME_LEN-1). The short token is derived from the UUID; the FULL
// UUID lives in the header/payload and is compared on load/save.
bool DeriveLocalDescriptorPaths(
    const std::string& session_id,
    char primary[40],
    char temporary[40],
    char backup[40])
{
    if (!wqn::IsValidLocalSessionUuid(session_id)) return false;
    char token[kLocalDescriptorTokenChars + 1] = {};
    size_t out = 0;
    for (char ch : session_id) {
        if (ch == '-') continue;
        if (out >= kLocalDescriptorTokenChars) break;
        token[out++] = ch;
    }
    if (out != kLocalDescriptorTokenChars) return false;
    for (size_t i = 0; i < out; ++i) {
        if (!((token[i] >= '0' && token[i] <= '9') ||
              (token[i] >= 'a' && token[i] <= 'f') ||
              (token[i] >= 'A' && token[i] <= 'F'))) {
            return false;
        }
    }
    std::snprintf(primary, 40, "/storage/wl%s.v1", token);
    std::snprintf(temporary, 40, "/storage/wl%s.tmp", token);
    std::snprintf(backup, 40, "/storage/wl%s.bak", token);
    // Strict bound: every basename (path minus "/storage/") <= 31 chars.
    return std::strlen(primary) <= 9 + 31 &&
        std::strlen(temporary) <= 9 + 31 &&
        std::strlen(backup) <= 9 + 31;
}

// Separate, bounded cache. It never contains or replaces learning facts.
constexpr uint32_t kEligibilityMagic = UINT32_C(0x4c455157); // WQEL
constexpr size_t kEligibilityMaxBytes = 20U * 1024U;

bool EligibilityPaths(const std::string& id, char p[40], char t[40], char b[40])
{
    if (id.empty())
    {
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
        std::snprintf(p, 40, "/storage/jelig.v1");
        std::snprintf(t, 40, "/storage/jelig.tmp");
        std::snprintf(b, 40, "/storage/jelig.bak");
#else
        std::snprintf(p, 40, "/storage/welig.v1");
        std::snprintf(t, 40, "/storage/welig.tmp");
        std::snprintf(b, 40, "/storage/welig.bak");
#endif
        return true;
    }
    if (!DeriveLocalDescriptorPaths(id, p, t, b))
        return false;
    p[10] = t[10] = b[10] = 'e'; // wl -> we; full UUID is in the CRC payload.
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
    p[9] = t[9] = b[9] = 'j'; // Keep round cache pruning within one edition.
#endif
    return true;
}

bool EncodeEligibility(const wqn::LocalWordEligibility& e, std::vector<uint8_t>* bytes)
{
    if ((!e.round_id.empty() && !wqn::IsValidLocalSessionUuid(e.round_id)) ||
        (!e.scope_deck_id.empty() && !wqn::IsValidLocalSessionUuid(e.scope_deck_id)) ||
        e.actor_binding.size() != 64 || e.item_ids_sha256.size() != 64 ||
        e.progress_revision > wqn::protocol::v3::kMaxSafeJsonInteger || e.mastered_bitmap.empty() ||
        e.mastered_bitmap.size() > 10000 || e.snapshot.empty() || e.snapshot.size() > 32)
        return false;
    const auto hex = [](const std::string& v)
    {
        return std::all_of(v.begin(), v.end(),
                           [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    if (!hex(e.actor_binding) || !hex(e.item_ids_sha256) ||
        !std::all_of(e.mastered_bitmap.begin(), e.mastered_bitmap.end(),
                     [](char c) { return c == '0' || c == '1'; }))
        return false;
    std::vector<uint8_t> payload;
    AppendScalar<uint32_t>(&payload, e.deck_scope_generation);
    AppendScalar<uint64_t>(&payload, e.progress_revision);
    if (!AppendString(&payload, e.round_id, 36) || !AppendString(&payload, e.scope_deck_id, 36) ||
        !AppendString(&payload, e.actor_binding, 64) ||
        !AppendString(&payload, e.item_ids_sha256, 64) ||
        !AppendString(&payload, e.mastered_bitmap, 10000))
        return false;
    AppendScalar<uint16_t>(&payload, static_cast<uint16_t>(e.snapshot.size()));
    for (size_t i = 0; i < e.snapshot.size(); ++i)
    {
        const auto& pin = e.snapshot[i];
        if (std::memchr(pin.deck_id, 0, sizeof(pin.deck_id)) != pin.deck_id + 36 ||
            std::memchr(pin.sha256, 0, sizeof(pin.sha256)) != pin.sha256 + 64 ||
            !wqn::IsValidLocalSessionUuid(pin.deck_id) || !hex(pin.sha256) ||
            pin.pack_revision == 0 || pin.pack_revision > wqn::protocol::v3::kMaxSafeJsonInteger ||
            pin.content_revision > wqn::protocol::v3::kMaxSafeJsonInteger)
            return false;
        for (size_t j = 0; j < i; ++j)
            if (std::strcmp(pin.deck_id, e.snapshot[j].deck_id) == 0)
                return false;
        if (!AppendString(&payload, pin.deck_id, 36) || !AppendString(&payload, pin.sha256, 64))
            return false;
        AppendScalar<uint64_t>(&payload, pin.content_revision);
        AppendScalar<uint64_t>(&payload, pin.pack_revision);
    }
    bytes->clear();
    AppendScalar<uint32_t>(bytes, kEligibilityMagic);
    AppendScalar<uint16_t>(bytes, 1);
    AppendScalar<uint16_t>(bytes, 0);
    AppendScalar<uint32_t>(bytes, static_cast<uint32_t>(payload.size()));
    AppendScalar<uint32_t>(bytes, Crc32(payload.data(), payload.size()));
    bytes->insert(bytes->end(), payload.begin(), payload.end());
    return bytes->size() <= kEligibilityMaxBytes;
}

esp_err_t ReadEligibilityFile(const char* path, const std::string& id,
                              wqn::LocalWordEligibility* out)
{
    FILE* f = std::fopen(path, "rb");
    if (!f)
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    std::vector<uint8_t> bytes;
    uint8_t buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    {
        if (bytes.size() + n > kEligibilityMaxBytes)
        {
            std::fclose(f);
            return ESP_ERR_INVALID_SIZE;
        }
        bytes.insert(bytes.end(), buf, buf + n);
    }
    const bool failed = std::ferror(f) != 0;
    const bool closed = std::fclose(f) == 0;
    if (failed || !closed)
        return ESP_FAIL;
    if (bytes.size() < 16 || ReadLe(bytes.data(), 4) != kEligibilityMagic ||
        ReadLe(bytes.data() + 4, 2) != 1 || ReadLe(bytes.data() + 6, 2) != 0 ||
        ReadLe(bytes.data() + 8, 4) != bytes.size() - 16 ||
        ReadLe(bytes.data() + 12, 4) != Crc32(bytes.data() + 16, bytes.size() - 16))
        return ESP_ERR_INVALID_CRC;
    PayloadReader reader(bytes.data() + 16, bytes.size() - 16);
    wqn::LocalWordEligibility e;
    uint16_t count = 0;
    if (!reader.Scalar(&e.deck_scope_generation) || !reader.Scalar(&e.progress_revision) ||
        !reader.String(&e.round_id, 36) || e.round_id != id ||
        !reader.String(&e.scope_deck_id, 36) || !reader.String(&e.actor_binding, 64) ||
        !reader.String(&e.item_ids_sha256, 64) || !reader.String(&e.mastered_bitmap, 10000) ||
        !reader.Scalar(&count) || count > 32)
        return ESP_ERR_INVALID_RESPONSE;
    for (size_t i = 0; i < count; ++i)
    {
        wqn::StoredWordPackSnapshot pin;
        std::string deck, sha;
        if (!reader.String(&deck, 36) || !reader.String(&sha, 64) ||
            !CopyFixedText(pin.deck_id, sizeof(pin.deck_id), deck) ||
            !CopyFixedText(pin.sha256, sizeof(pin.sha256), sha) ||
            !reader.Scalar(&pin.content_revision) || !reader.Scalar(&pin.pack_revision))
            return ESP_ERR_INVALID_RESPONSE;
        e.snapshot.push_back(pin);
    }
    std::vector<uint8_t> canonical;
    if (!reader.finished() || !EncodeEligibility(e, &canonical) || canonical != bytes)
        return ESP_ERR_INVALID_RESPONSE;
    *out = std::move(e);
    return ESP_OK;
}

esp_err_t ReadEligibilityRaw(const std::string& id, wqn::LocalWordEligibility* out)
{
    char p[40], t[40], b[40];
    if (!EligibilityPaths(id, p, t, b))
        return ESP_ERR_INVALID_ARG;
    const auto primary = ReadEligibilityFile(p, id, out);
    if (primary == ESP_OK || primary == ESP_FAIL)
        return primary;
    const auto backup = ReadEligibilityFile(b, id, out);
    if (backup == ESP_OK || backup == ESP_FAIL)
        return backup;
    return primary == ESP_ERR_NOT_FOUND ? backup : primary;
}

esp_err_t WriteEligibilityRaw(const wqn::LocalWordEligibility& e)
{
    if (!wqn::IsWordDeckScopeReady() ||
        e.deck_scope_generation != wqn::GetDeckScopeGeneration())
        return ESP_ERR_INVALID_STATE;
    std::vector<uint8_t> bytes;
    if (!EncodeEligibility(e, &bytes))
        return ESP_ERR_INVALID_ARG;
    char p[40], t[40], b[40];
    if (!EligibilityPaths(e.round_id, p, t, b))
        return ESP_ERR_INVALID_ARG;
    if (!e.round_id.empty())
    {
        wqn::LocalWordEligibility existing;
        auto old = ReadEligibilityRaw(e.round_id, &existing);
        if (old == ESP_OK)
        {
            std::vector<uint8_t> prior;
            return EncodeEligibility(existing, &prior) && prior == bytes ? ESP_OK
                                                                         : ESP_ERR_INVALID_STATE;
        }
        if (old != ESP_ERR_NOT_FOUND)
            return old;
        // Only the current shuffle slot can need a round bitmap. Descriptors
        // already preserve every upload candidate; pending facts need no cache.
        wqn::PersistedWordSession active;
        auto loaded = LoadSessionSlotRaw(wqn::protocol::word_study_v1::Mode::kShuffle, &active);
        if (loaded != ESP_OK && loaded != ESP_ERR_NOT_FOUND)
            return loaded;
        char keep[40] = {}, kt[40], kb[40], keep_backup[40] = {};
        if (loaded == ESP_OK && wqn::IsValidLocalSessionUuid(active.remote.seed))
            EligibilityPaths(active.remote.seed, keep, kt, kb);
        SessionPaths paths;
        if (!GetSessionPaths(wqn::protocol::word_study_v1::Mode::kShuffle, &paths))
            return ESP_ERR_INVALID_ARG;
        wqn::PersistedWordSession backup_session;
        if (LoadSessionFile(paths.backup, &backup_session, false) == ESP_OK &&
            wqn::IsValidLocalSessionUuid(backup_session.remote.seed))
            EligibilityPaths(backup_session.remote.seed, keep_backup, kt, kb);
        DIR* dir = opendir("/storage");
        if (!dir)
            return ESP_FAIL;
        std::vector<std::string> stems;
        bool failed = false;
        for (;;)
        {
            errno = 0;
            auto* entry = readdir(dir);
            if (!entry)
            {
                failed = errno != 0;
                break;
            }
            std::string name(entry->d_name);
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
            if (name.size() != 29 || name.compare(0, 2, "je") != 0 || name.substr(26) != ".v1")
#else
            if (name.size() != 29 || name.compare(0, 2, "we") != 0 || name.substr(26) != ".v1")
#endif
                continue;
            std::string path = "/storage/" + name;
            if (!std::all_of(name.begin() + 2, name.begin() + 26,
                             [](char c) {
                                 return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                        (c >= 'A' && c <= 'F');
                             }))
                continue;
            if (path != keep && path != keep_backup && path != p)
                stems.push_back(path.substr(0, path.size() - 3));
            if (stems.size() > 32)
            {
                failed = true;
                break;
            }
        }
        if (closedir(dir) != 0 || failed)
            return ESP_FAIL;
        for (const auto& stem : stems)
        {
            // Unknown/corrupt cache families are evidence, not deletion proof.
            FILE* f = std::fopen((stem + ".v1").c_str(), "rb");
            if (!f)
                return ESP_FAIL;
            uint8_t prefix[66];
            const bool read = std::fread(prefix, 1, sizeof(prefix), f) == sizeof(prefix);
            const bool closed = std::fclose(f) == 0;
            if (!read || !closed || ReadLe(prefix + 28, 2) != 36)
                return ESP_FAIL;
            const std::string id(reinterpret_cast<const char*>(prefix + 30), 36);
            wqn::LocalWordEligibility proof;
            char canonical[40], unused_t[40], unused_b[40];
            if (!EligibilityPaths(id, canonical, unused_t, unused_b) ||
                std::string(canonical) != stem + ".v1" ||
                ReadEligibilityFile(canonical, id, &proof) != ESP_OK)
                return ESP_FAIL;
            for (const char* ext : {".v1", ".bak", ".tmp"})
                if (std::remove((stem + ext).c_str()) != 0 && errno != ENOENT)
                    return ESP_FAIL;
        }
    }
    return AtomicWrite(p, t, b, bytes.data(), bytes.size());
}

// Full descriptor validation shared by save and load.  Independent of I/O so a
// corrupt/oversized/duplicate descriptor can never be published or recovered.
template<class Descriptor>
bool LocalDescriptorSemanticsValid(const Descriptor& descriptor)
{
    const auto& s = descriptor.session;
    const auto& r = s.remote;
    using namespace wqn::protocol::word_study_v1;
    const auto seed=wqn::storage_codec::View(r.seed);
    const auto uuid = [](const char* v) {
        return v[36] == '\0' && std::memchr(v, '\0', 36) == nullptr &&
            wqn::protocol::outbox::values::Uuid(std::string_view(v,36));
    };
    if (!s.active || s.paused || s.position != 0 ||
        s.phase != wqn::WordPresentationPhase::kFront ||
        !((r.mode == Mode::kSequential && r.ordering == Ordering::kSequential && r.include_mastered) ||
          (r.mode == Mode::kShuffle && r.ordering == Ordering::kPureRandomV1 && !r.include_mastered)) || r.purpose != Purpose::kStudy ||
        r.next_sequence != 0 || r.progress_revision > wqn::protocol::v3::kMaxSafeJsonInteger || r.has_more ||
        !r.cursor.empty() || r.optional_count < 1 || r.optional_count > 500 ||
        r.seed.empty() || r.seed.size() > 64 ||
        !std::all_of(seed.begin(), seed.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_';
        }) || !wqn::protocol::outbox::values::Uuid(wqn::storage_codec::View(r.session_id)) ||
        descriptor.total_count > 10000 || descriptor.total_count <= s.start_index ||
        r.items.empty() || r.items.size() > kMaxSessionItems ||
        r.items.size() > descriptor.total_count - s.start_index ||
        r.deck_ids.empty() || r.deck_ids.size() > kMaxDecks ||
        r.deck_ids.size() != r.snapshot.size() ||
        !wqn::storage_codec::Complete(r.items) || !wqn::storage_codec::Complete(r.deck_ids) ||
        !wqn::storage_codec::Complete(r.snapshot)) return false;
    for (size_t i = 0; i < r.deck_ids.size(); ++i) {
        const auto& snap = r.snapshot[i];
        if (!uuid(r.deck_ids[i].value) || !uuid(snap.deck_id) ||
            std::strcmp(r.deck_ids[i].value, snap.deck_id) != 0 ||
            snap.sha256[64] != '\0' || snap.pack_revision == 0 ||
            snap.pack_revision > wqn::protocol::v3::kMaxSafeJsonInteger ||
            snap.content_revision > wqn::protocol::v3::kMaxSafeJsonInteger) return false;
        for (size_t c = 0; c < 64; ++c) {
            const char ch = snap.sha256[c];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
        }
        for (size_t j = 0; j < i; ++j)
            if (std::strcmp(r.deck_ids[i].value, r.deck_ids[j].value) == 0) return false;
    }
    for (size_t i = 0; i < r.items.size(); ++i) {
        const auto& item = r.items[i];
        if (item.ordinal != i || !uuid(item.item_id) || !uuid(item.deck_id) ||
            std::none_of(r.deck_ids.begin(), r.deck_ids.end(), [&](const auto& d) {
                return std::strcmp(d.value, item.deck_id) == 0;
            })) return false;
        for (size_t j = 0; j < i; ++j)
            if (std::strcmp(item.item_id, r.items[j].item_id) == 0) return false;
    }
    return true;
}

// Encode descriptor = manual header bytes + EncodeSession(payload).
// Reuses the EXISTING EncodeSession / Crc32; no new session disk format.
esp_err_t EncodeLocalDescriptor(
    const wqn::LocalWordSessionDescriptor& descriptor,
    std::vector<uint8_t>* bytes)
{
    if (bytes == nullptr) return ESP_ERR_INVALID_ARG;
    std::vector<uint8_t> payload;
    if (!EncodeSession(descriptor.session, &payload)) return ESP_ERR_INVALID_ARG;
    const std::vector<uint8_t> header = EncodeLocalDescriptorHeaderBytes(
        static_cast<uint32_t>(payload.size()),
        Crc32(payload.data(), payload.size()),
        descriptor.total_count,
        descriptor.session.remote.session_id);
    bytes->clear();
    bytes->reserve(header.size() + payload.size());
    bytes->insert(bytes->end(), header.begin(), header.end());
    bytes->insert(bytes->end(), payload.begin(), payload.end());
    if (bytes->size() > kLocalDescriptorMaxFileBytes) return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}

// Decode helper: parse a manual header out of a byte buffer.
struct LocalDescriptorFields {
    uint32_t session_size = 0;
    uint32_t session_crc = 0;
    uint32_t total_count = 0;
    std::string session_uuid;
};

esp_err_t ParseLocalDescriptorHeader(
    const uint8_t* data, size_t size, LocalDescriptorFields* fields)
{
    if (fields == nullptr || data == nullptr) return ESP_ERR_INVALID_ARG;
    if (size < kLocalDescriptorHeaderBytes) return ESP_ERR_INVALID_SIZE;
    if (ReadLe(data, 4) != kLocalDescriptorMagic ||
        ReadLe(data + 4, 2) != kLocalDescriptorVersion ||
        ReadLe(data + 6, 2) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t crc = static_cast<uint32_t>(
        ReadLe(data + kLocalDescriptorCrcOffset, 4));
    if (Crc32(data, kLocalDescriptorCrcOffset) != crc) {
        return ESP_ERR_INVALID_CRC;
    }
    fields->session_size = static_cast<uint32_t>(ReadLe(data + 8, 4));
    fields->session_crc = static_cast<uint32_t>(ReadLe(data + 12, 4));
    fields->total_count = static_cast<uint32_t>(ReadLe(data + 16, 4));
    // Bounded fixed 37-byte field: must be NUL-terminated within it.
    const char* uuid = reinterpret_cast<const char*>(data + 20);
    size_t len = 0;
    while (len < 37 && uuid[len] != '\0') ++len;
    if (len != 36) return ESP_ERR_INVALID_STATE;
    fields->session_uuid.assign(uuid, len);
    return ESP_OK;
}

esp_err_t DecodeLocalDescriptor(
    const std::vector<uint8_t>& bytes,
    const std::string& expected_session_id,
    wqn::LocalWordSessionDescriptor* out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    if (bytes.size() < kLocalDescriptorHeaderBytes) return ESP_ERR_INVALID_SIZE;
    if (bytes.size() > kLocalDescriptorMaxFileBytes) return ESP_ERR_NOT_SUPPORTED;
    LocalDescriptorFields header;
    esp_err_t parsed = ParseLocalDescriptorHeader(bytes.data(), bytes.size(),
                                                  &header);
    if (parsed != ESP_OK) return parsed;
    // Full UUID in the header must equal BOTH the requested id and the encoded
    // session's id (path-collision / mislabeled-file defence).
    if (!wqn::IsValidLocalSessionUuid(header.session_uuid) ||
        header.session_uuid != expected_session_id) {
        return ESP_ERR_INVALID_STATE;
    }
    if (header.session_size > kMaxSessionPayloadBytes ||
        kLocalDescriptorHeaderBytes + header.session_size != bytes.size()) {
        return ESP_ERR_INVALID_SIZE;  // known framing length, no trailing bytes
    }
    std::vector<uint8_t> payload(
        bytes.begin() + kLocalDescriptorHeaderBytes, bytes.end());
    if (Crc32(payload.data(), payload.size()) != header.session_crc) {
        return ESP_ERR_INVALID_CRC;
    }
    wqn::PersistedWordSession session;
    if (!DecodeSession(payload, &session)) return ESP_ERR_INVALID_STATE;
    wqn::storage_codec::Comparator canonical(payload.data(),payload.size());
    if (!EncodeSessionInto(session,&canonical) || !canonical.matches()) return ESP_ERR_INVALID_STATE;
    if (!wqn::IsValidLocalSessionUuid(session.remote.session_id) ||
        session.remote.session_id != expected_session_id ||
        session.remote.session_id != header.session_uuid) {
        return ESP_ERR_INVALID_STATE;
    }
    wqn::LocalWordSessionDescriptor descriptor;
    descriptor.session = std::move(session);
    descriptor.total_count = header.total_count;
    if (!LocalDescriptorSemanticsValid(descriptor)) {
        return ESP_ERR_INVALID_STATE;
    }
    *out = std::move(descriptor);
    return ESP_OK;
}

// Read one descriptor file (primary or backup). NEVER a .tmp.  Distinguishes
// NOT_FOUND (ENOENT) from corrupt/IO errors so an unknown failure is not
// reinterpreted as a deletable/missing proof.
esp_err_t ReadLocalDescriptorFile(
    const char* path,
    const std::string& expected_session_id,
    wqn::LocalWordSessionDescriptor* out,
    std::vector<uint8_t>* raw)
{
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    std::vector<uint8_t> bytes;
    uint8_t buffer[512];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
        if (bytes.size() + read > kLocalDescriptorMaxFileBytes) {
            std::fclose(file);
            return ESP_ERR_NOT_SUPPORTED;  // unknown complete material is held
        }
        bytes.insert(bytes.end(), buffer, buffer + read);
    }
    const bool io_error = std::ferror(file) != 0;
    const bool at_eof = std::feof(file) != 0;
    const bool closed = std::fclose(file) == 0;
    if (io_error || !at_eof || !closed) return ESP_FAIL;  // unknown IO -> conservative
    if (raw != nullptr) *raw = bytes;
    return DecodeLocalDescriptor(bytes, expected_session_id, out);
}

esp_err_t ReadLocalDescriptorFamily(
    const std::string& id, wqn::LocalWordSessionDescriptor* out,
    std::vector<uint8_t>* raw = nullptr)
{
    char p[40] = {}, t[40] = {}, b[40] = {};
    if (!DeriveLocalDescriptorPaths(id, p, t, b)) return ESP_ERR_INVALID_ARG;
    const esp_err_t primary = ReadLocalDescriptorFile(p, id, out, raw);
    if (primary == ESP_OK) return ESP_OK;
    // Explicit full-SID loads may recover only known absence/framing/CRC
    // corruption. An unknown primary cannot authorize an older backup.
    if (primary != ESP_ERR_NOT_FOUND && primary != ESP_ERR_INVALID_SIZE &&
        primary != ESP_ERR_INVALID_CRC) return primary;
    const esp_err_t backup = ReadLocalDescriptorFile(b, id, out, raw);
    if (backup == ESP_OK) return ESP_OK;
    if (primary != ESP_ERR_NOT_FOUND) return primary;
    if (backup != ESP_ERR_NOT_FOUND) return backup;
    struct stat st = {};
    if (stat(t, &st) == 0) return ESP_ERR_INVALID_RESPONSE;
    return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

// Read ONLY the full session UUID from a descriptor's header (bounded, with
// CRC check).  Used by GC / collect to identify a family without decoding the
// whole session.  An unreadable header is an unknown fact -> ESP_FAIL.
esp_err_t ReadLocalDescriptorSessionId(const char* path, std::string* session_id)
{
    if (session_id == nullptr) return ESP_ERR_INVALID_ARG;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    uint8_t header[kLocalDescriptorHeaderBytes] = {};
    const bool header_ok =
        std::fread(header, 1, sizeof(header), file) == sizeof(header);
    const bool io_error = std::ferror(file) != 0;
    const bool closed = std::fclose(file) == 0;
    if (!header_ok || io_error || !closed) return ESP_FAIL;
    LocalDescriptorFields fields;
    esp_err_t parsed = ParseLocalDescriptorHeader(
        header, sizeof(header), &fields);
    if (parsed != ESP_OK) return parsed;
    if (!wqn::IsValidLocalSessionUuid(fields.session_uuid)) return ESP_FAIL;
    *session_id = fields.session_uuid;
    return ESP_OK;
}

// Enumerate existing descriptor families by scanning the /storage dir for the
// "wl" + 24hex + ".v1" primary pattern.  Read-only; returns the primary paths.
esp_err_t ListLocalDescriptorPrimaries(
    std::vector<std::string, wqn::WordStorePsramAllocator<std::string>>* out)
{
    out->clear();
    DIR* dir = opendir("/storage");
    if (dir == nullptr) return ESP_FAIL;
    esp_err_t result = ESP_OK;
    for (;;) {
        errno = 0;
        const auto* entry = readdir(dir);
        if (entry == nullptr) { if (errno != 0) result = ESP_FAIL; break; }
        const std::string name(entry->d_name);
        if (name.size() < 29 || name.compare(0, 2, "wl") != 0) continue;
        const std::string ext = name.substr(26);
        if (ext != ".v1" && ext != ".bak" && ext != ".tmp") continue;
        if (!std::all_of(name.begin() + 2, name.begin() + 26, [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                (c >= 'A' && c <= 'F');
        })) continue;
        const std::string canonical = "/storage/" + name.substr(0, 26) + ".v1";
        if (std::find(out->begin(), out->end(), canonical) == out->end()) {
            out->push_back(canonical);
            if (out->size() > kLocalDescriptorMaxFiles + 1) { result = ESP_ERR_INVALID_SIZE; break; }
        }
    }
    if (closedir(dir) != 0) result = ESP_FAIL;
    return result;
}

esp_err_t ReadCanonicalLocalFamily(const std::string& canonical,
    wqn::LocalWordSessionDescriptor* out)
{
    const std::string backup = canonical.substr(0, canonical.size() - 3) + ".bak";
    std::string id;
    esp_err_t result = ReadLocalDescriptorSessionId(canonical.c_str(), &id);
    // GC/pin collection has no independently supplied full SID. A corrupt or
    // unreadable primary header cannot be identified by a colliding backup.
    // Explicit SID loads above still support known-corrupt primary recovery.
    if (result == ESP_ERR_NOT_FOUND) result = ReadLocalDescriptorSessionId(backup.c_str(), &id);
    if (result != ESP_OK) return result;
    char p[40] = {}, t[40] = {}, b[40] = {};
    if (!DeriveLocalDescriptorPaths(id, p, t, b) || canonical != p)
        return ESP_ERR_INVALID_RESPONSE;
    return ReadLocalDescriptorFamily(id, out);
}

esp_err_t LocalFamiliesBytes(
    const std::vector<std::string, wqn::WordStorePsramAllocator<std::string>>& paths,
    size_t* bytes)
{
    *bytes = 0;
    for (const auto& canonical : paths) {
        const std::string stem = canonical.substr(0, canonical.size() - 3);
        for (const char* ext : {".v1", ".bak", ".tmp"}) {
            struct stat st = {};
            if (stat((stem + ext).c_str(), &st) != 0) {
                if (errno == ENOENT) continue;
                return ESP_FAIL;
            }
            if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
                st.st_size > static_cast<off_t>(kLocalDescriptorMaxFileBytes))
                return ESP_ERR_INVALID_SIZE;
            *bytes += static_cast<size_t>(st.st_size);
        }
    }
    return ESP_OK;
}



// Proof: does any durable outbox fact (pending / suspended / blocked-pending /
// acknowledged) still reference this session_id? The caller supplies a FRESH
// OutboxScan read from real disk via ScanOutbox (NOT the resident cache: a slot
// written directly by the sync worker after the cache was first loaded would be
// invisible there). A read error is NOT proof of "no reference" -- the caller
// refuses to clean anything when ScanOutbox fails.
// Destructive GC acts on a shortened filename family. A different full SID
// sharing that exact (case-preserving) token must protect the same files.
bool LocalDescriptorSameFamily(std::string_view a,std::string_view b)
{
    if (!wqn::protocol::outbox::values::Uuid(a) || !wqn::protocol::outbox::values::Uuid(b)) return false;
    size_t hex=0;
    for (size_t i=0;i<a.size();++i) {
        if (a[i]=='-') continue;
        if (a[i]!=b[i]) return false;
        if (++hex==kLocalDescriptorTokenChars) return true;
    }
    return false;
}
esp_err_t LocalDescriptorHasOutboxReference(
    const OutboxScan& scan,
    const std::string& session_id,
    bool* referenced,
    bool* scan_ok)
{
    if (referenced == nullptr || scan_ok == nullptr) return ESP_ERR_INVALID_ARG;
    *referenced = true;   // conservative default
    *scan_ok = false;
    bool unknown=false;
    const auto references = [&](const OutboxRecord& record) {
        const auto id=wqn::storage_codec::View(record.session_id);
        if (!wqn::protocol::outbox::values::Uuid(id)) { unknown=true;return true; }
        return LocalDescriptorSameFamily(id,session_id);
    };
    bool found =
        std::any_of(scan.pending.begin(), scan.pending.end(), references) ||
        std::any_of(scan.suspended.begin(), scan.suspended.end(), references) ||
        std::any_of(scan.acknowledged.begin(), scan.acknowledged.end(), references);
    // blocked pending = pending in a session that also has suspended records.
    if (!found) {
        for (const OutboxRecord& pending : scan.pending) {
            const bool blocked = std::any_of(
                scan.suspended.begin(), scan.suspended.end(),
                [&](const OutboxRecord& parked) {
                    return std::strcmp(pending.session_id,
                                       parked.session_id) == 0;
                });
            if (blocked && references(pending)) { found = true; break; }
        }
    }
    if (unknown) return ESP_ERR_INVALID_STATE;
    *referenced = found;
    *scan_ok = true;
    return ESP_OK;
}

// Proof: is this session_id one of the resumable/active per-mode session slots?
// LoadSessionRaw applies its own scope-gen filter; for GC we only need the
// session_id, so read the slot WITHOUT that filter via a raw file decode.
esp_err_t LocalDescriptorIsResumableSlot(
    const std::string& session_id, bool* resumable, bool* slots_ok)
{
    *resumable = true;
    *slots_ok = false;
    for (const bool japanese : {false, true}) {
        for (const auto mode : kPersistedSessionModes) {
            SessionPaths paths = {};
            if (!GetSessionPaths(mode, &paths, japanese)) return ESP_ERR_INVALID_ARG;
            wqn::PersistedWordSession parsed;
            esp_err_t result = LoadSessionFile(paths.primary, &parsed, false);
            if (result == ESP_ERR_NOT_FOUND) result = LoadSessionFile(paths.backup, &parsed, false);
            if (result == ESP_ERR_NOT_FOUND) continue;
            if (result != ESP_OK) return result;
            // Completed current slots carry the hand-off cursor until their
            // successor is durably published; active=false does not authorize GC.
            if (!parsed.remote.session_id.empty() &&
                !wqn::protocol::outbox::values::Uuid(wqn::storage_codec::View(parsed.remote.session_id))) return ESP_ERR_INVALID_STATE;
            if (LocalDescriptorSameFamily(parsed.remote.session_id,session_id)) { *slots_ok = true; return ESP_OK; }
        }
    }
    *resumable = false;
    *slots_ok = true;
    return ESP_OK;
}

struct SaveLocalDescriptorContext {
    const wqn::LocalWordSessionDescriptor* descriptor;
    esp_err_t result;
};

esp_err_t SaveLocalDescriptorTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<SaveLocalDescriptorContext*>(opaque);
    if (context == nullptr || context->descriptor == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const wqn::LocalWordSessionDescriptor& descriptor = *context->descriptor;
    // NEW SAVE: reject a stale deck-scope generation (old-scope descriptors
    // remain LOADable, but must not be minted after a scope switch).
    if (descriptor.session.deck_scope_generation !=
        wqn::GetDeckScopeGeneration()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!LocalDescriptorSemanticsValid(descriptor)) return ESP_ERR_INVALID_ARG;
    char primary[40] = {}, temporary[40] = {}, backup[40] = {};
    if (!DeriveLocalDescriptorPaths(descriptor.session.remote.session_id,
                                    primary, temporary, backup)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::vector<uint8_t> bytes;
    esp_err_t encode = EncodeLocalDescriptor(descriptor, &bytes);
    if (encode != ESP_OK) return encode;

    wqn::LocalWordSessionDescriptor existing;
    std::vector<uint8_t> existing_raw;
    const esp_err_t read = ReadLocalDescriptorFamily(
        descriptor.session.remote.session_id, &existing, &existing_raw);
    if (read == ESP_OK) return existing_raw == bytes ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (read != ESP_ERR_NOT_FOUND) return read;

    std::vector<std::string, wqn::WordStorePsramAllocator<std::string>> primaries;
    size_t total_bytes = 0;
    ESP_RETURN_ON_ERROR(ListLocalDescriptorPrimaries(&primaries), kTag, "list local descriptors");
    ESP_RETURN_ON_ERROR(LocalFamiliesBytes(primaries, &total_bytes), kTag, "size local descriptors");
    if (primaries.size() >= kLocalDescriptorMaxFiles ||
        total_bytes + bytes.size() > kLocalDescriptorMaxTotalBytes) {
        ESP_RETURN_ON_ERROR(PruneLocalDescriptorsImpl(descriptor.session.remote.session_id),
                            kTag, "prune local descriptors");
        ESP_RETURN_ON_ERROR(ListLocalDescriptorPrimaries(&primaries), kTag, "relist local descriptors");
        ESP_RETURN_ON_ERROR(LocalFamiliesBytes(primaries, &total_bytes), kTag, "resize local descriptors");
        if (primaries.size() >= kLocalDescriptorMaxFiles ||
            total_bytes + bytes.size() > kLocalDescriptorMaxTotalBytes) return ESP_ERR_NO_MEM;
    }

    // descriptor FIRST, then AtomicWrite (temp -> rename, old primary kept as
    // backup). A flush/fsync/close/rename failure keeps the original intact.
    return AtomicWrite(primary, temporary, backup, bytes.data(), bytes.size());
}

struct LoadLocalDescriptorContext {
    const std::string* session_id;
    wqn::LocalWordSessionDescriptor* out;
    esp_err_t result;
};

esp_err_t LoadLocalDescriptorTransaction(void* opaque)
{
    auto* context = static_cast<LoadLocalDescriptorContext*>(opaque);
    if (context == nullptr || context->session_id == nullptr || context->out == nullptr)
        return ESP_ERR_INVALID_ARG;
    *context->out = {};
    return ReadLocalDescriptorFamily(*context->session_id, context->out);
}

esp_err_t PruneLocalDescriptorsImpl(const std::string& active_session_id)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    if (!active_session_id.empty() && !wqn::protocol::outbox::values::Uuid(active_session_id)) return ESP_ERR_INVALID_ARG;
    std::vector<std::string, wqn::WordStorePsramAllocator<std::string>> primaries;
    ESP_RETURN_ON_ERROR(ListLocalDescriptorPrimaries(&primaries), kTag, "list descriptor GC");
    OutboxScan fresh_scan;
    if (ScanOutbox(&fresh_scan) != ESP_OK || fresh_scan.partial_tail || fresh_scan.backup_source)
        return ESP_FAIL;
    bool retained = true, proof = false;
    ESP_RETURN_ON_ERROR(LocalDescriptorIsResumableSlot("", &retained, &proof),
                        kTag, "validate descriptor slot proof");
    for (const auto& canonical : primaries) {
        wqn::LocalWordSessionDescriptor descriptor;
        if (ReadCanonicalLocalFamily(canonical, &descriptor) != ESP_OK) continue;
        const std::string& id = descriptor.session.remote.session_id;
        bool referenced = true, outbox_ok = false, slots_ok = false;
        ESP_RETURN_ON_ERROR(LocalDescriptorHasOutboxReference(fresh_scan, id, &referenced, &outbox_ok),
                            kTag, "descriptor outbox proof");
        ESP_RETURN_ON_ERROR(LocalDescriptorIsResumableSlot(id, &retained, &slots_ok),
                            kTag, "descriptor slot proof");
        if (!outbox_ok || !slots_ok) return ESP_FAIL;
        if (referenced || retained || LocalDescriptorSameFamily(id,active_session_id)) continue;
        const std::string stem = canonical.substr(0, canonical.size() - 3);
        for (const char* ext : {".v1", ".bak", ".tmp"}) {
            if (std::remove((stem + ext).c_str()) != 0 && errno != ENOENT) return ESP_FAIL;
        }
    }
    return ESP_OK;
}

struct CollectRetainedContext {
    wqn::LocalDescriptorRetention* out;
    esp_err_t result;
};

esp_err_t CollectRetainedLocalSnapshotsTransaction(void* opaque)
{
    if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    auto* context = static_cast<CollectRetainedContext*>(opaque);
    if (context == nullptr || context->out == nullptr) return ESP_ERR_INVALID_ARG;
    context->out->pinned_sha256.clear();
    std::vector<std::string, wqn::WordStorePsramAllocator<std::string>> families;
    ESP_RETURN_ON_ERROR(ListLocalDescriptorPrimaries(&families), kTag, "list retained local pins");
    for (const auto& path : families) {
        wqn::LocalWordSessionDescriptor descriptor;
        ESP_RETURN_ON_ERROR(ReadCanonicalLocalFamily(path, &descriptor), kTag, "read retained local pin");
        for (const auto& snap : descriptor.session.remote.snapshot)
            context->out->pinned_sha256.push_back(std::string(snap.sha256));
    }
    return ESP_OK;
}

template <typename Transaction>
esp_err_t ExecuteWithStorageLease(
    const char* holder,
    Transaction transaction,
    void* context,
    bool foreground = false)
{
    wqn::runtime::SleepLease lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kStorage, holder, __FILE__, __LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    return foreground
        ? wqn::services::ExecuteForegroundStorageTransaction(
              transaction, context, holder)
        : wqn::services::ExecuteStorageTransactionNamed(
              transaction, context, holder);
}

esp_err_t RunOutboxMaintenance(OutboxMaintenanceContext* context, const char* owner)
{
    if (context == nullptr) return ESP_ERR_INVALID_ARG;
    // For an off-owner caller, each dispatch ends an owner transaction and
    // lets foreground run at the boundary. Existing owner-task passthrough
    // stays inline; it cannot yield, nor can a running VFS call be preempted.
    constexpr size_t step_count = sizeof(kPersistedSessionModes) / sizeof(kPersistedSessionModes[0]) + 1;
    for (size_t step = 0; step < step_count && !context->done; ++step) {
        ESP_RETURN_ON_ERROR(
            wqn::services::ExecuteStorageTransactionNamed(
                OutboxMaintenanceStepTransaction, context, owner),
            kTag, "execute outbox maintenance step");
    }
    return context->done ? ESP_OK : ESP_ERR_INVALID_STATE;
}

template <typename Transaction, typename Context>
esp_err_t ExecuteWithOutboxMaintenance(
    const char* holder, Transaction transaction, Context* context,
    bool foreground = false, bool maintain_after_commit = true,
    const wqn::WordOutboxMaintenanceGate& maintenance_gate = {})
{
    if (context == nullptr) return ESP_ERR_INVALID_ARG;
    auto lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kStorage, holder, __FILE__, __LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    const auto execute = [&]() {
        return foreground
            ? wqn::services::ExecuteForegroundStorageTransaction(transaction, context, holder)
            : wqn::services::ExecuteStorageTransactionNamed(transaction, context, holder);
    };
    esp_err_t result = execute();
    if (result != ESP_OK && context->maintenance_required) {
        // A legacy oversized journal or a damaged source must be healed
        // before appending. Retry ONCE after a fenced, stepped compaction;
        // proof deferral leaves the original error and all records intact.
        OutboxMaintenanceContext repair;
        repair.force_compact = true;
        ESP_RETURN_ON_ERROR(RunOutboxMaintenance(&repair, "word-outbox-space-reclaim"),
                            kTag, "reclaim before word outbox mutation");
        if (repair.deferred) return result;
        result = execute();
    }
    ESP_RETURN_ON_ERROR(result, kTag, "commit word outbox mutation");
    if (!maintain_after_commit) return ESP_OK;
    OutboxMaintenanceContext maintenance;
    maintenance.maintenance_gate = maintenance_gate;
    // Keep the same lease across all queue waits. A changed proof/deadline
    // defers maintenance without changing the already-durable mutation result;
    // actual maintenance I/O failures still propagate to the caller.
    return RunOutboxMaintenance(&maintenance, "word-outbox-maintenance");
}


struct SleepOutboxMaintenanceRequest {
    OutboxMaintenanceContext maintenance;
    wqn::runtime::SleepLease lease;

    SleepOutboxMaintenanceRequest(wqn::runtime::SleepLease&& hold, int64_t deadline_us)
        : lease(std::move(hold))
    {
        maintenance.for_sleep = true;
        maintenance.deadline_us = deadline_us;
    }
};

esp_err_t SleepOutboxMaintenanceTransaction(void* opaque)
{
    auto* request = static_cast<SleepOutboxMaintenanceRequest*>(opaque);
    const esp_err_t result = RunOutboxMaintenance(
        &request->maintenance, "word-outbox-sleep-compact");
    // All VFS work has returned. Release before completion publication, so a
    // Ready result cannot race a still-held preparation blocker. Queued and
    // detached requests instead retain it until their owned cleanup runs.
    request->lease.Reset();
    return result;
}

void CleanupSleepOutboxMaintenance(void* opaque)
{
    delete static_cast<SleepOutboxMaintenanceRequest*>(opaque);
}

}  // namespace

namespace wqn {

// Recovery uses the actual native codec, without scope/cache checks or backup
// repair. Canonical bytes are required; unsupported/ambiguous data stays held.
esp_err_t DecodeRetainedWordSessionBytes(const uint8_t* bytes, size_t size,
    PersistedWordSession* output)
{
    if (bytes == nullptr || output == nullptr) return ESP_ERR_INVALID_ARG;
    if (size < sizeof(SessionHeader) || size > sizeof(SessionHeader) + kMaxSessionPayloadBytes)
        return ESP_ERR_INVALID_SIZE;
    SessionHeader header{};
    std::memcpy(&header, bytes, sizeof(header));
    if (header.magic != kSessionMagic) return ESP_ERR_INVALID_VERSION;
    if (header.version > kSessionSchemaVersion || header.reserved != 0) return ESP_ERR_INVALID_STATE;
    if (header.version != kSessionSchemaVersion) return ESP_ERR_INVALID_VERSION;
    if (header.payload_size != size - sizeof(header)) return ESP_ERR_INVALID_SIZE;
    const uint8_t* payload = bytes + sizeof(header);
    if (Crc32(payload, header.payload_size) != header.payload_crc) return ESP_ERR_INVALID_CRC;
    PersistedWordSession parsed;
    if (!DecodeSessionPayload(payload, header.payload_size, &parsed)) return ESP_ERR_INVALID_RESPONSE;
    std::vector<uint8_t> canonical;
    if (!EncodeSession(parsed, &canonical) || canonical.size() != header.payload_size ||
        std::memcmp(canonical.data(), payload, canonical.size()) != 0) return ESP_ERR_INVALID_STATE;
    *output = std::move(parsed);
    return ESP_OK;
}

static esp_err_t ReadBoundedSessionPayload(const uint8_t* bytes, size_t size,
    const uint8_t** payload, size_t* payload_size)
{
    if (bytes == nullptr) return ESP_ERR_INVALID_ARG;
    if (size < sizeof(SessionHeader) || size > sizeof(SessionHeader) + kMaxSessionPayloadBytes)
        return ESP_ERR_INVALID_SIZE;
    SessionHeader header{};
    std::memcpy(&header, bytes, sizeof(header));
    if (header.magic != kSessionMagic) return ESP_ERR_INVALID_VERSION;
    if (header.version > kSessionSchemaVersion || header.reserved != 0) return ESP_ERR_INVALID_STATE;
    if (header.version != kSessionSchemaVersion) return ESP_ERR_INVALID_VERSION;
    if (header.payload_size != size - sizeof(header)) return ESP_ERR_INVALID_SIZE;
    const auto* value = bytes + sizeof(header);
    if (Crc32(value, header.payload_size) != header.payload_crc) return ESP_ERR_INVALID_CRC;
    *payload = value;
    *payload_size = header.payload_size;
    return ESP_OK;
}

esp_err_t MatchBoundedRetainedWordSessionBytes(const uint8_t* bytes, size_t size,
    const BoundedWordSession& expected)
{
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    const auto error = ReadBoundedSessionPayload(bytes, size, &payload, &payload_size);
    if (error != ESP_OK) return error;
    storage_codec::Comparator comparison(payload, payload_size);
    return EncodeSessionInto(expected, &comparison) && comparison.matches() ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t DecodeBoundedRetainedWordSessionBytes(const uint8_t* bytes, size_t size,
    BoundedWordSession* output)
{
    if (output == nullptr) return ESP_ERR_INVALID_ARG;
    const uint8_t* payload = nullptr;
    size_t payload_size = 0;
    const auto error = ReadBoundedSessionPayload(bytes, size, &payload, &payload_size);
    if (error != ESP_OK) return error;
    // Caller supplies discardable large scratch storage, never an owner stack
    // local. Placement construction performs no allocation.
    new (output) BoundedWordSession{};
    if (!DecodeSessionPayloadInto(payload, payload_size, output)) return ESP_ERR_INVALID_RESPONSE;
    wqn::storage_codec::Comparator canonical(payload, payload_size);
    if (!EncodeSessionInto(*output, &canonical) || !canonical.matches()) return ESP_ERR_INVALID_STATE;
    return ESP_OK;
}

size_t RetainedWordSessionMaxBytes()
{
    return sizeof(SessionHeader) + kMaxSessionPayloadBytes;
}

esp_err_t DecodeBoundedWordDescriptorBytes(const uint8_t* bytes,size_t size,BoundedWordDescriptor* output)
{
    if(!bytes||!output)return ESP_ERR_INVALID_ARG;
    if(size<kLocalDescriptorHeaderBytes||size>kLocalDescriptorMaxFileBytes)return ESP_ERR_INVALID_SIZE;
    if(ReadLe(bytes,4)!=kLocalDescriptorMagic||ReadLe(bytes+4,2)!=kLocalDescriptorVersion||ReadLe(bytes+6,2)!=0)
        return ESP_ERR_INVALID_STATE;
    if(Crc32(bytes,kLocalDescriptorCrcOffset)!=ReadLe(bytes+kLocalDescriptorCrcOffset,4))return ESP_ERR_INVALID_CRC;
    const uint32_t length=ReadLe(bytes+8,4);
    if(length>kMaxSessionPayloadBytes||length!=size-kLocalDescriptorHeaderBytes)return ESP_ERR_INVALID_SIZE;
    const auto* payload=bytes+kLocalDescriptorHeaderBytes;
    if(Crc32(payload,length)!=ReadLe(bytes+12,4))return ESP_ERR_INVALID_CRC;
    const char* sid=reinterpret_cast<const char*>(bytes+20);
    if(sid[36]!=0||!protocol::outbox::values::Uuid(std::string_view(sid,36)))return ESP_ERR_INVALID_STATE;
    new(output) BoundedWordDescriptor{};
    // A complete CRC-valid payload that this reader cannot represent is held,
    // never used as permission to choose an older descriptor backup.
    if(!DecodeSessionPayloadInto(payload,length,output))return ESP_ERR_INVALID_STATE;
    storage_codec::Comparator canonical(payload,length);
    if(!EncodeSessionInto(*output,&canonical)||!canonical.matches())return ESP_ERR_INVALID_STATE;
    output->total_count=ReadLe(bytes+16,4);
    if(storage_codec::View(output->remote.session_id)!=std::string_view(sid,36))return ESP_ERR_INVALID_STATE;
    return ValidateBoundedWordDescriptor(*output);
}
esp_err_t ValidateBoundedWordDescriptor(const BoundedWordDescriptor& descriptor)
{
    struct View {const BoundedWordSession& session;uint32_t total_count;};
    return LocalDescriptorSemanticsValid(View{descriptor,descriptor.total_count})?ESP_OK:ESP_ERR_INVALID_STATE;
}
size_t RetainedWordDescriptorMaxBytes(){return kLocalDescriptorMaxFileBytes;}

const char* RetainedWordSessionPath(protocol::word_study_v1::Mode mode, bool backup)
{
    SessionPaths paths{};
    return GetSessionPaths(mode, &paths) ? (backup ? paths.backup : paths.primary) : nullptr;
}

bool IsRetainedWordSessionId(const std::array<char, 37>& session_id)
{
    if (session_id[36] != '\0') return false;
    for (size_t i = 0; i < 36; ++i) {
        const char c = session_id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

esp_err_t DecodeRetainedWordCursor(const uint8_t* bytes, size_t size, RetainedWordCursor* cursor)
{
    if (cursor == nullptr) return ESP_ERR_INVALID_ARG;
    *cursor = {};
    if (bytes == nullptr) return ESP_ERR_INVALID_ARG;
    if (size != sizeof(SessionCursorRecord)) return ESP_ERR_INVALID_SIZE;
    SessionCursorRecord record{};
    std::memcpy(&record, bytes, sizeof(record));
    if (record.magic != kSessionCursorMagic || record.version != kSessionCursorVersion ||
        record.paused > 1 || record.crc != Crc32(&record, sizeof(record)-sizeof(record.crc)))
        return ESP_ERR_INVALID_CRC;
    RetainedWordCursor parsed;
    std::copy(std::begin(record.session_id), std::end(record.session_id), parsed.session_id.begin());
    if (!IsRetainedWordSessionId(parsed.session_id) ||
        std::any_of(std::begin(record.reserved), std::end(record.reserved), [](char c) { return c != 0; }))
        return ESP_ERR_INVALID_RESPONSE;
    parsed.paused = record.paused != 0;
    *cursor = parsed;
    return ESP_OK;
}


esp_err_t CompactWordSessionData(
    const protocol::word_study_v1::SessionData& source,
    StoredWordSessionData* destination)
{
    if (destination == nullptr || source.scope.deck_ids.size() >
            protocol::word_study_v1::kMaxDecks ||
        source.snapshot.size() > protocol::word_study_v1::kMaxDecks ||
        source.items.size() > protocol::word_study_v1::kMaxSessionItems) {
        return ESP_ERR_INVALID_ARG;
    }
    StoredWordSessionData compact;
    compact.session_id = source.session_id;
    compact.mode = source.mode;
    compact.purpose = source.purpose;
    compact.ordering = source.ordering;
    compact.seed = source.seed;
    compact.include_mastered = source.scope.include_mastered;
    compact.optional_count = source.optional_count;
    compact.next_sequence = source.next_sequence;
    compact.progress_revision = source.progress_revision;
    compact.cursor = source.cursor;
    compact.has_more = source.has_more;
    compact.deck_ids.reserve(source.scope.deck_ids.size());
    for (const std::string& source_id : source.scope.deck_ids) {
        StoredWordDeckId deck;
        if (!CopyFixedText(deck.value, sizeof(deck.value), source_id)) {
            return ESP_ERR_INVALID_ARG;
        }
        compact.deck_ids.push_back(deck);
    }
    compact.snapshot.reserve(source.snapshot.size());
    for (const auto& source_snapshot : source.snapshot) {
        StoredWordPackSnapshot snapshot;
        if (!CopyFixedText(
                snapshot.deck_id, sizeof(snapshot.deck_id), source_snapshot.deck_id) ||
            !CopyFixedText(
                snapshot.sha256, sizeof(snapshot.sha256), source_snapshot.sha256)) {
            return ESP_ERR_INVALID_ARG;
        }
        snapshot.content_revision = source_snapshot.content_revision;
        snapshot.pack_revision = source_snapshot.pack_revision;
        compact.snapshot.push_back(snapshot);
    }
    compact.items.reserve(source.items.size());
    for (const auto& source_item : source.items) {
        StoredWordSessionItem item;
        if (!CopyFixedText(item.item_id, sizeof(item.item_id), source_item.item_id) ||
            !CopyFixedText(item.deck_id, sizeof(item.deck_id), source_item.deck_id)) {
            return ESP_ERR_INVALID_ARG;
        }
        item.ordinal = source_item.ordinal;
        compact.items.push_back(item);
    }
    *destination = std::move(compact);
    return ESP_OK;
}

bool WordSessionSnapshotMatches(
    const StoredWordSessionData& session,
    const protocol::word_study_v1::CandidatePageData& page)
{
    if (session.snapshot.size() != page.snapshot.size()) return false;
    for (size_t index = 0; index < session.snapshot.size(); ++index) {
        const auto& stored = session.snapshot[index];
        const auto& remote = page.snapshot[index];
        if (remote.deck_id != stored.deck_id ||
            remote.content_revision != stored.content_revision ||
            remote.pack_revision != stored.pack_revision ||
            remote.sha256 != stored.sha256) {
            return false;
        }
    }
    return true;
}

esp_err_t ExtendPersistedWordSessionWithPage(
    const PersistedWordSession& persisted,
    const protocol::word_study_v1::CandidatePageData& page,
    PersistedWordSession* updated)
{
    // [ui-gates] Validates a candidate page against the session snapshot it was
    // fetched for and produces the extended snapshot: the answered prefix is
    // trimmed, the page's items are appended in ordinal order, and the cursor is
    // advanced. Pure -- no I/O -- so both the cloud runner (which also persists
    // the result) and the UI's stale-merge path can call it.
    //
    // Error codes are the transport for the UI's messages; see
    // WordPageExtendMessage in word_app.cpp.
    if (updated == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto& remote = persisted.remote;
    if (page.session_id != remote.session_id || page.ordering != remote.ordering ||
        page.candidate_policy_version !=
            protocol::word_study_v1::CandidatePolicyVersionName(remote.ordering) ||
        page.seed != remote.seed || page.progress_revision != remote.progress_revision ||
        page.cursor != remote.cursor ||
        !WordSessionSnapshotMatches(remote, page)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (persisted.position > remote.items.size()) {
        return ESP_ERR_INVALID_STATE;
    }
    PersistedWordSession candidate = persisted;
    auto& candidate_remote = candidate.remote;
    if (candidate.position > 0) {
        candidate_remote.items.erase(
            candidate_remote.items.begin(),
            candidate_remote.items.begin() + candidate.position);
        candidate.position = 0;
    }
    if (candidate_remote.items.size() + page.items.size() >
        protocol::word_study_v1::kCandidateWindowSize) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint64_t expected_ordinal = candidate_remote.items.empty()
        ? (page.items.empty() ? 0 : page.items.front().ordinal)
        : candidate_remote.items.back().ordinal + 1;
    for (const auto& source : page.items) {
        if (source.ordinal != expected_ordinal || source.item_id.size() != 36 ||
            source.deck_id.size() != 36) {
            return ESP_ERR_INVALID_ARG;
        }
        StoredWordSessionItem item;
        std::snprintf(item.item_id, sizeof(item.item_id), "%s", source.item_id.c_str());
        std::snprintf(item.deck_id, sizeof(item.deck_id), "%s", source.deck_id.c_str());
        item.ordinal = source.ordinal;
        candidate_remote.items.push_back(item);
        ++expected_ordinal;
    }
    candidate_remote.cursor = page.next_cursor;
    candidate_remote.has_more = page.has_more;
    *updated = std::move(candidate);
    return ESP_OK;
}

esp_err_t LoadPersistedWordSession(
    protocol::word_study_v1::Mode mode,
    PersistedWordSession* session)
{
    if (session == nullptr) return ESP_ERR_INVALID_ARG;
    *session = {};
    LoadSessionContext context{mode, session};
    return ExecuteWithStorageLease(
        "word-session-load", LoadSessionTransaction, &context);
}

esp_err_t SavePersistedWordSession(const PersistedWordSession& session)
{
    return ExecuteWithStorageLease(
        "word-session-save",
        SaveSessionTransaction,
        const_cast<PersistedWordSession*>(&session));
}

esp_err_t SaveWordSessionCursor(const PersistedWordSession& session)
{
    // Pause/resume flip only PersistedWordSession::paused. Persist that single
    // flag (~52 bytes) instead of rewriting the whole candidate snapshot, which
    // blocked the UI thread for 2-3 s. Foreground so the tiny write is not
    // queued behind background storage work.
    return ExecuteWithStorageLease(
        "word-session-cursor",
        SaveCursorTransaction,
        const_cast<PersistedWordSession*>(&session),
        true);
}

esp_err_t ClearPersistedWordSession(protocol::word_study_v1::Mode mode)
{
    ClearSessionContext context{mode};
    return ExecuteWithStorageLease(
        "word-session-clear", ClearSessionTransaction, &context);
}

esp_err_t ClearPersistedWordSessionIfMatches(protocol::word_study_v1::Mode mode,
    const std::string& session_id, uint32_t generation)
{
    struct Context { protocol::word_study_v1::Mode mode; const std::string* id; uint32_t generation; };
    Context context{mode, &session_id, generation};
    const auto transaction = [](void* opaque) -> esp_err_t {
        const auto& ctx = *static_cast<Context*>(opaque);
        if (ctx.generation != GetDeckScopeGeneration()) return ESP_ERR_INVALID_STATE;
        PersistedWordSession current;
        const esp_err_t result = LoadSessionSlotRaw(ctx.mode, &current);
        if (result == ESP_ERR_NOT_FOUND) return ESP_OK;
        if (result != ESP_OK) return result;
        if (current.remote.session_id != *ctx.id) return ESP_ERR_INVALID_STATE;
        ClearSessionContext clear{ctx.mode};
        return ClearSessionTransaction(&clear);
    };
    return ExecuteWithStorageLease("word-session-retire", transaction, &context, true);
}

esp_err_t CommitWordObservation(
    const DurableWordObservation& observation,
    const PersistedWordSession& advanced_session)
{
    CommitContext context{&observation, &advanced_session};
    return ExecuteWithStorageLease(
        "word-observation-commit",
        CommitObservationTransaction,
        &context,
        true);
}

esp_err_t CommitWordObservations(
    const std::vector<DurableWordObservation>& observations,
    const PersistedWordSession& advanced_session)
{
    CommitBatchContext context{&observations, &advanced_session};
    return ExecuteWithOutboxMaintenance(
        "word-observation-batch", CommitObservationBatchTransaction, &context, true, false);
}

esp_err_t PeekPendingWordObservation(DurableWordObservation* observation)
{
    if (observation == nullptr) return ESP_ERR_INVALID_ARG;
    *observation = {};
    return ExecuteWithStorageLease(
        "word-outbox-peek", PeekObservationTransaction, observation);
}

esp_err_t PeekPendingWordObservationExcluding(
    const std::vector<std::string>& request_ids, DurableWordObservation* observation)
{
    if (observation == nullptr) return ESP_ERR_INVALID_ARG;
    *observation = {};
    PeekBatchContext context{&request_ids, observation};
    return ExecuteWithStorageLease("word-outbox-peek-batch", PeekObservationExcludingTransaction, &context);
}

esp_err_t AcknowledgeWordObservations(
    const std::vector<std::string>& request_ids,
    const WordOutboxMaintenanceGate& maintenance_gate)
{
    AckBatchContext context{&request_ids};
    return ExecuteWithOutboxMaintenance("word-outbox-ack-batch", AckObservationBatchTransaction,
                                       &context, false, true, maintenance_gate);
}

esp_err_t MaintainWordObservationOutbox(
    const WordOutboxMaintenanceGate& maintenance_gate, bool* deferred)
{
    if (deferred != nullptr) *deferred = false;
    auto lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kStorage, "word-outbox-maintenance", __FILE__, __LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    OutboxMaintenanceContext context;
    context.maintenance_gate = maintenance_gate;
    const esp_err_t result = RunOutboxMaintenance(&context, "word-outbox-maintenance");
    if (deferred != nullptr) *deferred = context.deferred;
    return result;
}

esp_err_t QuarantinePendingWordObservation(const std::string& request_id)
{
    QuarantineContext context{&request_id};
    return ExecuteWithOutboxMaintenance(
        "word-outbox-quarantine",
        QuarantineObservationTransaction,
        &context);
}

esp_err_t SuspendPendingWordObservation(
    const std::string& request_id,
    OutboxSuspendReason reason)
{
    SuspendContext context{&request_id, reason};
    return ExecuteWithStorageLease(
        "word-outbox-suspend",
        SuspendObservationTransaction,
        &context);
}

esp_err_t ReadWordOutboxSnapshot(WordOutboxSnapshot* snapshot)
{
    if (snapshot == nullptr) return ESP_ERR_INVALID_ARG;
    *snapshot = {};
    return ExecuteWithStorageLease("word-outbox-snapshot", SnapshotTransaction, snapshot);
}

// ----- Local (offline) long-sequence descriptor durable APIs ----------------
// All I/O runs on the StorageService sole owner via ExecuteWithStorageLease
// (+ SleepLease). UI reaches these through the persist worker, never directly.
// Kept BEFORE PrepareWordObservationOutboxForSleep so the existing host replay
// fixture's section() boundaries stay unchanged.

esp_err_t SaveLocalWordEligibility(const LocalWordEligibility& eligibility)
{
    auto transaction = [](void* opaque) -> esp_err_t
    { return WriteEligibilityRaw(*static_cast<const LocalWordEligibility*>(opaque)); };
    return ExecuteWithStorageLease("word-eligibility-save", transaction,
                                   const_cast<LocalWordEligibility*>(&eligibility));
}

esp_err_t LoadLocalWordEligibility(const std::string& round_id, LocalWordEligibility* out)
{
    if (out == nullptr)
        return ESP_ERR_INVALID_ARG;
    struct Context
    {
        const std::string* id;
        LocalWordEligibility* out;
    } context{&round_id, out};
    auto transaction = [](void* opaque) -> esp_err_t
    {
        if (!wqn::IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
        auto* c = static_cast<Context*>(opaque);
        return ReadEligibilityRaw(*c->id, c->out);
    };
    *out = {};
    return ExecuteWithStorageLease("word-eligibility-load", transaction, &context);
}

esp_err_t SaveLocalWordSessionDescriptor(
    const LocalWordSessionDescriptor& descriptor)
{
    SaveLocalDescriptorContext context{&descriptor, ESP_OK};
    return ExecuteWithStorageLease(
        "word-local-descriptor-save",
        SaveLocalDescriptorTransaction, &context);
}

esp_err_t LoadLocalWordSessionDescriptor(
    const std::string& session_id,
    LocalWordSessionDescriptor* out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    *out = {};
    LoadLocalDescriptorContext context{&session_id, out, ESP_OK};
    return ExecuteWithStorageLease(
        "word-local-descriptor-load",
        LoadLocalDescriptorTransaction, &context);
}

esp_err_t PruneLocalWordSessionDescriptors(
    const std::string& active_session_id)
{
    struct Context {
        const std::string* active;
        esp_err_t result;
    } context{&active_session_id, ESP_OK};
    auto transaction = [](void* opaque) -> esp_err_t {
        auto* ctx = static_cast<Context*>(opaque);
        ctx->result = PruneLocalDescriptorsImpl(*ctx->active);
        return ctx->result;
    };
    return ExecuteWithStorageLease(
        "word-local-descriptor-prune", transaction, &context);
}

esp_err_t CollectRetainedLocalSnapshots(LocalDescriptorRetention* out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    out->pinned_sha256.clear();
    CollectRetainedContext context{out, ESP_OK};
    return ExecuteWithStorageLease(
        "word-local-descriptor-collect",
        CollectRetainedLocalSnapshotsTransaction, &context);
}

esp_err_t PrepareWordObservationOutboxForSleep(int64_t deadline_us, uint32_t generation)
{
    if (deadline_us <= 0 || esp_timer_get_time() >= deadline_us) return ESP_ERR_TIMEOUT;
    auto lease = runtime::SleepLease::TryAcquireStoragePreparation(
        generation, "word-outbox-sleep-compact", __FILE__, __LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    auto* request = new (std::nothrow) SleepOutboxMaintenanceRequest(std::move(lease), deadline_us);
    if (request == nullptr) return ESP_ERR_NO_MEM;
    // Neither payload nor completion refers to this caller's stack. The owner
    // retains both and the blocker when a running VFS step outlives the wait.
    return services::ExecuteOwnedStorageTransactionUntil(
        SleepOutboxMaintenanceTransaction, request, CleanupSleepOutboxMaintenance,
        "word-outbox-sleep-compact", deadline_us);
}

}  // namespace wqn
