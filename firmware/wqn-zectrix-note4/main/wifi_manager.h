#pragma once

#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "power/sleep_protocol.h"

namespace wqn {

enum class WifiStationEvent : uint8_t {
    kStarted,
    kAssociated,
    kGotIp,
    kDisconnected,
};

using WifiStationEventSink = void (*)(WifiStationEvent event, int reason, int rssi, uint32_t generation);

esp_err_t StartWifiStationIfEnabled();
// memory_only is used by boot recovery; driver NVS is disabled before init
// and configuration storage is RAM. The policy cannot change after startup.
esp_err_t StartWifiWithCredentials(const char* ssid, const char* password, bool memory_only = false);
esp_err_t ConnectWifiStationNow();
esp_err_t DisconnectWifiStationNow();
esp_err_t StopWifiStationRadio();
esp_err_t StartWifiStationRadio();
// Interactive voice/cloud work needs deterministic uplink latency.  The
// connectivity service disables modem sleep while an interactive demand is
// active and restores it for background/idle operation.
esp_err_t SetWifiStationPowerSaveEnabled(bool enabled);
bool IsWifiStationConnected();
bool IsWifiStationInitialized();
void SetWifiStationEventSink(WifiStationEventSink sink);
uint32_t GetWifiStationGeneration();

// True for disconnect reasons that mean the credential/AP itself is unusable
// (auth failure, AP not found) rather than transient signal loss. The
// connectivity service uses this to pivot to a backup credential immediately
// instead of burning fast retries on a dead slot.
bool IsWifiCredentialFailureReason(int reason);

// Returns the connected AP's RSSI (dBm, e.g. -65), or 0 if not connected/WiFi disabled.
int GetWifiRssi();

// Cumulative radio-on time in ms across deep-sleep cycles (RTC-retained).
// The PowerCoordinator prints it at every deep-sleep commit so battery drain
// can be attributed to radio-on time without external instrumentation.
uint32_t GetWifiRadioOnTotalMs();

esp_err_t PrepareConnectivityForSleep(const power::PrepareSleepCommand& command);
void RollbackConnectivityAfterSleepAbort();

}  // namespace wqn
