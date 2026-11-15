// Frozen actual native WQEL producer; original dynamic allocations, NOT HIL.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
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
constexpr size_t kMaxSessionPayloadBytes=96U*1024U;
constexpr uint32_t kEligibilityMagic=UINT32_C(0x4c455157);
constexpr size_t kEligibilityMaxBytes=20U*1024U;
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
}
namespace wqn {
std::vector<uint8_t> NativeEligibilityEncode(const LocalWordEligibility& e){
 std::vector<uint8_t> bytes;if(!EncodeEligibility(e,&bytes))return {};return bytes;
}
}
