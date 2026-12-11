#pragma once

#include <cstdint>

#include "esp_err.h"

namespace wqn::power {

enum class TimerWakeSource : uint8_t {
    kDisabled = 0,
    kPcf8563,
    kEsp32,
    kCalendarAlarmWithBackup,
};

struct WakeArmResult {
    esp_err_t error = ESP_FAIL;
    uint64_t wake_gpio_mask = 0;
    uint64_t active_gpio_mask = 0;
    TimerWakeSource timer_source = TimerWakeSource::kDisabled;
};

void SetPcf8563WakeAvailable(bool available);
void CaptureWakeContext();
WakeArmResult ArmWakeSources(uint32_t timer_wakeup_seconds, int64_t deadline_us);
WakeArmResult ArmNightWakeSources(int64_t wake_unix, int64_t deadline_us);
// Run at boot before automatic ESP-PM, audio, sync or the UI start.
void CompleteNightWake(bool allow_early_wait);
bool SuppressHeldNightWakeButton(unsigned gpio);
void DisarmWakeSources();
void DisarmWakeSources(int64_t deadline_us);
const char* TimerWakeSourceName(TimerWakeSource source);

}  // namespace wqn::power
