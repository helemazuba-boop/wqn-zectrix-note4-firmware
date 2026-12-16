// Frozen actual production native codec from d56e7827a09453b21fb8c7c68f866c9931717f81.
// Independent host oracle. Never regenerate implicitly from current sources.
#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "note_store.h"
#include "esp_rom_crc.h"
namespace {
constexpr uint32_t kSessionMagic = UINT32_C(0x53534E51);
constexpr uint16_t kSessionSchemaVersion = 1;
constexpr size_t kMaxSessionPayloadBytes = 128U * 1024U;
constexpr size_t kMaxSessionCursorBytes = 256;
constexpr size_t kMaxSnapshot = wqn::protocol::note_study_v1::kMaxNotebooks;
constexpr size_t kMaxSessionItems = wqn::protocol::note_study_v1::kMaxSessionItems;
struct SessionHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t payload_size;
    uint32_t payload_crc;
};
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

    bool finished() const { return offset_ == size_; }

private:
    const uint8_t* bytes_ = nullptr;
    size_t size_ = 0;
    size_t offset_ = 0;
};

bool ValidMode(uint8_t value)
{
    return value <= static_cast<uint8_t>(wqn::protocol::note_study_v1::Mode::kRecent);
}

bool ValidOrdering(uint8_t value)
{
    return value <=
        static_cast<uint8_t>(wqn::protocol::note_study_v1::Ordering::kLeastRecentlyViewedV1);
}



bool DecodeSessionPayload(
    const uint8_t* bytes, size_t size,
    wqn::PersistedNoteSession* session)
{
    using namespace wqn::protocol::note_study_v1;
    if (session == nullptr) return false;
    if (bytes == nullptr) return false;
    PayloadReader reader(bytes, size);
    uint8_t active = 0;
    uint8_t paused = 0;
    uint8_t mode = 0;
    uint8_t ordering = 0;
    uint8_t include_archived = 0;
    uint8_t has_more = 0;
    uint32_t optional_count = 0;
    wqn::PersistedNoteSession parsed;
    if (!reader.Scalar(&active) || !reader.Scalar(&paused) ||
        !reader.Scalar(&mode) || !reader.Scalar(&ordering) ||
        !reader.Scalar(&include_archived) || !reader.Scalar(&has_more) ||
        !reader.Scalar(&parsed.position) || !reader.Scalar(&optional_count) ||
        !reader.Scalar(&parsed.remote.next_sequence) ||
        !reader.Scalar(&parsed.remote.progress_revision) ||
        !reader.String(&parsed.remote.session_id, 36) ||
        !reader.String(&parsed.remote.seed, 64) ||
        !reader.String(&parsed.remote.notebook_id, 36) ||
        !reader.String(&parsed.remote.cursor, kMaxSessionCursorBytes) ||
        !ValidMode(mode) || !ValidOrdering(ordering) || optional_count > 500 ||
        active > 1 || paused > 1 || include_archived > 1 || has_more > 1) {
        return false;
    }
    parsed.active = active == 1;
    parsed.paused = paused == 1;
    parsed.remote.mode = static_cast<Mode>(mode);
    parsed.remote.ordering = static_cast<Ordering>(ordering);
    parsed.remote.include_archived = include_archived == 1;
    parsed.remote.has_more = has_more == 1;
    parsed.remote.optional_count = static_cast<int>(optional_count);

    uint16_t count = 0;
    if (!reader.Scalar(&count) || count > kMaxSnapshot) return false;
    parsed.remote.snapshot.reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        wqn::StoredNotePackSnapshot snapshot;
        std::string notebook_id;
        std::string sha256;
        if (!reader.String(&notebook_id, 36) ||
            !reader.Scalar(&snapshot.content_revision) ||
            !reader.Scalar(&snapshot.pack_revision) ||
            !reader.String(&sha256, 64) ||
            !CopyFixedText(snapshot.notebook_id, sizeof(snapshot.notebook_id), notebook_id) ||
            !CopyFixedText(snapshot.sha256, sizeof(snapshot.sha256), sha256)) {
            return false;
        }
        parsed.remote.snapshot.push_back(std::move(snapshot));
    }
    if (!reader.Scalar(&count) || count > kMaxSessionItems) return false;
    parsed.remote.items.reserve(count);
    for (uint16_t index = 0; index < count; ++index) {
        wqn::StoredNoteSessionItem item;
        std::string item_id;
        std::string notebook_id;
        std::string last_opened_at;
        if (!reader.String(&item_id, 36) ||
            !reader.String(&notebook_id, 36) ||
            !reader.Scalar(&item.ordinal) ||
            !reader.String(&last_opened_at, 32) ||
            !CopyFixedText(item.item_id, sizeof(item.item_id), item_id) ||
            !CopyFixedText(item.notebook_id, sizeof(item.notebook_id), notebook_id) ||
            !CopyFixedText(item.last_opened_at, sizeof(item.last_opened_at), last_opened_at)) {
            return false;
        }
        parsed.remote.items.push_back(std::move(item));
    }
    if (!reader.finished() || parsed.position > parsed.remote.items.size()) return false;
    *session = std::move(parsed);
    return true;
}

bool EncodeSession(
    const wqn::PersistedNoteSession& session,
    std::vector<uint8_t>* payload)
{
    if (payload == nullptr || session.remote.snapshot.size() > kMaxSnapshot ||
        session.remote.items.size() > kMaxSessionItems ||
        session.position > session.remote.items.size() ||
        session.remote.optional_count < 0 || session.remote.optional_count > 500) {
        return false;
    }
    payload->clear();
    payload->reserve(4096);
    AppendScalar<uint8_t>(payload, session.active ? 1 : 0);
    AppendScalar<uint8_t>(payload, session.paused ? 1 : 0);
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.remote.mode));
    AppendScalar<uint8_t>(payload, static_cast<uint8_t>(session.remote.ordering));
    AppendScalar<uint8_t>(payload, session.remote.include_archived ? 1 : 0);
    AppendScalar<uint8_t>(payload, session.remote.has_more ? 1 : 0);
    AppendScalar<uint32_t>(payload, session.position);
    AppendScalar<uint32_t>(payload, static_cast<uint32_t>(session.remote.optional_count));
    AppendScalar<uint64_t>(payload, session.remote.next_sequence);
    AppendScalar<uint64_t>(payload, session.remote.progress_revision);
    if (!AppendString(payload, session.remote.session_id, 36) ||
        !AppendString(payload, session.remote.seed, 64) ||
        !AppendString(payload, session.remote.notebook_id, 36) ||
        !AppendString(payload, session.remote.cursor, kMaxSessionCursorBytes)) {
        return false;
    }
    AppendScalar<uint16_t>(payload, static_cast<uint16_t>(session.remote.snapshot.size()));
    for (const wqn::StoredNotePackSnapshot& snapshot : session.remote.snapshot) {
        if (!AppendString(payload, snapshot.notebook_id, 36)) return false;
        AppendScalar<uint64_t>(payload, snapshot.content_revision);
        AppendScalar<uint64_t>(payload, snapshot.pack_revision);
        if (!AppendString(payload, snapshot.sha256, 64)) return false;
    }
    AppendScalar<uint16_t>(payload, static_cast<uint16_t>(session.remote.items.size()));
    for (const wqn::StoredNoteSessionItem& item : session.remote.items) {
        if (!AppendString(payload, item.item_id, 36) ||
            !AppendString(payload, item.notebook_id, 36)) {
            return false;
        }
        AppendScalar<uint64_t>(payload, item.ordinal);
        if (!AppendString(payload, item.last_opened_at, 32)) return false;
    }
    return payload->size() <= kMaxSessionPayloadBytes;
}



}
namespace wqn {
esp_err_t DecodeBaselineNoteSessionBytes(const uint8_t* bytes, size_t size,
    PersistedNoteSession* output)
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
    PersistedNoteSession parsed;
    if (!DecodeSessionPayload(payload, header.payload_size, &parsed)) return ESP_ERR_INVALID_RESPONSE;
    std::vector<uint8_t> canonical;
    if (!EncodeSession(parsed, &canonical) || canonical.size() != header.payload_size ||
        std::memcmp(canonical.data(), payload, canonical.size()) != 0) return ESP_ERR_INVALID_STATE;
    *output = std::move(parsed);
    return ESP_OK;
}
std::vector<uint8_t> EncodeBaselineNoteForTest(const PersistedNoteSession& session)
{
    std::vector<uint8_t> payload;
    if (!EncodeSession(session, &payload)) std::abort();
    SessionHeader h{}; h.magic=kSessionMagic; h.version=kSessionSchemaVersion;
    h.payload_size=payload.size(); h.payload_crc=Crc32(payload.data(),payload.size());
    std::vector<uint8_t> bytes(sizeof(h)+payload.size());
    std::memcpy(bytes.data(),&h,sizeof(h)); std::memcpy(bytes.data()+sizeof(h),payload.data(),payload.size());
    return bytes;
}
} // namespace wqn
