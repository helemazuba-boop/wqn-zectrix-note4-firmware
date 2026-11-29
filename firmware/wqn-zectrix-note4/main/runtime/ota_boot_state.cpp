#include "runtime/ota_boot_state.h"

#include <cstddef>

#include "bootloader_common.h"
#include "esp_partition.h"

namespace wqn::runtime {
namespace {
bool Erased(const esp_ota_select_entry_t& entry)
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(&entry);
    for (size_t i = 0; i < sizeof(entry); ++i) if (bytes[i] != 0xff) return false;
    return true;
}

bool KnownState(uint32_t state)
{
    return state == ESP_OTA_IMG_NEW || state == ESP_OTA_IMG_PENDING_VERIFY ||
           state == ESP_OTA_IMG_VALID || state == ESP_OTA_IMG_UNDEFINED ||
           state == ESP_OTA_IMG_INVALID || state == ESP_OTA_IMG_ABORTED;
}
}  // namespace

esp_err_t ReadOtaBootState(OtaBootState* out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    *out = {};
    OtaBootState result;
    result.running = esp_ota_get_running_partition();
    if (result.running == nullptr) return ESP_ERR_NOT_FOUND;
    if (result.running->type != ESP_PARTITION_TYPE_APP) return ESP_ERR_INVALID_STATE;
    const auto subtype = result.running->subtype;
    if (subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY || subtype == ESP_PARTITION_SUBTYPE_APP_TEST) {
        result.kind = OtaBootKind::kStandalone;
        *out = result;
        return ESP_OK;
    }
    if (subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN || subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX)
        return ESP_ERR_NOT_SUPPORTED;
    const esp_partition_t* metadata = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
    if (metadata == nullptr) return ESP_ERR_NOT_FOUND;
    if (metadata->erase_size < sizeof(esp_ota_select_entry_t) ||
        metadata->size / metadata->erase_size < 2) return ESP_ERR_INVALID_SIZE;
    esp_ota_select_entry_t entries[2];
    for (size_t i = 0; i < 2; ++i) {
        const esp_err_t read = esp_partition_read(metadata, i * metadata->erase_size,
                                                 &entries[i], sizeof(entries[i]));
        if (read != ESP_OK) return read;
    }
    const uint8_t count = esp_ota_get_app_partition_count();
    const uint32_t running_slot = subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    if (count == 0 || running_slot >= count) return ESP_ERR_INVALID_STATE;
    if (Erased(entries[0]) && Erased(entries[1])) {
        result.kind = OtaBootKind::kBlankSerial;
        *out = result;
        return ESP_OK;
    }
    bool opaque_entry = false;
    for (int i = 0; i < 2; ++i) {
        const auto& entry = entries[i];
        if (Erased(entry)) continue;
        if (entry.ota_seq == UINT32_MAX || entry.crc != bootloader_common_ota_select_crc(&entry)) {
            opaque_entry = true;
            continue;
        }
        if (!KnownState(entry.ota_state)) opaque_entry = true;
        const uint32_t slot = (entry.ota_seq - 1U) % count;
        if (slot == running_slot && (result.running_entry < 0 ||
            entry.ota_seq > result.running_sequence)) {
            result.running_entry = i;
            result.running_sequence = entry.ota_seq;
            result.state = static_cast<esp_ota_img_states_t>(entry.ota_state);
        }
    }
    // Use the installed bootloader's selection/CRC rules, including how it
    // breaks ties. Running can differ from selected after an image fallback.
    result.selected_entry = bootloader_common_get_active_otadata(entries);
    if (result.selected_entry >= 0) {
        const uint32_t slot = (entries[result.selected_entry].ota_seq - 1U) % count;
        result.selected = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
            static_cast<esp_partition_subtype_t>(ESP_PARTITION_SUBTYPE_APP_OTA_MIN + slot), nullptr);
        if (result.selected == nullptr) return ESP_ERR_INVALID_STATE;
    }
    if (result.running_entry < 0) {
        // A serial ota_0 can legitimately be the fallback after the first
        // ota_1 trial fails, without having its own durable metadata record.
        // Unknown bytes cannot establish that absence; preserve them and stop.
        if (opaque_entry) return ESP_ERR_INVALID_STATE;
        result.kind = OtaBootKind::kUnrecordedFallback;
    } else {
        if (!KnownState(result.state) || result.state == ESP_OTA_IMG_INVALID || result.state == ESP_OTA_IMG_ABORTED)
            return ESP_ERR_INVALID_STATE;
        result.kind = OtaBootKind::kRecorded;
    }
    *out = result;
    return ESP_OK;
}

}  // namespace wqn::runtime
