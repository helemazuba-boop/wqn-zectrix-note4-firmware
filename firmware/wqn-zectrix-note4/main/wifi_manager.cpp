#include "wifi_manager.h"

#include <atomic>
#include <cstring>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "runtime/memory_diagnostics.h"
#include "runtime/wall_clock.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"

#include <ctime>

#include "storage.h"

namespace {

constexpr char kTag[] = "wqn_wifi";
#if CONFIG_WQN_WIFI_STA_ENABLE
constexpr EventBits_t kWifiConnectedBit = BIT0;

std::atomic<bool> g_initialized{false};
std::atomic<esp_netif_t*> g_station_netif{nullptr};
std::atomic<bool> g_driver_initialized{false};
std::atomic<bool> g_volatile_configuration{false};
std::atomic<bool> g_wifi_handler_registered{false};
std::atomic<bool> g_ip_handler_registered{false};
std::atomic<uint32_t> g_station_generation{0};
std::atomic<bool> g_wifi_associated{false};
std::atomic<bool> g_wifi_connected{false};
// A credential switch deliberately leaves the current AP. Suppress only the
// matching ASSOC_LEAVE event so the old link cannot consume the new slot's
// retry budget after reconfiguration.
std::atomic<bool> g_reconfigure_disconnect_pending{false};
bool g_sntp_started = false;
std::atomic<bool> g_sleep_quiescing{false};
std::atomic<bool> g_resume_after_sleep_abort{false};
std::atomic<bool> g_power_save_enabled{true};
std::atomic<wqn::WifiStationEventSink> g_event_sink{nullptr};
EventGroupHandle_t g_wifi_event_group = nullptr;

// [power-fix] Radio-on accounting survives deep sleep in RTC memory so the
// PowerCoordinator can print a cumulative total at each deep-sleep commit.
// Plain storage + atomic_ref per the RTC-persisted scalar convention. The
// segment clock uses truncated ms-since-boot; unsigned subtraction stays
// wrap-safe for any single radio-on segment (bounded well under 49 days).
RTC_DATA_ATTR uint32_t g_wifi_radio_on_total_ms = 0;
std::atomic<uint32_t> g_wifi_radio_on_since_ms{0};
std::atomic<bool> g_wifi_radio_on{false};

inline std::atomic_ref<uint32_t> WifiRadioOnTotalMsRef()
{
    return std::atomic_ref<uint32_t>(g_wifi_radio_on_total_ms);
}

void NoteWifiRadioOn()
{
    if (g_wifi_radio_on.load(std::memory_order_acquire)) {
        return;
    }
    g_wifi_radio_on_since_ms.store(
        static_cast<uint32_t>(esp_timer_get_time() / 1000),
        std::memory_order_relaxed);
    g_wifi_radio_on.store(true, std::memory_order_release);
}

void NoteWifiRadioOff()
{
    if (!g_wifi_radio_on.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    const uint32_t segment_ms = now_ms -
        g_wifi_radio_on_since_ms.load(std::memory_order_acquire);
    WifiRadioOnTotalMsRef().fetch_add(segment_ms, std::memory_order_relaxed);
}

const char* DisconnectReasonName(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_ASSOC_EXPIRE:
            return "ASSOC_EXPIRE";
        case WIFI_REASON_AUTH_EXPIRE:
            return "AUTH_EXPIRE";
        case WIFI_REASON_AUTH_FAIL:
            return "AUTH_FAIL";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "BEACON_TIMEOUT";
        case WIFI_REASON_NO_AP_FOUND:
            return "NO_AP_FOUND";
        case WIFI_REASON_CONNECTION_FAIL:
            return "CONNECTION_FAIL";
        case WIFI_REASON_MIC_FAILURE:
            return "MIC_FAILURE";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
            return "4WAY_HANDSHAKE_TIMEOUT";
        case WIFI_REASON_ASSOC_FAIL:
            return "ASSOC_FAIL";
        case WIFI_REASON_ASSOC_LEAVE:
            return "ASSOC_LEAVE";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "HANDSHAKE_TIMEOUT";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
            return "NO_AP_FOUND_COMPATIBLE_SECURITY";
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "NO_AP_FOUND_AUTHMODE_THRESHOLD";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "NO_AP_FOUND_RSSI_THRESHOLD";
        default:
            return "OTHER";
    }
}

void PublishStationEvent(wqn::WifiStationEvent event, uint32_t generation, int reason = 0, int rssi = 0)
{
    const wqn::WifiStationEventSink sink =
        g_event_sink.load(std::memory_order_acquire);
    if (sink != nullptr) {
        sink(event, reason, rssi, generation);
    }
}

bool MatchesConfiguredSsid(const uint8_t* ssid, uint8_t ssid_len)
{
    if (ssid == nullptr || ssid_len == 0 || ssid_len > 32) {
        return true;
    }
    wifi_config_t configured = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &configured) != ESP_OK) {
        return true;
    }
    const size_t configured_len = strnlen(
        reinterpret_cast<const char*>(configured.sta.ssid),
        sizeof(configured.sta.ssid));
    return configured_len == ssid_len &&
        std::memcmp(configured.sta.ssid, ssid, ssid_len) == 0;
}

void TimeSyncCallback(struct timeval* synchronized)
{
    std::time_t now = 0;
    std::time(&now);
    if (synchronized != nullptr) {
        wqn::runtime::NoteSntpTimeSynchronized(synchronized->tv_sec, now);
    }
    char buffer[32] = {};
    std::tm time_info = {};
    localtime_r(&now, &time_info);
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &time_info);
    ESP_LOGI(kTag, "SNTP time synced: %s", buffer);
}

void StartSntpOnce()
{
    if (g_sntp_started) {
        return;
    }

    setenv("TZ", "CST-8", 1);
    tzset();

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    config.sync_cb = TimeSyncCallback;
    const esp_err_t result = esp_netif_sntp_init(&config);
    if (result == ESP_OK || result == ESP_ERR_INVALID_STATE) {
        g_sntp_started = true;
        ESP_LOGI(kTag, "SNTP started");
    } else {
        ESP_LOGW(kTag, "SNTP start failed: %s", esp_err_to_name(result));
    }
}

void WifiEventHandler(void*, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    const uint32_t generation = g_station_generation.load(std::memory_order_acquire);
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(kTag, "WiFi station started");
        PublishStationEvent(wqn::WifiStationEvent::kStarted, generation);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        const auto* event = static_cast<wifi_event_sta_connected_t*>(event_data);
        if (event != nullptr &&
            !MatchesConfiguredSsid(event->ssid, event->ssid_len)) {
            ESP_LOGI(kTag, "ignore stale association from previous credential");
            return;
        }
        g_reconfigure_disconnect_pending.store(false, std::memory_order_release);
        g_wifi_associated.store(true, std::memory_order_release);
        ESP_LOGI(
            kTag,
            "WiFi associated: channel=%u",
            event == nullptr ? 0U : static_cast<unsigned>(event->channel));
        PublishStationEvent(wqn::WifiStationEvent::kAssociated, generation);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const auto* event = static_cast<wifi_event_sta_disconnected_t*>(event_data);
        if (event != nullptr &&
            !MatchesConfiguredSsid(event->ssid, event->ssid_len)) {
            ESP_LOGI(kTag, "ignore stale disconnect from previous credential");
            return;
        }
        g_wifi_associated.store(false, std::memory_order_release);
        g_wifi_connected.store(false, std::memory_order_release);
        if (g_wifi_event_group != nullptr) {
            xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
        }
        ESP_LOGW(
            kTag,
            "WiFi disconnected: reason=%d (%s) rssi=%d",
            event ? event->reason : -1,
            event ? DisconnectReasonName(event->reason) : "NO_EVENT",
            event ? event->rssi : 0);
        wqn::runtime::RecordMemorySnapshot(wqn::runtime::MemoryStage::kWifiDisconnected);
        const bool reconfigure_disconnect =
            g_reconfigure_disconnect_pending.exchange(false, std::memory_order_acq_rel);
        if (reconfigure_disconnect && event != nullptr &&
            event->reason == WIFI_REASON_ASSOC_LEAVE) {
            ESP_LOGI(kTag, "planned credential-switch disconnect ignored");
            return;
        }
        PublishStationEvent(
            wqn::WifiStationEvent::kDisconnected,
            generation,
            event ? event->reason : 0,
            event ? event->rssi : 0);
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<ip_event_got_ip_t*>(event_data);
        if (event == nullptr) {
            ESP_LOGW(kTag, "got IP event without payload");
            return;
        }

        wifi_ap_record_t current_ap = {};
        if (!g_wifi_associated.load(std::memory_order_acquire) ||
            esp_wifi_sta_get_ap_info(&current_ap) != ESP_OK ||
            !MatchesConfiguredSsid(current_ap.ssid, static_cast<uint8_t>(
                strnlen(reinterpret_cast<const char*>(current_ap.ssid), sizeof(current_ap.ssid))))) {
            ESP_LOGI(kTag, "ignore stale IP event without current association");
            return;
        }

        ESP_LOGI(
            kTag,
            "WiFi got IP: ip=" IPSTR " netmask=" IPSTR " gateway=" IPSTR,
            IP2STR(&event->ip_info.ip),
            IP2STR(&event->ip_info.netmask),
            IP2STR(&event->ip_info.gw));
        wqn::runtime::RecordMemorySnapshot(wqn::runtime::MemoryStage::kWifiGotIp);
        g_wifi_connected.store(true, std::memory_order_release);
        if (g_wifi_event_group != nullptr) {
            xEventGroupSetBits(g_wifi_event_group, kWifiConnectedBit);
        }
        StartSntpOnce();
        PublishStationEvent(wqn::WifiStationEvent::kGotIp, generation);
    }
}

esp_err_t RegisterHandlers()
{
    if (!g_wifi_handler_registered.load(std::memory_order_acquire)) {
        ESP_RETURN_ON_ERROR(
            esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &WifiEventHandler, nullptr, nullptr),
            kTag,
            "register WiFi event handler");
        g_wifi_handler_registered.store(true, std::memory_order_release);
    }
    if (!g_ip_handler_registered.load(std::memory_order_acquire)) {
        ESP_RETURN_ON_ERROR(
            esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &WifiEventHandler, nullptr, nullptr),
            kTag,
            "register IP event handler");
        g_ip_handler_registered.store(true, std::memory_order_release);
    }
    return ESP_OK;
}
#endif

}  // namespace

namespace wqn {

esp_err_t StartWifiWithCredentials(const char* ssid, const char* password, bool memory_only)
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (g_sleep_quiescing.load(std::memory_order_acquire)) {
        ESP_LOGW(kTag, "WiFi start rejected during sleep quiesce");
        return ESP_ERR_INVALID_STATE;
    }
    if (ssid == nullptr || ssid[0] == '\0') {
        ESP_LOGW(kTag, "cannot start WiFi: empty SSID");
        return ESP_ERR_INVALID_ARG;
    }
    const size_t ssid_length = strnlen(ssid, 33);
    const size_t password_length = password == nullptr ? 0 : strnlen(password, 65);
    if (ssid_length > 32 || password_length > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    if (g_driver_initialized.load(std::memory_order_acquire) &&
        memory_only != g_volatile_configuration.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (g_initialized.load(std::memory_order_acquire)) {
        ESP_LOGI(kTag, "WiFi already initialized, switching to new credentials");
        // [slot-pivot] The radio may be stopped when the connectivity service
        // pivots slots right after a backoff (esp_wifi_stop leaves the driver
        // initialized but not started). esp_wifi_disconnect then returns
        // ESP_ERR_WIFI_NOT_STARTED, which is fine -- there is nothing to drop.
        g_reconfigure_disconnect_pending.store(true, std::memory_order_release);
        const esp_err_t disconnect_result = esp_wifi_disconnect();
        if (disconnect_result != ESP_OK && disconnect_result != ESP_ERR_WIFI_NOT_STARTED &&
            disconnect_result != ESP_ERR_WIFI_NOT_CONNECT) {
            g_reconfigure_disconnect_pending.store(false, std::memory_order_release);
            ESP_RETURN_ON_ERROR(disconnect_result, kTag, "disconnect before reconfigure");
        }
        if (disconnect_result != ESP_OK) {
            g_reconfigure_disconnect_pending.store(false, std::memory_order_release);
        }
        g_wifi_associated.store(false, std::memory_order_release);
        g_wifi_connected.store(false, std::memory_order_release);
        // [reconfig-fix] The event group has process lifetime: event-loop and
        // external waiter tasks may still hold its handle during reconfigure.
        // Reset connection state in place instead of deleting their object.
        if (g_wifi_event_group != nullptr) {
            xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
        }
    } else {
        // Keep completed initialization across failures in later steps. The
        // default STA helper asserts if its interface key already exists;
        // provisioning may also have created that interface before handoff.
        ESP_RETURN_ON_ERROR(esp_netif_init(), kTag, "init esp-netif");
        esp_err_t event_loop_result = esp_event_loop_create_default();
        if (event_loop_result != ESP_OK && event_loop_result != ESP_ERR_INVALID_STATE) {
            ESP_RETURN_ON_ERROR(event_loop_result, kTag, "create default event loop");
        }
        if (g_station_netif.load(std::memory_order_acquire) == nullptr) {
            esp_netif_t* station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (station == nullptr) station = esp_netif_create_default_wifi_sta();
            if (station == nullptr) return ESP_ERR_NO_MEM;
            g_station_netif.store(station, std::memory_order_release);
        }
        wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
        if (memory_only) init_config.nvs_enable = 0;
        // [prov-handoff] WiFi 驱动全程只 init 一次、常驻不 deinit（官方
        // esp-wifi-connect 范式）。配网（provision_manager::StartSoftAp）已
        // 在 APSTA 模式下调过 esp_wifi_init()，这里会返回
        // ESP_ERR_INVALID_STATE —— 复用活着的驱动即可，不要重 init。
        // 无配网路径下返回 ESP_OK，行为不变。
        if (!g_driver_initialized.load(std::memory_order_acquire)) {
            const esp_err_t init_ret = esp_wifi_init(&init_config);
            if (init_ret != ESP_OK && init_ret != ESP_ERR_INVALID_STATE) {
                ESP_RETURN_ON_ERROR(init_ret, kTag, "init WiFi");
            }
            // Recovery may only use a driver whose NVS-disabled initialization
            // this owner completed. An unknown live driver is not admissible.
            if (memory_only && init_ret != ESP_OK) return ESP_ERR_INVALID_STATE;
            g_volatile_configuration.store(memory_only, std::memory_order_release);
            g_driver_initialized.store(true, std::memory_order_release);
        }
        ESP_RETURN_ON_ERROR(RegisterHandlers(), kTag, "register WiFi handlers");
    }

    if (memory_only)
        ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), kTag, "set volatile WiFi storage");

    // [prov-handoff] A reused driver may still be in APSTA mode after portal
    // teardown. Restore STA on every handoff, including re-provisioning.
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), kTag, "set WiFi STA mode");

    if (g_wifi_event_group == nullptr) {
        g_wifi_event_group = xEventGroupCreate();
        if (g_wifi_event_group == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    wifi_config_t wifi_config = {};
    std::memcpy(wifi_config.sta.ssid, ssid, ssid_length);
    if (password != nullptr && password[0] != '\0') {
        std::memcpy(wifi_config.sta.password, password, password_length);
    }
    wifi_config.sta.threshold.authmode =
        (password == nullptr || password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), kTag, "set WiFi STA config");
    // Publish the new generation only after the driver accepts its identity.
    // A disconnect emitted by the previous configuration retains its old one.
    g_station_generation.fetch_add(1, std::memory_order_acq_rel);
    const wifi_ps_type_t power_save =
        g_power_save_enabled.load(std::memory_order_acquire)
        ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(power_save), kTag, "set WiFi power save");
    const esp_err_t start_result = esp_wifi_start();
    ESP_RETURN_ON_ERROR(start_result, kTag, "start WiFi");
    NoteWifiRadioOn();

    g_initialized.store(true, std::memory_order_release);
    ESP_LOGI(kTag, "WiFi station started with SSID: %s", ssid);
    return ESP_OK;
#else
    (void)ssid;
    (void)password;
    (void)memory_only;
    ESP_LOGI(kTag, "WiFi station disabled by CONFIG_WQN_WIFI_STA_ENABLE");
    return ESP_OK;
#endif
}

esp_err_t StartWifiStationIfEnabled()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (g_sleep_quiescing.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (g_initialized.load(std::memory_order_acquire)) {
        return ESP_OK;
    }

    std::string ssid;
    std::string password;

    // Layer 1: Try runtime NVS credentials first (from provisioning or settings page)
    if (wqn::LoadWifiCredentials(&ssid, &password) == ESP_OK && !ssid.empty()) {
        ESP_LOGI(kTag, "using runtime WiFi credentials from NVS (SSID=%s)", ssid.c_str());
        return StartWifiWithCredentials(ssid.c_str(), password.c_str());
    }

    // Layer 2: Fall back to compile-time sdkconfig credentials (developer-only, local-only)
    if (std::strlen(CONFIG_WQN_WIFI_SSID) > 0) {
        ESP_LOGI(kTag, "using compile-time WiFi credentials from sdkconfig (SSID=%s)", CONFIG_WQN_WIFI_SSID);
        return StartWifiWithCredentials(CONFIG_WQN_WIFI_SSID, CONFIG_WQN_WIFI_PASSWORD);
    }

    // Layer 3: No credentials available; caller should start provisioning mode
    ESP_LOGI(kTag, "no WiFi credentials available; provisioning mode required");
    return ESP_ERR_NOT_FOUND;
#else
    ESP_LOGI(kTag, "WiFi station disabled by CONFIG_WQN_WIFI_STA_ENABLE");
    return ESP_OK;
#endif
}

esp_err_t ConnectWifiStationNow()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (g_sleep_quiescing.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!g_initialized.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    // Defense in depth: ConnectivityService normally suppresses retries in its
    // WaitingIp phase, but never ask ESP-IDF to connect an associated STA even
    // if a stale timer or caller slips through.
    if (g_wifi_associated.load(std::memory_order_acquire)) {
        return ESP_OK;
    }
    wqn::runtime::RecordMemorySnapshot(wqn::runtime::MemoryStage::kWifiConnect);
    const esp_err_t result = esp_wifi_connect();
    return result == ESP_ERR_WIFI_CONN ? ESP_OK : result;
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t DisconnectWifiStationNow()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (!g_initialized.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = esp_wifi_disconnect();
    if (result == ESP_OK || result == ESP_ERR_WIFI_NOT_CONNECT ||
        result == ESP_ERR_WIFI_NOT_STARTED) {
        g_wifi_associated.store(false, std::memory_order_release);
        return ESP_OK;
    }
    return result;
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t StopWifiStationRadio()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (!g_initialized.load(std::memory_order_acquire)) {
        return ESP_OK;
    }
    const esp_err_t result = esp_wifi_stop();
    if (result == ESP_OK || result == ESP_ERR_WIFI_NOT_STARTED ||
        result == ESP_ERR_WIFI_NOT_INIT) {
        NoteWifiRadioOff();
        g_wifi_associated.store(false, std::memory_order_release);
        g_wifi_connected.store(false, std::memory_order_release);
        g_reconfigure_disconnect_pending.store(false, std::memory_order_release);
        if (g_wifi_event_group != nullptr) {
            xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
        }
        return ESP_OK;
    }
    return result;
#else
    return ESP_OK;
#endif
}

esp_err_t StartWifiStationRadio()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (g_sleep_quiescing.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!g_initialized.load(std::memory_order_acquire)) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t start_result = esp_wifi_start();
    if (start_result == ESP_OK) {
        NoteWifiRadioOn();
        const wifi_ps_type_t mode =
            g_power_save_enabled.load(std::memory_order_acquire)
            ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
        const esp_err_t ps_result = esp_wifi_set_ps(mode);
        if (ps_result == ESP_OK) {
            ESP_LOGI(kTag, "WiFi power save after radio start: %s",
                     mode == WIFI_PS_NONE ? "disabled" : "min-modem");
        } else {
            ESP_LOGW(kTag, "WiFi power save after radio start failed: %s",
                     esp_err_to_name(ps_result));
        }
    }
    return start_result;
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t SetWifiStationPowerSaveEnabled(bool enabled)
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    g_power_save_enabled.store(enabled, std::memory_order_release);
    if (!g_initialized.load(std::memory_order_acquire)) {
        // StartWifiWithCredentials applies the requested mode after the driver
        // is initialized and before the station starts.
        return ESP_OK;
    }
    const wifi_ps_type_t mode = enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    const esp_err_t result = esp_wifi_set_ps(mode);
    if (result == ESP_ERR_WIFI_NOT_STARTED) {
        // The desired mode is retained above and applied immediately after
        // StartWifiStationRadio brings the radio back up.
        return ESP_OK;
    }
    if (result == ESP_OK) {
        ESP_LOGI(kTag, "WiFi power save: %s", enabled ? "min-modem" : "disabled");
    }
    return result;
#else
    (void)enabled;
    return ESP_OK;
#endif
}

bool IsWifiStationConnected()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    return g_wifi_connected.load(std::memory_order_acquire);
#else
    return false;
#endif
}

bool IsWifiStationInitialized()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    return g_initialized.load(std::memory_order_acquire);
#else
    return false;
#endif
}

bool IsWifiCredentialFailureReason(int reason)
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    switch (reason) {
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_ASSOC_FAIL:
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return true;
        default:
            return false;
    }
#else
    (void)reason;
    return false;
#endif
}

uint32_t GetWifiStationGeneration()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    return g_station_generation.load(std::memory_order_acquire);
#else
    return 0;
#endif
}

void SetWifiStationEventSink(WifiStationEventSink sink)
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    g_event_sink.store(sink, std::memory_order_release);
#else
    (void)sink;
#endif
}

int GetWifiRssi()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (!g_wifi_connected.load(std::memory_order_acquire)) {
        return 0;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
#else
    return 0;
#endif
}

esp_err_t PrepareConnectivityForSleep(const power::PrepareSleepCommand& command)
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    if (command.deadline_us > 0 && esp_timer_get_time() >= command.deadline_us) {
        return ESP_ERR_TIMEOUT;
    }

    g_sleep_quiescing.store(true, std::memory_order_release);
    g_resume_after_sleep_abort.store(
        g_wifi_radio_on.load(std::memory_order_acquire),
        std::memory_order_release);
    if (!g_initialized.load(std::memory_order_acquire)) {
        return ESP_OK;
    }

    const esp_err_t result = esp_wifi_stop();
    if (result != ESP_OK && result != ESP_ERR_WIFI_NOT_STARTED &&
        result != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(kTag, "WiFi stop for sleep failed: %s", esp_err_to_name(result));
        return result;
    }
    NoteWifiRadioOff();
    g_wifi_connected.store(false, std::memory_order_release);
    g_wifi_associated.store(false, std::memory_order_release);
    g_reconfigure_disconnect_pending.store(false, std::memory_order_release);
    if (g_wifi_event_group != nullptr) {
        xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
    }
    ESP_LOGI(kTag, "connectivity prepared for sleep: generation=%u",
             static_cast<unsigned>(command.generation));
    return ESP_OK;
#else
    (void)command;
    return ESP_OK;
#endif
}

void RollbackConnectivityAfterSleepAbort()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    const bool resume = g_resume_after_sleep_abort.exchange(false, std::memory_order_acq_rel);
    g_sleep_quiescing.store(false, std::memory_order_release);
    if (!resume || !g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    const esp_err_t result = esp_wifi_start();
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "WiFi restart after sleep rollback failed: %s", esp_err_to_name(result));
        return;
    }
    NoteWifiRadioOn();
    ESP_LOGI(kTag, "connectivity sleep preparation rolled back");
#endif
}

uint32_t GetWifiRadioOnTotalMs()
{
#if CONFIG_WQN_WIFI_STA_ENABLE
    uint32_t total = WifiRadioOnTotalMsRef().load(std::memory_order_relaxed);
    if (g_wifi_radio_on.load(std::memory_order_acquire)) {
        const uint32_t now_ms =
            static_cast<uint32_t>(esp_timer_get_time() / 1000);
        total += now_ms -
            g_wifi_radio_on_since_ms.load(std::memory_order_acquire);
    }
    return total;
#else
    return 0;
#endif
}

}  // namespace wqn
