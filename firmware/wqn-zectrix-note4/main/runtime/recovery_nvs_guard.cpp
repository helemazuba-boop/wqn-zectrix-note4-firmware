#include "nvs.h"
#include "runtime/storage_evidence.h"
#include "services/storage_service.h"

namespace {
// WiFi nvs_enable=0 does not disable PHY calibration persistence. Guard the
// NVS API boundary (a different object), not the same-object PHY helper call.
// The already-authorized recovery reset and future controlled publication
// remain on the sole storage owner; this guard grants no new write authority.
bool RefuseRecoveryWrite(nvs_open_mode_t mode)
{
    return mode != NVS_READONLY && wqn::runtime::IsStorageEvidenceBootModeActive() &&
        !wqn::services::IsStorageServiceTask();
}
}

extern "C" esp_err_t __real_nvs_open(const char*, nvs_open_mode_t, nvs_handle_t*);
extern "C" esp_err_t __real_nvs_open_from_partition(const char*, const char*, nvs_open_mode_t, nvs_handle_t*);

extern "C" esp_err_t __wrap_nvs_open(const char* name, nvs_open_mode_t mode, nvs_handle_t* handle)
{
    if (RefuseRecoveryWrite(mode)) {
        if (handle != nullptr) *handle = 0;
        return ESP_ERR_NVS_READ_ONLY;
    }
    return __real_nvs_open(name, mode, handle);
}
extern "C" esp_err_t __wrap_nvs_open_from_partition(
    const char* partition, const char* name, nvs_open_mode_t mode, nvs_handle_t* handle)
{
    if (RefuseRecoveryWrite(mode)) {
        if (handle != nullptr) *handle = 0;
        return ESP_ERR_NVS_READ_ONLY;
    }
    return __real_nvs_open_from_partition(partition, name, mode, handle);
}
