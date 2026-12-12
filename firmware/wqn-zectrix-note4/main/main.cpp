#include <string>

#include "ai_session.h"
#include "audio_selftest.h"
#include "board_zectrix_note4.h"
#include "config.h"
#include "contract_fixtures.h"
#include "device_ui.h"
#include "diagnostics.h"
#include "driver/uart.h"
#include "esp_ota_ops.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "services/sync_service.h"
#include "power_manager.h"
#include "opencode_session.h"
#include "power/rtc_timekeep.h"
#include "power/wake_controller.h"
#include "runtime/sleep_coordinator.h"
#include "runtime/storage_schema.h"
#include "runtime/ota_boot_state.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_preservation_boot.h"
#include "runtime/memory_diagnostics.h"
#include "runtime/fault_diagnostics.h"
#include "runtime/wake_context.h"
#include "sdkconfig.h"
#include "services/audio_service.h"
#include "services/connectivity_service.h"
#include "storage.h"
#include "wqn_api.h"

namespace {

constexpr char kTag[] = "wqn_main";

void LogTokenState()
{
    std::string token;
    const esp_err_t result = wqn::LoadAccessToken(&token);
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "access token load failed: %s", esp_err_to_name(result));
        return;
    }

    if (token.empty()) {
        ESP_LOGI(kTag, "not paired: no stored access token");
    } else if (!wqn::IsValidAccessToken(token)) {
        ESP_LOGW(kTag, "stored access token has invalid shape");
    } else {
        ESP_LOGI(kTag, "paired token present: %s", wqn::MaskTokenForLog(token).c_str());
    }
}

void LogWifiCredentialState()
{
    std::string ssid;
    std::string password;
    const esp_err_t result = wqn::LoadWifiCredentials(&ssid, &password);
    if (result == ESP_OK && !ssid.empty()) {
        ESP_LOGI(kTag, "WiFi credentials stored: SSID=%s", ssid.c_str());
    } else {
        ESP_LOGI(kTag, "WiFi credentials: none stored (first boot or factory reset)");
    }
}

esp_err_t ConfirmRunningApp(bool local_health_ok)
{
    wqn::runtime::OtaBootState before;
    esp_err_t result = wqn::runtime::ReadOtaBootState(&before);
    if (result != ESP_OK) return result;
    if (before.kind == wqn::runtime::OtaBootKind::kUnresolved) return ESP_ERR_INVALID_STATE;
    if (before.state != ESP_OTA_IMG_NEW && before.state != ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(kTag, "running app needs no OTA confirmation: kind=%d state=%lu",
                 static_cast<int>(before.kind), static_cast<unsigned long>(before.state));
        return ESP_OK;
    }
    if (!local_health_ok) {
        ESP_LOGE(kTag, "OTA confirmation refused: local contract self-test failed");
        return ESP_ERR_INVALID_STATE;
    }
    // SDK mark writes the active metadata entry, which can differ from the
    // running image after bootloader image fallback. Confirm only our entry.
    if (before.selected == nullptr || before.running == nullptr ||
        before.selected->address != before.running->address ||
        before.selected_entry != before.running_entry) return ESP_ERR_INVALID_STATE;
    result = esp_ota_mark_app_valid_cancel_rollback();
    if (result != ESP_OK) return result;
    wqn::runtime::OtaBootState after;
    result = wqn::runtime::ReadOtaBootState(&after);
    if (result != ESP_OK) return result;
    if (after.kind != wqn::runtime::OtaBootKind::kRecorded || after.state != ESP_OTA_IMG_VALID ||
        after.running == nullptr || after.selected == nullptr ||
        after.running->address != before.running->address ||
        after.selected->address != before.running->address ||
        after.running_entry != before.running_entry || after.selected_entry != before.selected_entry ||
        after.running_sequence != before.running_sequence) return ESP_ERR_INVALID_STATE;
    ESP_LOGI(kTag, "running app marked valid and verified: metadata=%d seq=%lu",
             after.running_entry, static_cast<unsigned long>(after.running_sequence));
    return ESP_OK;
}

[[noreturn]] void EnterStorageRecoveryMode(
    esp_err_t error,
    uint32_t observed_generation)
{
    (void)wqn::runtime::EnterStorageEvidenceBootRecovery(error, observed_generation);
    wqn::runtime::RecordFault(wqn::runtime::FaultDomain::kStorage,
        wqn::runtime::FaultPhase::kBootInit, error, 0, observed_generation);
    ESP_LOGE(
        kTag,
        "storage recovery mode: generation_observed=%lu error=%s; business startup blocked",
        static_cast<unsigned long>(observed_generation),
        esp_err_to_name(error));
    const esp_err_t recovery_ui = wqn::ShowStorageRecoveryUi(error);
    if (recovery_ui != ESP_OK) {
        ESP_LOGE(kTag, "storage recovery UI failed: %s", esp_err_to_name(recovery_ui));
    }
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

[[noreturn]] void EnterStoragePreservationMode(esp_err_t reason)
{
    const esp_err_t published = wqn::runtime::EnterStorageEvidenceBootPreservation(reason);
    if (published == ESP_OK) {
        ESP_LOGW(kTag, "pre-NVS preservation: normal storage startup blocked; reason=%s", esp_err_to_name(reason));
        const esp_err_t ui = wqn::ShowStorageRecoveryUi(reason, true);
        if (ui != ESP_OK) ESP_LOGE(kTag, "preservation UI failed: %s", esp_err_to_name(ui));
    } else ESP_LOGE(kTag, "preservation publication failed: %s", esp_err_to_name(published));
    while (true) vTaskDelay(pdMS_TO_TICKS(60000));
}

}  // namespace

extern "C" void app_main(void)
{
    ESP_ERROR_CHECK(wqn::InitZectrixNote4SafePins());
    wqn::runtime::InitFaultDiagnostics();
    // Check before PM can isolate boot inputs. This does not initialize NVS,
    // mount SPIFFS or acknowledge OTA. GPIO0 must not be held across reset.
    bool preservation_requested = false;
    const esp_err_t preservation_check = wqn::runtime::CheckStoragePreservationBoot(&preservation_requested);
    ESP_ERROR_CHECK(wqn::InitPowerHardware(
        wqn::kNote4I2cPort,
        wqn::kNote4I2cSda,
        wqn::kNote4I2cScl,
        wqn::kNote4I2cClockHz));
    wqn::power::CaptureWakeContext();
#if CONFIG_WQN_RTC_TIMEKEEP_ENABLE
    // [rtc-timekeep] Earliest safe wall-clock calibration point: the shared
    // I2C bus and the PCF8563 are up, and nothing downstream (sync deadlines,
    // outbox stamps, retained timer math, UI clock seeding, HTTPS clock
    // gating) has read the system time yet. When this restores a trusted RTC
    // value, SeedClockFromBuildTimeIfNeeded() later becomes a no-op because
    // its reasonableness check passes.
    wqn::power::timekeep::RestoreSystemTimeFromRtc();
#endif
    // Sync admission runs before the UI task. Give every scheduler a
    // reasonable wall-clock lower bound even when RTC restore is disabled or
    // rejected; HTTPS/SNTP can refine it after connectivity is admitted.
    wqn::power::timekeep::SeedSystemTimeFromBuildTimeIfNeeded();
    wqn::power::CompleteNightWake(preservation_check == ESP_OK && !preservation_requested);
    wqn::LogWakeupCause();
    wqn::PrintBootDiagnostics();
    wqn::runtime::InitMemoryDiagnostics();

    // The M3 deep-sleep HIL gate passed. Active SleepLeases hold a shared
    // ESP_PM_NO_LIGHT_SLEEP lock; GPIO17 sleep-mode selection is disabled by
    // the Note4 HAL, so tickless idle may now enter automatic light sleep.
#if CONFIG_PM_ENABLE
    {
        esp_pm_config_t pm_config = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = 40,
            .light_sleep_enable = true,
        };
        ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
        ESP_LOGI(kTag, "automatic light sleep enabled after M3 deep-sleep HIL gate");
    }
#endif
    ESP_ERROR_CHECK(wqn::runtime::InitSleepCoordinator());
    wqn::RefreshUsbPowerSleepPolicy();

    if (preservation_check != ESP_OK || preservation_requested)
        EnterStoragePreservationMode(preservation_check);

    // M7 boot gate: validate storage or finish an explicitly authorized reset
    // (including final marker and intent removal) before any audio, storage,
    // network, UI or synchronization business task can start.
    wqn::runtime::SetFaultBootPhase(wqn::runtime::BootPhase::kStorage);
    const wqn::runtime::StorageSchemaBootResult storage_schema =
        wqn::runtime::EnsureStorageSchema();
    if (storage_schema.action ==
        wqn::runtime::StorageSchemaBootAction::kRestartRequired) {
        ESP_LOGW(
            kTag,
            "storage schema migration complete: generation=%lu reset_id=%s; restarting",
            static_cast<unsigned long>(wqn::runtime::kStorageSchemaGeneration),
            storage_schema.reset_id);
        // A deliberate migration restart must not make the bootloader treat a
        // newly installed OTA image as a failed first boot.
        const bool restart_contract_ok = wqn::RunStorageRestartContractSelfTest();
        const esp_err_t confirmation = restart_contract_ok
            ? ConfirmRunningApp(restart_contract_ok) : ESP_ERR_INVALID_STATE;
        if (confirmation != ESP_OK) {
            // The authorized schema transaction already completed. Preserve
            // it in recovery rather than deliberately rebooting unconfirmed.
            ESP_LOGE(kTag, "OTA confirmation failed after completed schema transaction: %s; restart blocked",
                     esp_err_to_name(confirmation));
            EnterStorageRecoveryMode(confirmation, wqn::runtime::kStorageSchemaGeneration);
        }
        ESP_LOGW(kTag, "storage schema restart now");
        uart_wait_tx_idle_polling(
            static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM));
        esp_restart();
        return;
    }
    if (storage_schema.action ==
        wqn::runtime::StorageSchemaBootAction::kRecoveryRequired) {
        EnterStorageRecoveryMode(
            storage_schema.error,
            storage_schema.observed_generation);
    }

    const esp_err_t storage_init_result = wqn::InitStorage();
    if (storage_init_result != ESP_OK) {
        EnterStorageRecoveryMode(
            storage_init_result,
            wqn::runtime::kStorageSchemaGeneration);
    }
    wqn::NightSleepSettings night_sleep;
    ESP_ERROR_CHECK_WITHOUT_ABORT(wqn::LoadNightSleepSettings(&night_sleep));
    wqn::SetNightSleepSettings(night_sleep);
    // A corrupt/unrecoverable sync checkpoint must enter the same boot-only
    // recovery mode as a failed storage schema, before UI/cloud/audio tasks
    // can accept new work. The preparation step starts no synchronization.
    const esp_err_t sync_boot_result = wqn::services::PrepareSyncServiceAtBoot();
    if (sync_boot_result != ESP_OK) {
        EnterStorageRecoveryMode(
            sync_boot_result,
            wqn::runtime::kStorageSchemaGeneration);
    }
    wqn::runtime::SetFaultBootPhase(wqn::runtime::BootPhase::kServices);
    ESP_ERROR_CHECK(wqn::services::StartAudioService());
    LogTokenState();
    LogWifiCredentialState();

    // [volume] Restore persisted playback volume into the process-wide cache so
    // the first playback after boot uses the user's level, not the 100% default.
    // LoadVolumePercent is a pure read (it must not touch the cache: settings
    // diagnostics and the periodic reload re-read NVS while an async save may
    // be pending); boot is the one place that explicitly seeds the cache.
    {
        int boot_volume = 100;
        if (wqn::LoadVolumePercent(&boot_volume) == ESP_OK) {
            ESP_LOGI(kTag, "playback volume restored: %d%%", boot_volume);
        }
        wqn::SetPlaybackVolumeCache(boot_volume);
    }

    const bool contract_ok = wqn::RunContractFixtureSelfTest();
    if (!contract_ok) {
        ESP_LOGE(kTag, "contract fixture self-test failed; pending OTA cannot be confirmed, normal images retain pairing");
    }

    ESP_ERROR_CHECK(wqn::InitAiSession());
#if CONFIG_WQN_AGENT_ENABLE
    // [agent] Gated with the tier itself: an Agent-disabled build must not
    // start the gateway worker task or reserve its 9 KB static stack.
    ESP_ERROR_CHECK(wqn::InitOpenCodeSession());
#endif

    // Seed the durable sync admission cache, but do not start WiFi here.
    // Connectivity is demand-owned: SyncService, AI and cloud lanes acquire
    // the radio only around actual work, and the last release arms idle-off.
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (!wqn::services::EvaluateSyncWorkAtBoot()) {
        ESP_LOGI(kTag, "scheduled timer wake: connectivity deferred");
    }
#endif

    wqn::runtime::SetFaultBootPhase(wqn::runtime::BootPhase::kUi);
    ESP_ERROR_CHECK(wqn::StartDeviceUiIfEnabled());
    ESP_ERROR_CHECK_WITHOUT_ABORT(wqn::RunAudioSelfTestIfEnabled());

#if CONFIG_WQN_WIFI_STA_ENABLE
    ESP_ERROR_CHECK(wqn::services::StartSyncService());
#else
    ESP_LOGI(kTag, "pairing flow disabled because WiFi STA is disabled");
#endif

    // [ota-health] Hold the boot-owned metadata operation across starting
    // power management, so a normal sleep cannot straddle confirmation.
    auto confirmation_lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kStorage, "startup-confirmation");
    ESP_ERROR_CHECK(confirmation_lease ? ESP_OK : ESP_ERR_INVALID_STATE);
    ESP_ERROR_CHECK(wqn::StartPowerCoordinator());
    // Local startup admissions and contract fixtures define this milestone;
    // offline/unpaired devices need no network or provider round trip.
    ESP_ERROR_CHECK(ConfirmRunningApp(contract_ok));
    wqn::runtime::SetFaultBootPhase(wqn::runtime::BootPhase::kStartupComplete);
    ESP_LOGI(kTag, "firmware initialization complete");
}
