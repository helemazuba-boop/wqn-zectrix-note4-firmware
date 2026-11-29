// Frozen native descriptor producer/parser from bc539aaf8b29802d580adaa4af7bafbb122336f3.
// Actual native session payload and SDK CRC; independent host oracle, NOT HIL.
#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "word_study_store.h"
#include "word_local_session.h"
#include "esp_rom_crc.h"
namespace wqn {
bool IsValidLocalSessionUuid(const std::string& value)
{
    if (value.size() != 36) return false;
    for (size_t index = 0; index < value.size(); ++index) {
        const char ch = value[index];
        if (index == 8 || index == 13 || index == 18 || index == 23) {
            if (ch != '-') return false;
        } else if (!((ch >= '0' && ch <= '9') ||
                     (ch >= 'a' && ch <= 'f') ||
                     (ch >= 'A' && ch <= 'F'))) {
            return false;
        }
    }
    return true;
}
}
namespace {
constexpr size_t kMaxSessionPayloadBytes = 96U * 1024U;
constexpr size_t kMaxSessionCursorBytes = 256;
constexpr uint32_t kLocalDescriptorMagic = UINT32_C(0x534c4457);
constexpr uint16_t kLocalDescriptorVersion = 1;
constexpr size_t kLocalDescriptorMaxFileBytes = 96U * 1024U;
constexpr size_t kLocalDescriptorHeaderBytes = 61;
constexpr size_t kLocalDescriptorCrcOffset = 57;
uint32_t Crc32(const void* bytes, size_t size)
{
    return esp_rom_crc32_le(
        UINT32_MAX,
        static_cast<const uint8_t*>(bytes),
        static_cast<uint32_t>(size)) ^ UINT32_MAX;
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
bool LocalDescriptorSemanticsValid(
    const wqn::LocalWordSessionDescriptor& descriptor)
{
    const auto& s = descriptor.session;
    const auto& r = s.remote;
    using namespace wqn::protocol::word_study_v1;
    const auto uuid = [](const char* v) {
        return v[36] == '\0' && std::memchr(v, '\0', 36) == nullptr &&
            wqn::IsValidLocalSessionUuid(std::string(v, 36));
    };
    if (!s.active || s.paused || s.position != 0 ||
        s.phase != wqn::WordPresentationPhase::kFront ||
        !((r.mode == Mode::kSequential && r.ordering == Ordering::kSequential && r.include_mastered) ||
          (r.mode == Mode::kShuffle && r.ordering == Ordering::kPureRandomV1 && !r.include_mastered)) || r.purpose != Purpose::kStudy ||
        r.next_sequence != 0 || r.progress_revision > wqn::protocol::v3::kMaxSafeJsonInteger || r.has_more ||
        !r.cursor.empty() || r.optional_count < 1 || r.optional_count > 500 ||
        r.seed.empty() || r.seed.size() > 64 ||
        !std::all_of(r.seed.begin(), r.seed.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_';
        }) || !wqn::IsValidLocalSessionUuid(r.session_id) ||
        descriptor.total_count > 10000 || descriptor.total_count <= s.start_index ||
        r.items.empty() || r.items.size() > kMaxSessionItems ||
        r.items.size() > descriptor.total_count - s.start_index ||
        r.deck_ids.empty() || r.deck_ids.size() > kMaxDecks ||
        r.deck_ids.size() != r.snapshot.size()) return false;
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
struct LocalDescriptorFields {
    uint32_t session_size = 0;
    uint32_t session_crc = 0;
    uint32_t total_count = 0;
    std::string session_uuid;
};
esp_err_t ParseLocalDescriptorHeader(
    const uint8_t* data, size_t size, LocalDescriptorFields* fields)
{
    if (fields == nullptr || size < kLocalDescriptorHeaderBytes) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (ReadLe(data, 4) != kLocalDescriptorMagic ||
        ReadLe(data + 4, 2) != kLocalDescriptorVersion ||
        ReadLe(data + 6, 2) != 0) {
        return ESP_ERR_INVALID_CRC;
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
    if (len == 37) return ESP_ERR_INVALID_RESPONSE;
    fields->session_uuid.assign(uuid, len);
    return ESP_OK;
}
esp_err_t DecodeLocalDescriptor(
    const std::vector<uint8_t>& bytes,
    const std::string& expected_session_id,
    wqn::LocalWordSessionDescriptor* out)
{
    if (out == nullptr || bytes.size() < kLocalDescriptorHeaderBytes ||
        bytes.size() > kLocalDescriptorMaxFileBytes) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    LocalDescriptorFields header;
    esp_err_t parsed = ParseLocalDescriptorHeader(bytes.data(), bytes.size(),
                                                  &header);
    if (parsed != ESP_OK) return parsed;
    // Full UUID in the header must equal BOTH the requested id and the encoded
    // session's id (path-collision / mislabeled-file defence).
    if (!wqn::IsValidLocalSessionUuid(header.session_uuid) ||
        header.session_uuid != expected_session_id) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (header.session_size > kMaxSessionPayloadBytes ||
        kLocalDescriptorHeaderBytes + header.session_size != bytes.size()) {
        return ESP_ERR_INVALID_RESPONSE;  // strict length, no trailing bytes
    }
    std::vector<uint8_t> payload(
        bytes.begin() + kLocalDescriptorHeaderBytes, bytes.end());
    if (Crc32(payload.data(), payload.size()) != header.session_crc) {
        return ESP_ERR_INVALID_CRC;
    }
    wqn::PersistedWordSession session;
    if (!DecodeSession(payload, &session)) return ESP_ERR_INVALID_RESPONSE;
    if (!wqn::IsValidLocalSessionUuid(session.remote.session_id) ||
        session.remote.session_id != expected_session_id ||
        session.remote.session_id != header.session_uuid) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    wqn::LocalWordSessionDescriptor descriptor;
    descriptor.session = std::move(session);
    descriptor.total_count = header.total_count;
    if (!LocalDescriptorSemanticsValid(descriptor)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *out = std::move(descriptor);
    return ESP_OK;
}
}
namespace wqn {
std::vector<uint8_t> NativeDescriptorEncode(const LocalWordSessionDescriptor& d){
 std::vector<uint8_t> b;if(EncodeLocalDescriptor(d,&b)!=ESP_OK)std::abort();return b;
}
esp_err_t NativeDescriptorDecode(const std::vector<uint8_t>& b,const std::string& sid,LocalWordSessionDescriptor* d){return DecodeLocalDescriptor(b,sid,d);}
}
