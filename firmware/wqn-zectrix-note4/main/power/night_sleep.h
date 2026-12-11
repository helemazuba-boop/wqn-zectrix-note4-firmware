#pragma once

#include <cstdint>

namespace wqn {

struct NightSleepSettings {
    uint16_t start_minute = 23 * 60;
    uint16_t wake_minute = 7 * 60;
    bool enabled = false;
    bool reminder = true;
};

constexpr int64_t kNightSleepIdleMs = 5 * 60 * 1000;
constexpr int64_t kNightSleepMinimumSeconds = 5 * 60;
constexpr int64_t kNightSleepReminderMs = 30 * 1000;
constexpr int64_t kNightSleepBackupDelaySeconds = 5 * 60;

constexpr bool IsValidNightSleepSettings(NightSleepSettings settings)
{
    return settings.start_minute < 1440 && settings.wake_minute < 1440 &&
        settings.start_minute != settings.wake_minute;
}

// One versioned NVS value, so an interrupted save cannot publish a mixed plan.
constexpr uint32_t EncodeNightSleepSettings(NightSleepSettings settings)
{
    return 0x4e000000U | settings.start_minute |
        (uint32_t{settings.wake_minute} << 11) |
        (uint32_t{settings.enabled} << 22) | (uint32_t{settings.reminder} << 23);
}

constexpr NightSleepSettings DecodeNightSleepSettings(uint64_t raw)
{
    if ((raw >> 24) != 0x4e) return {};
    const NightSleepSettings settings{
        static_cast<uint16_t>(raw & 0x7ff),
        static_cast<uint16_t>((raw >> 11) & 0x7ff),
        (raw & (1U << 22)) != 0,
        (raw & (1U << 23)) != 0,
    };
    return IsValidNightSleepSettings(settings) ? settings : NightSleepSettings{};
}

struct NightSleepWindow {
    int64_t start_unix = 0;
    int64_t end_unix = 0;

    constexpr bool AllowsEntry(int64_t now_unix) const
    {
        return now_unix >= start_unix && end_unix - now_unix >= kNightSleepMinimumSeconds;
    }
};

// Returns the current or next window, using the current fixed-offset device timezone.
// The start timestamp identifies the same window on both sides of midnight.
constexpr NightSleepWindow GetNightSleepWindow(
    NightSleepSettings settings, int64_t now_unix, int64_t local_midnight_unix)
{
    if (!settings.enabled || !IsValidNightSleepSettings(settings)) return {};
    constexpr int64_t day_seconds = 24 * 60 * 60;
    int64_t start = local_midnight_unix + settings.start_minute * 60;
    int64_t end = local_midnight_unix + settings.wake_minute * 60;
    if (end < start) {
        if (now_unix < end) start -= day_seconds;
        else end += day_seconds;
    } else if (now_unix >= end) {
        start += day_seconds;
        end += day_seconds;
    }
    return {start, end};
}

}  // namespace wqn
