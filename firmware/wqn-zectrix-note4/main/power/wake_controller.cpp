#include "power/wake_controller.h"

#include <atomic>
#include <ctime>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pcf8563.h"
#include "power/night_sleep.h"
#include "power_manager.h"
#include "runtime/wall_clock.h"
#include "runtime/wake_context.h"
#include "runtime/task_delay.h"

namespace {

constexpr char kTag[] = "wqn_wake";
constexpr gpio_num_t kConfirmWake = GPIO_NUM_0;
constexpr gpio_num_t kDownPowerWake = GPIO_NUM_18;
constexpr gpio_num_t kRtcIntWake = GPIO_NUM_5;
constexpr gpio_num_t kChargeDetectWake = GPIO_NUM_2;
constexpr gpio_num_t kChargeFullWake = GPIO_NUM_1;
constexpr uint64_t kUserInputWakeMask =
    (1ULL << kConfirmWake) | (1ULL << kDownPowerWake);
constexpr uint64_t kRtcWakeMask = 1ULL << kRtcIntWake;
constexpr uint64_t kChargeFullWakeMask = 1ULL << kChargeFullWake;
constexpr uint64_t kExternalPowerWakeMask =
    (1ULL << kChargeDetectWake) | kChargeFullWakeMask;
constexpr uint64_t kWakeMask =
    kUserInputWakeMask | kRtcWakeMask | kExternalPowerWakeMask;
constexpr uint32_t kStuckWakeLineDenialThreshold = 3;

constexpr uint64_t WakeMaskForChargeFullStatus(bool charge_full_asserted)
{
    return charge_full_asserted
        ? kWakeMask & ~kChargeFullWakeMask
        : kWakeMask;
}

static_assert(
    (WakeMaskForChargeFullStatus(true) & kChargeFullWakeMask) == 0);
static_assert(
    (WakeMaskForChargeFullStatus(false) & kChargeFullWakeMask) != 0);

std::atomic<bool> g_pcf8563_available{false};
uint64_t g_last_active_wake_line_mask = 0;
uint32_t g_repeated_active_wake_line_denials = 0;
uint64_t g_night_wake_buttons = 0;

void RecordActiveWakeLineDenial(uint64_t active_mask, const char* phase)
{
    if (active_mask == g_last_active_wake_line_mask) {
        ++g_repeated_active_wake_line_denials;
    } else {
        g_last_active_wake_line_mask = active_mask;
        g_repeated_active_wake_line_denials = 1;
    }
    ESP_LOGW(
        kTag,
        "wake line active %s arm: mask=0x%llx repeated=%u",
        phase,
        static_cast<unsigned long long>(active_mask),
        static_cast<unsigned>(g_repeated_active_wake_line_denials));
    if (g_repeated_active_wake_line_denials ==
        kStuckWakeLineDenialThreshold) {
        ESP_LOGE(
            kTag,
            "wake line appears stuck across %u sleep attempts: mask=0x%llx; deep sleep remains denied",
            static_cast<unsigned>(kStuckWakeLineDenialThreshold),
            static_cast<unsigned long long>(active_mask));
    }
}

void ResetActiveWakeLineDenialTracking()
{
    g_last_active_wake_line_mask = 0;
    g_repeated_active_wake_line_denials = 0;
}

uint64_t ActiveLowWakePins(uint64_t wake_mask)
{
    uint64_t active_mask = 0;
    constexpr gpio_num_t pins[] = {
        kConfirmWake,
        kDownPowerWake,
        kRtcIntWake,
        kChargeDetectWake,
        kChargeFullWake,
    };
    for (gpio_num_t pin : pins) {
        const uint64_t pin_mask = 1ULL << pin;
        if ((wake_mask & pin_mask) != 0 && gpio_get_level(pin) == 0) {
            active_mask |= 1ULL << pin;
        }
    }
    return active_mask;
}

bool DeadlineExpired(int64_t deadline_us)
{
    return deadline_us > 0 && esp_timer_get_time() >= deadline_us;
}

bool WaitForWakeLineSettle(int64_t deadline_us)
{
    constexpr int64_t kMaxDelayUs =
        (int64_t{wqn::runtime::MinimumDelayTicks<2>()} * 1000000 +
         configTICK_RATE_HZ - 1) / configTICK_RATE_HZ;
    // Reserve the coarse RTOS wait before starting it. A late scheduler wake
    // still fails the post-check instead of accepting an expired arm result.
    if (deadline_us > 0 && deadline_us - esp_timer_get_time() <= kMaxDelayUs) {
        return false;
    }
    wqn::runtime::DelayAtLeastMs<2>();
    return !DeadlineExpired(deadline_us);
}

// [sleep-wake-fix] On ESP32-S3 there is no deep-sleep GPIO wakeup
// (SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP is absent), so RTC_GPIO_TRIG_EN is the
// light-sleep-only wakeup master switch: rtc_sleep_start() writes it straight
// into RTC_CNTL_WAKEUP_ENA, while gpio_wakeup_enable() only programs the
// per-pad level/intr type. esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL)
// clears it (the ALL branch only does `s_config.wakeup_triggers = 0`), and
// button_input.cpp arms the pads exactly once at boot -- so a single
// deep-sleep transaction would otherwise leave light sleep unable to wake on a
// key press for the rest of the boot. Re-arming is idempotent and cheap.
// Deep sleep passes allow_sleep_rejection=false, so this bit stays inert there;
// light sleep passes true, so a held key correctly rejects sleep entry.
void RestoreLightSleepGpioWake()
{
    for (gpio_num_t pin : {kConfirmWake, kDownPowerWake}) {
        const esp_err_t result = gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
        if (result != ESP_OK) {
            ESP_LOGW(kTag, "re-arm light-sleep wake for GPIO%d failed: %s",
                     static_cast<int>(pin), esp_err_to_name(result));
        }
    }
    const esp_err_t result = esp_sleep_enable_gpio_wakeup();
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "re-arm light-sleep GPIO wakeup failed: %s",
                 esp_err_to_name(result));
    }
}

// Re-arms the light-sleep key wakeup on every exit path of ArmWakeSources,
// including the early returns that used to leave the source cleared.
struct WakeSourceScope {
    ~WakeSourceScope() { RestoreLightSleepGpioWake(); }
};

}  // namespace

namespace wqn::power {

void SetPcf8563WakeAvailable(bool available)
{
    g_pcf8563_available.store(available, std::memory_order_release);
}

void CaptureWakeContext()
{
    Pcf8563InterruptFlags flags;
    const bool valid = g_pcf8563_available.load(std::memory_order_acquire) &&
        Pcf8563ReadInterruptFlags(&flags);
    runtime::CaptureWakeContext(
        kUserInputWakeMask,
        kRtcWakeMask,
        valid,
        valid && flags.alarm,
        valid && flags.timer);
}

static WakeArmResult ArmWakeSourcesImpl(
    uint32_t timer_wakeup_seconds, int64_t wake_unix, int64_t deadline_us)
{
    WakeArmResult result;
    const bool charge_full_asserted = gpio_get_level(kChargeFullWake) == 0;
    result.wake_gpio_mask = WakeMaskForChargeFullStatus(charge_full_asserted);
    // /STDBY can remain low after USB removal on Note4. EXT1 ANY_LOW cannot
    // arm an already-low line, and the charge-complete signal is not needed
    // to detect charger insertion: CHRG_L remains armed for that purpose.
    // Preserve the polarity and omit only this asserted status line for the
    // current sleep transaction.
    if (charge_full_asserted) {
        ESP_LOGW(
            kTag,
            "/STDBY already asserted; omitted GPIO1 from this EXT1 wake mask");
    }
    // Clear only the sources this transaction owns. ESP_SLEEP_WAKEUP_ALL also
    // clears RTC_GPIO_TRIG_EN, the light-sleep key wakeup master switch; see
    // RestoreLightSleepGpioWake().
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    WakeSourceScope wake_scope;

    if (DeadlineExpired(deadline_us)) {
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }

    const bool pcf_available = g_pcf8563_available.load(std::memory_order_acquire);
    if (pcf_available && !Pcf8563DisableTimerWakeAndClearFlags(deadline_us)) {
        ESP_LOGE(kTag, "cannot clear PCF8563 AF/TF before wake assembly");
        result.error = DeadlineExpired(deadline_us) ? ESP_ERR_TIMEOUT : ESP_FAIL;
        return result;
    }

    // AF/TF are cleared before sampling the active-low line. A button pressed
    // during this window is also an ordinary, fully rolled-back sleep denial.
    if (!WaitForWakeLineSettle(deadline_us)) {
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }
    result.active_gpio_mask = ActiveLowWakePins(result.wake_gpio_mask);
    if (DeadlineExpired(deadline_us)) {
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }
    if (result.active_gpio_mask != 0) {
        RecordActiveWakeLineDenial(result.active_gpio_mask, "before");
        result.error = ESP_ERR_INVALID_STATE;
        return result;
    }

    if (wake_unix != 0) {
        const std::time_t target = wake_unix;
        std::tm alarm = {};
        const int64_t remaining = wake_unix - std::time(nullptr);
        if (remaining < kNightSleepMinimumSeconds ||
            remaining > 24 * 60 * 60 || !pcf_available ||
            gmtime_r(&target, &alarm) == nullptr ||
            !Pcf8563ConfigureCalendarAlarm(alarm.tm_mday, alarm.tm_hour, alarm.tm_min,
                                          deadline_us)) {
            DisarmWakeSources(deadline_us);
            result.error = ESP_ERR_INVALID_STATE;
            return result;
        }
        const int64_t backup_seconds = wake_unix + kNightSleepBackupDelaySeconds -
            std::time(nullptr);
        result.error = backup_seconds > 0
            ? esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(backup_seconds) * 1000000ULL)
            : ESP_ERR_INVALID_STATE;
        if (result.error != ESP_OK) {
            DisarmWakeSources(deadline_us);
            return result;
        }
        result.timer_source = TimerWakeSource::kCalendarAlarmWithBackup;
    } else if (timer_wakeup_seconds > 0) {
        if (pcf_available && timer_wakeup_seconds <= UINT8_MAX &&
            Pcf8563ConfigureTimerWake(
                static_cast<uint8_t>(timer_wakeup_seconds), deadline_us)) {
            result.timer_source = TimerWakeSource::kPcf8563;
        } else {
            if (DeadlineExpired(deadline_us)) {
                DisarmWakeSources(deadline_us);
                result.error = ESP_ERR_TIMEOUT;
                return result;
            }
            if (pcf_available && !Pcf8563DisableTimerWakeAndClearFlags(deadline_us)) {
                ESP_LOGE(kTag, "cannot clear PCF8563 after timer arm failure");
                result.error = DeadlineExpired(deadline_us) ? ESP_ERR_TIMEOUT : ESP_FAIL;
                return result;
            }
            if (DeadlineExpired(deadline_us)) {
                result.error = ESP_ERR_TIMEOUT;
                return result;
            }
            const esp_err_t timer_result = esp_sleep_enable_timer_wakeup(
                static_cast<uint64_t>(timer_wakeup_seconds) * 1000000ULL);
            if (timer_result != ESP_OK) {
                result.error = timer_result;
                return result;
            }
            result.timer_source = TimerWakeSource::kEsp32;
            ESP_LOGI(
                kTag,
                "using ESP32 timer wake: seconds=%u",
                static_cast<unsigned>(timer_wakeup_seconds));
        }
    }

    // Arming the PCF timer is itself fallible. Verify that it did not assert
    // GPIO5 before the ESP32 EXT1 source is assembled.
    if (!WaitForWakeLineSettle(deadline_us)) {
        DisarmWakeSources(deadline_us);
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }
    result.active_gpio_mask = ActiveLowWakePins(result.wake_gpio_mask);
    if (DeadlineExpired(deadline_us)) {
        DisarmWakeSources(deadline_us);
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }
    if (result.active_gpio_mask != 0) {
        RecordActiveWakeLineDenial(result.active_gpio_mask, "after-timer");
        DisarmWakeSources(deadline_us);
        result.error = ESP_ERR_INVALID_STATE;
        return result;
    }

    result.error = esp_sleep_enable_ext1_wakeup(
        result.wake_gpio_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (result.error != ESP_OK) {
        DisarmWakeSources(deadline_us);
        return result;
    }
    if (DeadlineExpired(deadline_us)) {
        DisarmWakeSources(deadline_us);
        result.error = ESP_ERR_TIMEOUT;
        return result;
    }
    ResetActiveWakeLineDenialTracking();
    ESP_LOGI(kTag, "wake sources armed: gpio_mask=0x%llx timer_source=%s timer_sec=%u",
             static_cast<unsigned long long>(result.wake_gpio_mask),
             TimerWakeSourceName(result.timer_source),
             static_cast<unsigned>(timer_wakeup_seconds));
    return result;
}

WakeArmResult ArmWakeSources(uint32_t timer_wakeup_seconds, int64_t deadline_us)
{
    return ArmWakeSourcesImpl(timer_wakeup_seconds, 0, deadline_us);
}

WakeArmResult ArmNightWakeSources(int64_t wake_unix, int64_t deadline_us)
{
    return ArmWakeSourcesImpl(0, wake_unix, deadline_us);
}

void CompleteNightWake(bool allow_early_wait)
{
    const auto& wake = runtime::GetWakeContext();
    // CaptureWakeContext already latched the flags. Clear any alarm left by
    // a reset or an invalid RTC record before starting application services.
    DisarmWakeSources();
    if (wake.night_wake_unix == 0) return;
    g_night_wake_buttons = wake.ext1_status & kUserInputWakeMask;
    if (!allow_early_wait || wake.raw_cause != ESP_SLEEP_WAKEUP_TIMER ||
        !runtime::GetWallClockSnapshot().network_calibrated() ||
        std::time(nullptr) >= wake.night_wake_unix || IsUsbPowered()) return;

    // A fast backup clock may fire first. Reuse light sleep before business
    // startup so the panel and radio stay off while the target is still ahead.
    const uint64_t mask = kUserInputWakeMask | (1ULL << kChargeDetectWake);
    if (esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW) != ESP_OK) return;
    // Attribute a short key press to EXT1 even if it is released before the
    // boot UI can sample it. The ordinary light-sleep GPIO path is restored below.
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    for (;;) {
        const int64_t remaining = wake.night_wake_unix - std::time(nullptr);
        g_night_wake_buttons = ActiveLowWakePins(kUserInputWakeMask);
        if (remaining <= 0 || remaining > 24 * 60 * 60 ||
            g_night_wake_buttons != 0 || IsUsbPowered()) break;
        const uint64_t seconds = remaining < 30 ? remaining : 30;
        if (esp_sleep_enable_timer_wakeup(seconds * 1000000ULL) != ESP_OK ||
            esp_light_sleep_start() != ESP_OK) break;
        const auto cause = esp_sleep_get_wakeup_cause();
        if (cause != ESP_SLEEP_WAKEUP_TIMER) {
            if (cause == ESP_SLEEP_WAKEUP_EXT1)
                g_night_wake_buttons = esp_sleep_get_ext1_wakeup_status() & kUserInputWakeMask;
            break;
        }
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    RestoreLightSleepGpioWake();
}

bool SuppressHeldNightWakeButton(unsigned gpio)
{
    return (g_night_wake_buttons & (1ULL << gpio)) != 0;
}

void DisarmWakeSources()
{
    DisarmWakeSources(0);
}

void DisarmWakeSources(int64_t deadline_us)
{
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    if (g_pcf8563_available.load(std::memory_order_acquire) &&
        !Pcf8563DisableTimerWakeAndClearFlags(deadline_us)) {
        ESP_LOGW(kTag, "PCF8563 rollback clear failed or wake budget exhausted");
    }
    RestoreLightSleepGpioWake();
}

const char* TimerWakeSourceName(TimerWakeSource source)
{
    switch (source) {
        case TimerWakeSource::kDisabled:
            return "disabled";
        case TimerWakeSource::kPcf8563:
            return "pcf8563";
        case TimerWakeSource::kEsp32:
            return "esp32";
        case TimerWakeSource::kCalendarAlarmWithBackup:
            return "pcf8563-alarm+esp32";
        default:
            return "unknown";
    }
}

}  // namespace wqn::power
