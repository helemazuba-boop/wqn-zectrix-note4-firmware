// EPD refresh task: double-buffered frame slot, secondary slot for producer-during-render,
// promotion path, dedup. This is the file where the [fix epd-hang] lives.
// Extracted from device_ui.cpp.

#include "ui_internal.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <string>

#include "display_service.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "error_recorder.h"
#include "runtime/sleep_coordinator.h"

#if CONFIG_WQN_INK_MOTION_ENABLE
#include "button_input.h"
#include "navigation_motion.h"
#endif

namespace device_ui_internal {

constexpr char kTag[] = "wqn_ui";

// ---- Global refresh state (definitions live here) --------------------------

bool g_last_rendered_navigation_visible = false;
SemaphoreHandle_t g_refresh_mutex = nullptr;
TaskHandle_t g_refresh_task = nullptr;
QueueHandle_t g_display_result_queue = nullptr;
wqn::UiFrame g_pending_frames[2];
std::string g_pending_signatures[2];
wqn::display::DisplayIntent g_pending_intents[2];
std::atomic<int> g_consumer_index{0};
bool g_refresh_pending = false;
static bool g_refresh_busy = false;
TickType_t g_refresh_due_tick = 0;
RefreshSchedule g_refresh_schedule = RefreshSchedule::kNone;
SecondarySlot g_secondary;
// Physical-display commit metadata: update only after a successful refresh and
// retain it across deep sleep so RefreshFrame does not manufacture a screen
// transition before the driver's trusted RTC-CRC fast path can run.
RTC_DATA_ATTR volatile wqn::UiScreen g_last_rendered_screen =
    wqn::UiScreen::kHome;
wqn::runtime::SleepLease g_display_sleep_lease;
uint32_t g_outstanding_display_intents = 0;
std::array<wqn::display::DisplayRevision, wqn::display::kDisplayResultQueueDepth>
    g_outstanding_display_revisions{};
wqn::display::DisplayRevision g_last_presented_revision =
    wqn::display::kInvalidDisplayRevision;

// ---- Schedule helpers -------------------------------------------------------

int RefreshRank(RefreshSchedule schedule)
{
    switch (schedule) {
        case RefreshSchedule::kConfig:
            return 1;
        case RefreshSchedule::kNavigation:
        case RefreshSchedule::kAi:
            return 2;
        case RefreshSchedule::kClock:
            return 1;
        case RefreshSchedule::kSelection:
            return 2;
        case RefreshSchedule::kTimer:
            return 2;
        case RefreshSchedule::kCoalesced:
            return 2;
        case RefreshSchedule::kCommit:
            return 3;
        case RefreshSchedule::kImmediate:
            return 4;
        case RefreshSchedule::kNone:
        default:
            return 0;
    }
}

const char* RefreshScheduleName(RefreshSchedule schedule)
{
    switch (schedule) {
        case RefreshSchedule::kConfig:
            return "config";
        case RefreshSchedule::kNavigation:
            return "navigation";
        case RefreshSchedule::kAi:
            return "ai";
        case RefreshSchedule::kSelection:
            return "selection";
        case RefreshSchedule::kClock:
            return "clock";
        case RefreshSchedule::kTimer:
            return "timer";
        case RefreshSchedule::kCoalesced:
            return "coalesced";
        case RefreshSchedule::kCommit:
            return "commit";
        case RefreshSchedule::kImmediate:
            return "immediate";
        case RefreshSchedule::kNone:
        default:
            return "none";
    }
}

TickType_t RefreshDelay(RefreshSchedule schedule)
{
    switch (schedule) {
        case RefreshSchedule::kImmediate:
            return 0;
        case RefreshSchedule::kConfig:
            return kConfigRefreshDelay;
        case RefreshSchedule::kAi:
            return kAiRefreshDelay;
        case RefreshSchedule::kNavigation:
        case RefreshSchedule::kSelection:
            return kSelectionRefreshDelay;
        case RefreshSchedule::kClock:
            return kClockRefreshDelay;
        case RefreshSchedule::kTimer:
            return kTimerRefreshDelay;
        case RefreshSchedule::kCoalesced:
            return 0;
        case RefreshSchedule::kCommit:
            return kCommitRefreshDelay;
        case RefreshSchedule::kNone:
        default:
            return 0;
    }
}

bool TickReached(TickType_t now, TickType_t due)
{
    return static_cast<int32_t>(now - due) >= 0;
}

TickType_t TicksUntil(TickType_t now, TickType_t due)
{
    if (TickReached(now, due)) {
        return 0;
    }
    const TickType_t ticks = due - now;
    return ticks > 0 ? ticks : 1;
}

RefreshSchedule StrongerSchedule(RefreshSchedule a, RefreshSchedule b)
{
    if (a == RefreshSchedule::kNone) return b;
    if (b == RefreshSchedule::kNone || a == b) return a;
    if (RefreshRank(a) >= RefreshRank(RefreshSchedule::kCommit) ||
        RefreshRank(b) >= RefreshRank(RefreshSchedule::kCommit)) {
        return RefreshRank(a) >= RefreshRank(b) ? a : b;
    }
    // A schedule selects both urgency and a drawing path. For example, a
    // pending Timer and a new Selection have equal rank, but keeping Timer
    // repaints only Home's clock and then acknowledges the entire new frame.
    // Match EffectiveSchedule's cross-intent rule within a single UI batch:
    // different reasons require composing the complete latest page.
    return RefreshSchedule::kCoalesced;
}

namespace {

using wqn::display::DisplayIntent;
using wqn::display::DisplayResult;
using wqn::display::DisplayRevision;
using wqn::display::DisplayStatus;
using wqn::display::WaveformRequirement;

DisplayRecoveryPolicy g_display_recovery;

#if CONFIG_WQN_GRAY16_TEST_ENABLE
struct Gray16TestRequest {
    uint32_t run_id = 0;
    DisplayRevision base_revision = wqn::display::kInvalidDisplayRevision;
    wqn::Gray16TestMode mode = wqn::Gray16TestMode::kFullFive;
    int64_t deadline_us = 0;
    int64_t cancelled_at_us = -1;
};

constexpr int64_t kGray16TestBudgetUs = 30 * 1000 * 1000;
// Protected by g_refresh_mutex. The slot remains occupied until the owner
// finishes, so repeated Confirm presses never accumulate more work.
Gray16TestRequest g_gray16_test_request;
uint32_t g_gray16_test_run_id = 0;
bool g_gray16_test_base_presented = false;
wqn::Gray16TestMode g_gray16_test_base_mode = wqn::Gray16TestMode::kFullFive;

struct Gray16TestRecoveryTrace {
    uint32_t run_id = 0;
    int64_t cancelled_at_us = -1;
};
Gray16TestRecoveryTrace g_gray16_test_recovery;

struct Gray16WhiteResetSeries {
    uint32_t id = 0;
    DisplayRevision base_revision = wqn::display::kInvalidDisplayRevision;
    wqn::Gray16TestStep step = wqn::Gray16TestStep::kBaselineAndPaint;
    unsigned cycle = 1;
    int64_t deadline_us = 0;
};
constexpr int64_t kGray16WhiteResetSeriesBudgetUs = 60 * 1000 * 1000;
constexpr unsigned kGray16WhiteResetCycles = 3;

// A continuation is valid only while the owner retains the same optical card.
Gray16WhiteResetSeries g_gray16_white_reset_series;

bool Gray16TestBaseCurrentLocked(const Gray16TestRequest& request)
{
    return request.cancelled_at_us < 0 && g_gray16_test_base_presented &&
           request.base_revision == g_last_presented_revision &&
           !g_refresh_pending && !g_refresh_busy && !g_secondary.pending;
}

const char* Gray16TestStopReasonLocked(const Gray16TestRequest& request)
{
    if (request.cancelled_at_us >= 0) return "user-cancel";
    if (g_refresh_pending || g_refresh_busy || g_secondary.pending) return "ui-frame";
    if (!Gray16TestBaseCurrentLocked(request)) return "base-changed";
    if (esp_timer_get_time() >= request.deadline_us) return "deadline";
    return nullptr;
}

bool Gray16TestMayContinue()
{
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const bool current = Gray16TestStopReasonLocked(g_gray16_test_request) == nullptr;
    xSemaphoreGive(g_refresh_mutex);
    return current;
}

void LogGray16TestRestore(DisplayRevision revision, const char* path, int64_t start_us,
                          esp_err_t result, bool rendered)
{
    const bool mono_sync = wqn::IsEpdFramebufferSynchronized();
    const bool restored = result == ESP_OK && rendered && mono_sync;
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const auto recovery = g_gray16_test_recovery;
    if (restored) g_gray16_test_recovery = {};
    xSemaphoreGive(g_refresh_mutex);
    if (recovery.run_id == 0) return;

    const int64_t now_us = esp_timer_get_time();
    const int64_t cancel_to_frame_ms = recovery.cancelled_at_us >= 0
        ? (now_us - recovery.cancelled_at_us) / 1000 : -1;
    ESP_LOGI(kTag, "gray16_test run=%lu event=normal-frame path=%s revision=%llu rendered=%d mono_sync=%d restored=%d frame_ms=%lld cancel_to_frame_ms=%lld result=%s",
             static_cast<unsigned long>(recovery.run_id), path,
             static_cast<unsigned long long>(revision), rendered, mono_sync, restored,
             static_cast<long long>((now_us - start_us) / 1000),
             static_cast<long long>(cancel_to_frame_ms), esp_err_to_name(result));
}

bool Gray16TestPending()
{
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const bool pending = g_gray16_test_request.run_id != 0;
    xSemaphoreGive(g_refresh_mutex);
    return pending;
}

bool RunPendingGray16Test(bool sleep_prepared, std::string* displayed_signature)
{
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const auto request = g_gray16_test_request;
    const char* reason = sleep_prepared ? "sleep-prepared" : Gray16TestStopReasonLocked(request);
    const bool admitted = request.run_id != 0 && reason == nullptr;
    Gray16WhiteResetSeries series;
    if (admitted && wqn::IsGray16WhiteResetMode(request.mode)) {
        const int64_t now_us = esp_timer_get_time();
        const auto& pending = g_gray16_white_reset_series;
        if (pending.id != 0 && pending.base_revision == request.base_revision &&
            now_us < pending.deadline_us) {
            series = pending;
        } else {
            series = {request.run_id, request.base_revision, wqn::Gray16TestStep::kBaselineAndPaint,
                      1, now_us + kGray16WhiteResetSeriesBudgetUs};
        }
        g_gray16_test_request.deadline_us = std::min(request.deadline_us, series.deadline_us);
    }
    xSemaphoreGive(g_refresh_mutex);
    if (request.run_id == 0) return false;

    esp_err_t result = ESP_ERR_NOT_FINISHED;
    if (admitted) {
        auto lease = wqn::runtime::SleepLease::TryAcquire(
            wqn::runtime::SleepBlocker::kDisplay, "gray16-test", __FILE__, __LINE__);
        if (!lease) reason = "sleep-lease";
        if (lease && Gray16TestMayContinue()) {
            xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
            g_gray16_test_recovery = {request.run_id, g_gray16_test_request.cancelled_at_us};
            xSemaphoreGive(g_refresh_mutex);
#if CONFIG_ESP_TASK_WDT_EN
            const bool wdt_subscribed = esp_task_wdt_add(xTaskGetCurrentTaskHandle()) == ESP_OK;
#endif
            // The driver leaves the base pixels in RAM, but the physical
            // image and its mono mirror no longer match after an experiment.
            displayed_signature->clear();
            wqn::NoteEpdActivity();
            if (series.id != 0) {
                ESP_LOGI(kTag, "gray16_test run=%lu series=%lu cycle=%u step=%s",
                         static_cast<unsigned long>(request.run_id),
                         static_cast<unsigned long>(series.id), series.cycle,
                         wqn::Gray16TestStepName(series.step));
            }
            result = wqn::RunGray16Test(request.mode, request.run_id, Gray16TestMayContinue, series.step);
            xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
            const bool restore = result != ESP_OK && Gray16TestBaseCurrentLocked(g_gray16_test_request);
            xSemaphoreGive(g_refresh_mutex);
            if (restore) {
                const int64_t start_us = esp_timer_get_time();
                const esp_err_t recovery = wqn::RefreshEpdFull(false, true);
                LogGray16TestRestore(request.base_revision, "fault-recovery", start_us, recovery, true);
                if (recovery != ESP_OK) {
                    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
                    g_gray16_test_base_presented = false;
                    g_display_recovery.Failed(esp_timer_get_time() / 1000);
                    xSemaphoreGive(g_refresh_mutex);
                }
            }
#if CONFIG_ESP_TASK_WDT_EN
            if (wdt_subscribed) esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
#endif
            wqn::NoteEpdActivity();
        }
    }
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    if (!reason) reason = Gray16TestStopReasonLocked(g_gray16_test_request);
    g_gray16_test_request = {};
    g_gray16_white_reset_series = {};
    if (result == ESP_OK && !reason && series.id != 0) {
        if (series.step != wqn::Gray16TestStep::kResetWhite) {
            g_gray16_white_reset_series = series;
            g_gray16_white_reset_series.step = wqn::Gray16TestStep::kResetWhite;
        } else if (request.mode == wqn::Gray16TestMode::kLocalWhiteReset &&
                   series.cycle < kGray16WhiteResetCycles) {
            g_gray16_white_reset_series = series;
            g_gray16_white_reset_series.step = wqn::Gray16TestStep::kPaint;
            ++g_gray16_white_reset_series.cycle;
        }
    }
    const auto continuation = g_gray16_white_reset_series;
    xSemaphoreGive(g_refresh_mutex);
    if (series.id != 0) {
        ESP_LOGI(kTag, "gray16_test run=%lu series=%lu next=%s next_cycle=%u",
                 static_cast<unsigned long>(request.run_id),
                 static_cast<unsigned long>(series.id),
                 continuation.id != 0 ? wqn::Gray16TestStepName(continuation.step) : "new-baseline",
                 continuation.cycle);
    }
    if (!reason) reason = result == ESP_OK ? "completed" : "driver-error";
    ESP_LOGI(kTag, "gray16_test run=%lu base_revision=%llu terminal=%s reason=%s",
             static_cast<unsigned long>(request.run_id),
             static_cast<unsigned long long>(request.base_revision), esp_err_to_name(result), reason);
    return true;
}

#endif  // CONFIG_WQN_GRAY16_TEST_ENABLE

void MaybeReleaseDisplayLeaseLocked()
{
    if (!g_refresh_busy && !g_refresh_pending && !g_secondary.pending &&
        g_outstanding_display_intents == 0) {
        g_display_sleep_lease.Reset();
    }
}

bool HasOutstandingRevisionLocked(wqn::display::DisplayRevision revision)
{
    for (const wqn::display::DisplayRevision active : g_outstanding_display_revisions) {
        if (active == revision) {
            return true;
        }
    }
    return false;
}

bool TrackOutstandingRevisionLocked(wqn::display::DisplayRevision revision)
{
    if (revision == wqn::display::kInvalidDisplayRevision ||
        HasOutstandingRevisionLocked(revision)) {
        return false;
    }
    for (wqn::display::DisplayRevision& active : g_outstanding_display_revisions) {
        if (active == wqn::display::kInvalidDisplayRevision) {
            active = revision;
            ++g_outstanding_display_intents;
            return true;
        }
    }
    return false;
}

bool UntrackOutstandingRevisionLocked(wqn::display::DisplayRevision revision)
{
    for (wqn::display::DisplayRevision& active : g_outstanding_display_revisions) {
        if (active == revision) {
            active = wqn::display::kInvalidDisplayRevision;
            if (g_outstanding_display_intents > 0) {
                --g_outstanding_display_intents;
            }
            return true;
        }
    }
    return false;
}

uint32_t RefreshReasonMask(RefreshSchedule schedule)
{
    if (schedule == RefreshSchedule::kNone) {
        return 0;
    }
    return 1U << static_cast<uint8_t>(schedule);
}

constexpr WaveformRequirement StrongerWaveform(WaveformRequirement a, WaveformRequirement b)
{
    return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

constexpr TickType_t EarlierDeadline(TickType_t a, TickType_t b)
{
    return static_cast<int32_t>(a - b) <= 0 ? a : b;
}

constexpr bool HasMultipleReasons(uint32_t reasons)
{
    return reasons != 0 && (reasons & (reasons - 1U)) != 0;
}

static_assert(sizeof(TickType_t) == sizeof(uint32_t),
              "display deadlines require 32-bit FreeRTOS ticks");
static_assert(StrongerWaveform(WaveformRequirement::kPartial,
                              WaveformRequirement::kFull) ==
                  WaveformRequirement::kFull,
              "coalescing must never weaken the waveform");
static_assert(EarlierDeadline(static_cast<TickType_t>(100),
                              static_cast<TickType_t>(120)) == 100,
              "coalescing must retain the earlier deadline");
static_assert(EarlierDeadline(static_cast<TickType_t>(0xfffffff0U),
                              static_cast<TickType_t>(0x10U)) == 0xfffffff0U,
              "deadline ordering must remain correct across tick wrap");

bool PublishDisplayResult(const DisplayResult& result, TickType_t timeout)
{
    if (g_display_result_queue == nullptr ||
        xQueueSend(g_display_result_queue, &result, timeout) != pdTRUE) {
        ESP_LOGE(kTag,
                 "display result delivery failed: revision=%llu status=%d",
                 static_cast<unsigned long long>(result.revision),
                 static_cast<int>(result.status));
        return false;
    }
    return true;
}

DisplayResult SupersededResult(DisplayRevision revision, DisplayRevision replacement)
{
    DisplayResult result;
    result.revision = revision;
    result.status = DisplayStatus::kSuperseded;
    result.presented_revision = g_last_presented_revision;
    result.replacement_revision = replacement;
    result.error = ESP_OK;
    return result;
}

DisplayIntent NewDisplayIntent(
    DisplayRevision revision,
    RefreshSchedule schedule,
    TickType_t deadline,
    WaveformRequirement waveform)
{
    DisplayIntent intent;
    intent.revision = revision;
    intent.waveform = waveform;
    intent.deadline_tick = static_cast<uint32_t>(deadline);
    intent.reason_mask = RefreshReasonMask(schedule);
    return intent;
}

void MergeDisplayPolicy(
    const DisplayIntent& old_intent,
    bool* prefer_full_refresh,
    DisplayIntent* latest_intent,
    TickType_t* latest_deadline)
{
    latest_intent->waveform = StrongerWaveform(old_intent.waveform, latest_intent->waveform);
    latest_intent->reason_mask |= old_intent.reason_mask;
    *latest_deadline = EarlierDeadline(static_cast<TickType_t>(old_intent.deadline_tick),
                                       *latest_deadline);
    latest_intent->deadline_tick = static_cast<uint32_t>(*latest_deadline);
    if (latest_intent->waveform == WaveformRequirement::kFull) {
        *prefer_full_refresh = true;
    }
}

RefreshSchedule EffectiveSchedule(RefreshSchedule latest_schedule, const DisplayIntent& intent)
{
    // Local render paths return before RefreshFrame() sees frame.prefer_full_refresh.
    // Normalize a retained full-waveform requirement to kCommit so a newer
    // clock/config/selection intent cannot weaken an older safety requirement.
    if (intent.waveform == WaveformRequirement::kFull) {
        return RefreshSchedule::kCommit;
    }
    const uint32_t reasons = intent.reason_mask;
    if (HasMultipleReasons(reasons)) {
        return RefreshSchedule::kCoalesced;
    }
    return latest_schedule;
}

}  // namespace

#if CONFIG_WQN_GRAY16_TEST_ENABLE
void RequestGray16Test(wqn::Gray16TestMode mode)
{
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const bool ready = g_gray16_test_request.run_id == 0 &&
                       g_gray16_test_base_mode == mode &&
                       Gray16TestBaseCurrentLocked({0, g_last_presented_revision});
    if (ready) {
        if (++g_gray16_test_run_id == 0) ++g_gray16_test_run_id;
        g_gray16_test_request = {g_gray16_test_run_id, g_last_presented_revision,
                                 mode, esp_timer_get_time() + kGray16TestBudgetUs};
    }
    xSemaphoreGive(g_refresh_mutex);
    if (ready) {
        xTaskNotifyGive(g_refresh_task);
    } else {
        ESP_LOGI(kTag, "gray16_test request ignored: wait for the test card or the active run");
    }
}

void CancelGray16Test()
{
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    g_gray16_white_reset_series = {};
    const int64_t now_us = esp_timer_get_time();
    if (g_gray16_test_request.run_id != 0 && g_gray16_test_request.cancelled_at_us < 0) {
        g_gray16_test_request.cancelled_at_us = now_us;
    }
    if (g_gray16_test_recovery.run_id != 0 && g_gray16_test_recovery.cancelled_at_us < 0) {
        g_gray16_test_recovery.cancelled_at_us = now_us;
    }
    xSemaphoreGive(g_refresh_mutex);
}
#endif  // CONFIG_WQN_GRAY16_TEST_ENABLE

// ---- Frame signature (used to dedup) ---------------------------------------

std::string FrameSignature(const wqn::UiFrame& frame)
{
    // [hang-fix] Screen coverage guard. Every screen whose state changes the
    // drawn view MUST contribute its fields below, or the dedup pipeline
    // silently skips repaints and the page looks frozen (the trap this file
    // has hit repeatedly: note image-ready bit, settings word-deck dialog).
    // The default-less switch turns "added a UiScreen, forgot the signature"
    // into a -Werror=switch build break instead of a field freeze. Screens
    // listed with no dedicated block render purely from frame.lines, which
    // the shared loop at the end of this function already covers.
    switch (frame.screen) {
        case wqn::UiScreen::kAi:
        case wqn::UiScreen::kTodo:
        case wqn::UiScreen::kSettings:
        case wqn::UiScreen::kHome:
        case wqn::UiScreen::kTime:
        case wqn::UiScreen::kWord:
        case wqn::UiScreen::kNote:
        case wqn::UiScreen::kProvisioning:
        case wqn::UiScreen::kOpenCode:
            // [agent] kOpenCode is a reserved, unreachable ID (demoted into the
            // AI page); listed only to keep the switch exhaustive.
            break;
    }
    std::string signature = std::to_string(static_cast<int>(frame.screen));
    if (frame.night_sleep_notice != 0)
        signature.append("|night-sleep=").append(std::to_string(frame.night_sleep_notice));
    signature.append(frame.navigation.visible ? "|nav:1/" : "|nav:0/");
    if (frame.navigation.visible) {
        signature.append(std::to_string(frame.navigation.selected));
#if CONFIG_WQN_INK_MOTION_ENABLE
        // Even when rapid steps wrap to the same tile, arm from the final
        // focus's own presented revision (no SPI if its pixels are unchanged).
        signature.append("/").append(std::to_string(frame.navigation.motion_focus_seq));
#endif
    }
    const bool time_config_mode = frame.screen == wqn::UiScreen::kTime && frame.time_app.config_mode;
    if (frame.screen == wqn::UiScreen::kHome) {
        signature.append("|home:");
        signature.append(WifiIconGlyph(frame.home));
        signature.push_back('/');
        signature.append(BatteryIconGlyph(frame.home));
        signature.push_back('/');
        signature.append(frame.home.primary_time_line);
        signature.push_back('/');
        signature.append(frame.home.timer_status_only ? "1" : "0");
        signature.push_back('/');
        signature.append(CurrentClockLabel());
        signature.push_back('/');
        signature.append(CurrentDateLabel());
        signature.append(std::to_string(frame.selected_home_task));
        signature.append(wqn::HomeContentSignature(frame.home.ai, frame.home.study,
            frame.home.review_label, frame.home.todo_label, frame.home.notice));
    }
    if (frame.screen == wqn::UiScreen::kTime) {
        const wqn::TimeAppState& time_app = frame.time_app;
        signature.append("|time:");
        signature.append(std::to_string(static_cast<int>(time_app.tile)));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(time_app.active_mode)));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(time_app.status)));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(time_app.pomodoro_phase)));
        signature.push_back('/');
        signature.append(time_app.config_mode ? "1" : "0");
        signature.push_back('/');
        signature.append(time_app.is_editing ? "1" : "0");
        signature.push_back('/');
        signature.append(std::to_string(time_app.active_field));
        signature.push_back('/');
        // A running timer renders its fixed endpoint, not a live countdown.
        // Excluding the internal second counter keeps display dedup aligned
        // with pixels; paused/terminal pages do render the frozen value.
        if (time_app.status != wqn::TimerStatus::kRunning) {
            signature.append(std::to_string(time_app.remaining_seconds));
        }
        signature.push_back('/');
        const bool timer_progress_is_visible =
            !time_config_mode && time_app.tile != wqn::TimeTile::kClock &&
            wqn::TimeAppHasActiveTimer(time_app);
        signature.append(std::to_string(
            timer_progress_is_visible
                ? wqn::TimeAppVisualProgressBucket(time_app)
                : 0));
        signature.push_back('/');
        signature.append(std::to_string(time_app.countdown_hours));
        signature.push_back(':');
        signature.append(std::to_string(time_app.countdown_minutes));
        signature.push_back(':');
        signature.append(std::to_string(time_app.countdown_seconds));
        signature.push_back('/');
        signature.append(std::to_string(time_app.countdown_total_seconds));
        signature.push_back('/');
        signature.append(std::to_string(time_app.pomodoro_rounds));
        signature.push_back(':');
        signature.append(std::to_string(time_app.pomodoro_focus_minutes));
        signature.push_back(':');
        signature.append(std::to_string(time_app.pomodoro_break_minutes));
        signature.push_back(':');
        signature.append(std::to_string(time_app.pomodoro_long_break_minutes));
        signature.push_back('/');
        signature.append(std::to_string(time_app.pomodoro_current_round));
        signature.push_back('/');
        signature.append(std::to_string(time_app.session_started_unix_seconds));
        signature.push_back(':');
        signature.append(std::to_string(time_app.phase_started_unix_seconds));
        signature.push_back(':');
        signature.append(std::to_string(time_app.phase_ends_unix_seconds));
        signature.push_back(':');
        signature.append(std::to_string(time_app.paused_at_unix_seconds));
        signature.push_back('/');
        signature.append(time_app.action_armed ? "1" : "0");
        signature.push_back('/');
        signature.append(time_app.task_name);
        signature.push_back('/');
        signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
        if (time_app.tile == wqn::TimeTile::kClock || time_config_mode ||
            !wqn::TimeAppHasActiveTimer(time_app)) {
            signature.append(CurrentClockLabel());
        }
    }
    if (frame.screen == wqn::UiScreen::kAi) {
        signature.append("|ai:");
        signature.append(frame.ai.pending_input);
        signature.push_back('/');
        signature.append(frame.ai.user_partial);
        const auto& decision = frame.ai.interaction;
        signature.push_back('/');
        signature.append(decision.id);
        signature.push_back('/');
        signature.append(decision.kind);
        signature.push_back('/');
        signature.append(decision.prompt);
        signature.push_back('/');
        signature.append(decision.error);
        signature.push_back('/');
        signature.append(decision.reply_value);
        signature.push_back(decision.sending ? '1' : '0');
        signature.push_back(decision.allow_custom ? '1' : '0');
        for (const auto& option : decision.options) {
            signature.push_back('/');
            signature.append(option.value);
            signature.push_back('/');
            signature.append(option.label);
        }
        signature.append(std::to_string(frame.agent_option.focused));
        signature.append(WifiIconGlyph(frame.home));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(frame.ai.status)));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(frame.ai.tier)));
        signature.push_back('/');
        signature.append(frame.ai.user_text);
        signature.push_back('/');
        signature.append(frame.ai.assistant_text);
        signature.push_back('/');
        signature.append(frame.ai.pending_text);
        signature.push_back('/');
        signature.append(frame.ai.status_detail);
        signature.push_back('/');
        signature.append(frame.ai.conversation_id);
        signature.push_back('/');
        signature.append(std::to_string(frame.ai.page));
        // v2 chat scroll + toast: keep the signature unique across scroll
        // movements and toast label updates so the dedup pipeline does not
        // drop the redraw.
        signature.push_back('/');
        signature.append(std::to_string(frame.ai.scroll_offset_lines));
        signature.push_back('/');
        signature.append(frame.ai.toast_visible ? "1" : "0");
        signature.push_back('/');
        signature.append(frame.ai.toast_label);
        // [scroll-hint] Track the latest no-op Down press so the renderer
        // can flash a "已最新" hint at the bottom for a brief moment.
        signature.push_back('/');
        signature.append(std::to_string(frame.ai.scroll_no_op_hint_ms));
        for (const std::string& summary : frame.ai.function_call_summaries) {
            signature.push_back('/');
            signature.append(summary);
        }
        // [shell] status-bar edit mode + toggle values: MUST be in the signature
        // so entering/exiting edit mode and cycling toggles changes the sig and
        // triggers a refresh (otherwise the dedup pipeline skips the redraw).
        signature.push_back('/');
        signature.append(frame.status_edit.active ? "1" : "0");
        signature.push_back('/');
        signature.append(std::to_string(frame.status_edit.selected));
        signature.push_back('/');
        signature.append(std::to_string(static_cast<int>(frame.ai.thinking_level)));
        signature.push_back('/');
        signature.append(frame.ai.tts_on ? "1" : "0");
        signature.push_back('/');
        signature.append(wqn::AiHistoryContentExpanded(frame.ai) ? "1" : "0");
        signature.push_back('/');
        // [follow] No tier draws the follow toggle in the cluster any more (it
        // moved to the settings page), so auto_follow no longer changes a pixel
        // on this screen and is deliberately absent from this signature.
        signature.append(std::to_string(frame.ai_history_revision));
    }
    // [agent] The Agent tier renders on the AI screen, so its fields must
    // contribute to the AI screen's signature or the dedup pipeline silently
    // skips repaints of the picker, the pending bubble and the option bar.
    if (frame.screen == wqn::UiScreen::kAi &&
        frame.ai.tier == wqn::AiTier::kAgent) {
        const wqn::AgentSessionState& agent = frame.agent;
        signature.append("|agent:");
        signature.append(std::to_string(static_cast<int>(agent.ui.phase)));
        signature.push_back('/');
        signature.append(agent.ui.status_label);
        signature.push_back('/');
        signature.append(agent.ui.prompt_text);
        signature.push_back('/');
        // [voice-pipe] The live ASR partial is the only content that changes
        // while a capture is transcribing; without it here the dedup pipeline
        // would silently skip every partial repaint.
        signature.append(agent.ui.voice_partial);
        signature.push_back('/');
        signature.append(agent.ui.response_text);
        signature.push_back('/');
        signature.append(agent.ui.activity_text);
        signature.push_back('/');
        // [banner] The stamp, not the text. A stamped line disappears purely
        // because time passed, so a signature that only tracked the string
        // would stop changing at the exact moment the banner should vanish --
        // and the repaint that erases it would never be built. Bucketed rather
        // than raw so the frame rate is bounded, and only while a line is
        // actually on screen: once the stamp is stale this appends nothing at
        // all and the page goes quiet again.
        if (agent.ui.activity_text_ms > 0) {
            constexpr int64_t kAgentBannerBucketMs = 500;
            signature.append("|banner");
            signature.append(std::to_string(
                (esp_timer_get_time() / 1000 - agent.ui.activity_text_ms) /
                    kAgentBannerBucketMs));
        }
        signature.append(std::to_string(agent.ui.scroll_offset_lines));
        signature.push_back('/');
        signature.append(agent.ui.requires_confirmation ? "1" : "0");
        signature.push_back('/');
        // The permission ask drives a different option bar than the transcript
        // confirmation, so its identity (not just its phase) must reach the
        // signature or the bar keeps the previous mode's labels.
        signature.append(agent.pending_permission_id);
        signature.push_back('/');
        // A question's bar carries gateway data (its question id, the projected
        // option labels), so all three have to reach the signature: the id alone
        // would keep a re-armed ask's previous labels on screen.
        signature.append(agent.pending_question_id);
        signature.push_back('/');
        signature.append(agent.pending_question_title);
        signature.push_back('/');
        for (const wqn::OpenCodeQuestionOption& option : agent.pending_question_options) {
            signature.push_back('/');
            signature.append(option.value);
            signature.push_back(':');
            signature.append(option.label);
        }
        signature.push_back('|');
        // Option-bar focus: without it the ▣ marker never moves.
        signature.append(std::to_string(frame.agent_option.focused));
        signature.push_back('/');
        signature.append(std::to_string(agent.confirmation_armed_at_ms));
        signature.push_back('/');
        signature.append(agent.session_locked ? "1" : "0");
        signature.push_back('/');
        // [detail] The status-bar detail-tier glyph is the only visible change
        // when the user cycles it, so it must reach the signature or layer-1
        // dedup skips the repaint.
        signature.append(std::to_string(agent.detail_level));
        signature.push_back('/');
        signature.append(std::to_string(agent.selected_session));
        signature.push_back('/');
        signature.append(std::to_string(agent.session_window_start));
        signature.push_back('/');
        // [run-live] Not here any more. This bit used to carry the bottom band's
        // gesture hint, and the band is interactive-only now, so a flip of it
        // changes no pixel -- while still building a frame from a worker tail that
        // may have changed nothing else either. Keeping it would have been the
        // same dead signature entry as action_hint, in the other direction: there
        // it suppressed a needed repaint, here it manufactures an unneeded one.
        //
        // Every site that flips it also writes phase / status_label /
        // activity_text or rewrites the session rows below, all of which are still
        // in this signature, so no repaint is lost.
        signature.append(agent.current_session_id);
        for (const wqn::AgentSessionOption& session : agent.sessions) {
            signature.push_back('/');
            signature.append(session.id);
            signature.push_back(':');
            signature.append(session.title);
            // Every outcome and the update time are visible in the two-line row.
            signature.push_back(':');
            signature.append(std::to_string(session.updated_at));
            signature.push_back(':');
            signature.append(std::to_string(static_cast<int>(session.outcome)));
        }
    }
    if (frame.screen == wqn::UiScreen::kTodo) {
        signature.append("|todo:");
        const auto text = [&signature](const std::string& value) {
            signature.append(std::to_string(value.size()));
            signature.push_back(':'); signature.append(value); signature.push_back('|');
        };
        const auto number = [&text](auto value) { text(std::to_string(value)); };
        number(static_cast<int>(frame.todo.sync_status));
        number(frame.todo.selected);
        number(frame.todo.window_start);
        number(frame.todo.total_pending);
        number(frame.todo.loaded_once); number(frame.todo.paging_stale);
        number(frame.todo.has_earlier); number(frame.todo.has_later);
        text(frame.todo.status_message);
        text(frame.todo.completion_task_id); text(frame.todo.completion_title);
        text(CurrentClockLabel()); text(CurrentDateLabel());
        signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
        for (const auto& item : frame.todo.todos) {
            text(item.id); text(item.title); text(item.status);
            text(item.due_at); text(item.subject_name); text(item.completed_at);
        }
    }
    if (frame.screen == wqn::UiScreen::kWord) {
        signature.append("|word:");
        // Every visible field, including live count hints and persistence feedback.
        // Length-prefix text so slashes/newlines in cloud vocabulary cannot alias.
        const auto text = [&signature](const std::string& value) {
            signature.append(std::to_string(value.size()));
            signature.push_back(':'); signature.append(value); signature.push_back('|');
        };
        const auto number = [&text](auto value) { text(std::to_string(value)); };
        number(static_cast<int>(frame.word_app.mode));
        number(static_cast<int>(frame.word_app.card_phase));
        number(static_cast<int>(frame.word_app.commit_state));
        number(static_cast<int>(frame.word_app.home_selection));
        number(static_cast<int>(frame.word_app.complete_selection));
        number(frame.word_app.review_session_resumable);
        number(frame.word_app.shuffle_session_resumable);
        number(frame.word_app.mistakes_session_resumable);
        number(frame.word_app.card_position);
        number(frame.word_app.card_count);
        number(frame.word_app.reviewed_today);
        number(frame.word_app.correct_today);
        number(frame.word_app.total_count);
        number(frame.word_app.pack_ready);
        number(frame.word_app.has_card);
        number(frame.word_app.review_complete_empty);
        number(frame.word_app.review_complete_reviewed);
        number(frame.word_app.review_complete_unknown);
        number(frame.word_app.review_complete_replayed);
        number(frame.word_app.sequential_cursor);
        number(frame.word_app.sequential_total);
        number(frame.word_app.review_due_known);
        number(frame.word_app.review_due_count);
        number(frame.word_app.mistake_count);
        number(frame.word_app.save_failed);
        number(frame.word_app.saving);
        text(frame.word_app.word);
        text(frame.word_app.phonetic);
        text(frame.word_app.meaning);
        text(frame.word_app.example);
        text(frame.word_app.example_translation);
        text(frame.word_app.part_of_speech);
        text(frame.word_app.status_line);
        text(frame.word_app.progress_line);
        text(frame.word_app.hint);
        text(frame.word_app.scope_title);
        text(frame.word_app.mode_label);
        text(frame.word_app.feedback);
        signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
    }
    if (frame.screen == wqn::UiScreen::kNote) {
        // The note page renders entirely from frame.note_app (RenderNote adds no
        // frame.lines), so every field that changes the drawn view must be in the
        // signature or the dedup pipeline skips the repaint and the page looks
        // frozen. Body text is identified by note_id (+ scroll offset) rather than
        // hashing the full 16 KB body each frame.
        const wqn::NoteAppSnapshot& note = frame.note_app;
        signature.append("|note:");
        const auto& problem_image = frame.problem_app;
        const bool fullscreen_image = problem_image.active
            ? problem_image.mode == wqn::ProblemAppMode::kProblemView && problem_image.image_ready &&
                (problem_image.face == wqn::ProblemFace::kProblemImage ||
                 problem_image.face == wqn::ProblemFace::kSolutionImage)
            : note.mode == wqn::NoteAppMode::kNoteImageView && !note.note_image_error &&
                note.note_image_wqni;
        if (!fullscreen_image && !frame.navigation.visible && frame.night_sleep_notice == 0) {
            signature.append(CurrentClockLabel());
            signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
        }
        signature.append(std::to_string(static_cast<int>(note.mode)));
        signature.push_back('/');
        signature.append(std::to_string(note.notebook_selected));
        signature.push_back('/');
        signature.append(std::to_string(note.note_list_selected));
        signature.push_back('/');
        signature.append(std::to_string(note.notebook_window_start));
        signature.push_back('/');
        signature.append(std::to_string(note.note_list_window_start));
        signature.push_back('/');
        signature.append(std::to_string(note.note_scroll_offset_lines));
        signature.push_back('/');
        signature.append(note.has_body ? "1" : "0");
        // Body-pack fetch placeholder states: syncing -> loaded/failed flips
        // repaint the placeholder text with every other field unchanged.
        signature.push_back(note.body_fetch_active ? 'S' : '-');
        signature.push_back(note.body_fetch_failed ? 'F' : '-');
        // Quantized download progress: each segment step repaints the bar on
        // the image-loading / body-syncing page.
        signature.push_back('/');
        signature.append(std::to_string(note.transfer_progress_bucket));
        signature.push_back('/');
        signature.append(note.cloud_sync_failed ? "1" : "0");
        signature.push_back('/');
        signature.append(std::to_string(note.notebook_count));
        signature.push_back('/');
        signature.append(note.notebook_title);
        signature.push_back('/');
        signature.append(note.note_title);
        signature.push_back('/');
        signature.append(note.note_id);
        // The snapshot retains the immutable layout. Its address cannot be
        // recycled while an older pending/rendered frame still owns it.
        signature.push_back('/');
        signature.append(std::to_string(reinterpret_cast<uintptr_t>(note.body_layout.get())));
        // Image layer state: index/id/ready/error all repaint (download
        // completion flips ready with no other field changing -- the classic
        // "missing signature field freezes the page" trap).
        signature.push_back('/');
        signature.append(std::to_string(note.note_image_index));
        signature.push_back(':');
        signature.append(std::to_string(note.note_image_count));
        signature.push_back(':');
        signature.append(note.note_image_ready ? "1" : "0");
        signature.push_back(':');
        signature.append(note.note_image_error ? "1" : "0");
        signature.push_back(':');
        signature.append(note.note_image_id);
        // Only visible feedback participates. Routine hints and boundary
        // messages remain absent, so a no-op edge press costs no refresh.
        signature.push_back('/');
        signature.append(note.notice);
        signature.push_back(note.titles_have_more ? '+' : '-');
        for (const wqn::NoteNotebookRow& row : note.notebooks) {
            signature.push_back('/');
            signature.append(std::to_string(static_cast<int>(row.kind)));
            signature.push_back(':');
            signature.append(row.title);
            signature.push_back(':');
            signature.append(std::to_string(row.note_count));
            signature.push_back(':');
            signature.append(row.has_pack ? "1" : "0");
        }
        for (const wqn::NoteTitleRow& row : note.titles) {
            signature.push_back('|');
            signature.push_back(row.content_available ? '1' : '0');
            signature.append(row.title);
            signature.push_back(':');
            signature.append(row.last_opened_at);
        }
        // Problem browse layer (rides on the note screen). Everything that
        // changes the drawn view must land here: face/scroll transitions,
        // unlock, verdict selection, image readiness -- the note domain's
        // "missing signature field freezes the page" trap applies verbatim.
        const wqn::ProblemAppSnapshot& problem = frame.problem_app;
        signature.append("|problem:");
        signature.append(problem.active ? "1" : "0");
        if (problem.active) {
            signature.push_back('/');
            signature.append(std::to_string(static_cast<int>(problem.mode)));
            signature.push_back('/');
            signature.append(problem.set_name);
            signature.push_back('/');
            signature.append(std::to_string(problem.list_selected));
            signature.push_back('/');
            signature.append(std::to_string(problem.list_window_start));
            signature.push_back('/');
            signature.append(std::to_string(static_cast<int>(problem.face)));
            signature.push_back('/');
            signature.append(std::to_string(problem.body_scroll_lines));
            signature.push_back('/');
            signature.append(std::to_string(problem.answer_scroll_lines));
            signature.push_back('/');
            signature.append(problem.answer_unlocked ? "1" : "0");
            signature.push_back('/');
            signature.append(std::to_string(problem.verdict_selected));
            signature.push_back('/');
            signature.append(std::to_string(static_cast<int>(problem.commit_state)));
            signature.push_back('/');
            signature.append(std::to_string(problem.outbox_pending_count));
            signature.push_back(':');
            signature.append(std::to_string(problem.outbox_suspended_count));
            signature.push_back('/');
            signature.append(problem.cloud_sync_failed ? "1" : "0");
            signature.push_back('/');
            signature.append(problem.problem_id);
            signature.push_back('/');
            signature.append(problem.problem_title);
            signature.push_back('/');
            signature.append(std::to_string(reinterpret_cast<uintptr_t>(problem.body_layout.get())));
            signature.push_back(':');
            signature.append(std::to_string(reinterpret_cast<uintptr_t>(problem.answer_layout.get())));
            signature.push_back('/');
            signature.append(std::to_string(problem.position));
            signature.push_back(':');
            signature.append(std::to_string(problem.total));
            signature.push_back('/');
            signature.append(std::to_string(problem.image_ordinal));
            signature.push_back(':');
            signature.append(std::to_string(problem.image_count));
            signature.push_back(':');
            signature.append(problem.image_is_solution ? "1" : "0");
            signature.push_back(':');
            signature.append(problem.image_ready ? "1" : "0");
            signature.push_back(':');
            signature.append(problem.image_error ? "1" : "0");
            signature.push_back(':');
            signature.append(problem.image_id);
            signature.push_back('/');
            signature.append(problem.notice);
            signature.push_back('/');
            signature.append(problem.hint);
            for (const wqn::ProblemListRow& row : problem.rows) {
                signature.push_back('|');
                signature.append(row.title);
                signature.push_back(':');
                signature.append(row.status_label);
            }
        }
    }
    if (frame.screen == wqn::UiScreen::kProvisioning) {
        signature.append("|provision:");
        signature.append(std::to_string(static_cast<int>(frame.provisioning_phase)));
        signature.push_back('/');
        signature.append(std::to_string(frame.provisioning_ssid.size()));
        signature.push_back(':');
        signature.append(frame.provisioning_ssid);
        for (const char* ssid : {frame.settings.wifi_primary_ssid,
                 frame.settings.wifi_backup_ssid, frame.settings.wifi_active_ssid}) {
            const std::string value(ssid);
            signature.push_back('/');
            signature.append(std::to_string(value.size()));
            signature.push_back(':');
            signature.append(value);
        }
    }
    if (frame.screen == wqn::UiScreen::kSettings) {
        const auto& s = frame.settings;
        const auto& d = s.diagnostics;
        signature.append("|settings:");
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        if (s.dialog == wqn::SettingsDialog::kGray16Test) {
            signature.append("gray16-test|");
            signature.append(std::to_string(static_cast<unsigned>(s.gray16_test_mode)));
            return signature;
        }
#endif
        // Length-prefix every text field so SSIDs, titles and errors containing
        // separators cannot collide with a different visible field sequence.
        const auto text = [&signature](const std::string& value) {
            signature.append(std::to_string(value.size()));
            signature.push_back(':'); signature.append(value); signature.push_back('|');
        };
        const auto number = [&text](auto value) { text(std::to_string(value)); };
        if (s.dialog == wqn::SettingsDialog::kAbout) {
            // About uses a multi-pass gray refresh. Hidden diagnostics (uptime,
            // heap, sync, etc.) must not repaint it on every status reload.
            // These buckets match DrawStatusBarIcons; RSSI/percent movement
            // within the same icon must not trigger another gray sequence.
            signature.append("about-gray16|");
            text(d.firmware_version.empty() ? WQN_FIRMWARE_VERSION : d.firmware_version);
            text(d.idf_target); text(d.idf_version);
            signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
            return signature;
        }
        number(s.selected); number(static_cast<int>(s.view)); number(s.dev_selected); number(static_cast<int>(s.dialog));
        number(s.auto_sync_selected); number(s.auto_sync_interval_min);
        number(wqn::EncodeNightSleepSettings(s.night_sleep));
        if (s.dialog == wqn::SettingsDialog::kNightSleep) {
            number(wqn::EncodeNightSleepSettings(s.night_sleep_draft));
            number(s.night_sleep_selected); number(s.night_sleep_time_field);
        }
        number(s.volume_selected); number(s.volume_percent);
        number(s.image_render_selected); number(static_cast<int>(s.image_render_mode));
        number(s.ai_follow_selected); number(s.auto_follow); number(s.wifi_action_selected);
        number(s.word_deck_selected); text(s.default_word_deck_id); text(s.default_word_deck_title);
        if (s.dialog == wqn::SettingsDialog::kDefaultWordDeck) {
            number(static_cast<int>(s.word_deck_status));
            const size_t count = s.word_deck_options.size();
            number(count);
            const size_t selected = count ? std::min(s.word_deck_selected, count - 1) : 0;
            const size_t start = selected < 5 ? 0 : std::min(selected - 4, count - 5);
            for (size_t i = start; i < count && i < start + 5; ++i) {
                text(s.word_deck_options[i].deck_id); text(s.word_deck_options[i].title);
            }
        }
        text(s.sync_status); text(s.notice); text(s.wifi_primary_ssid); text(s.wifi_backup_ssid);
        text(s.wifi_active_ssid); number(s.wifi_online); number(s.wifi_switch_op_id);
        number(frame.paired); text(frame.claim_code); number(static_cast<int>(frame.provisioning_phase));
        signature.append(WifiIconGlyph(frame.home)).append(BatteryIconGlyph(frame.home));
        number(d.battery_valid); number(d.flash_valid); number(d.nvs_valid); number(d.psram_valid);
        number(d.adc_raw); number(d.adc_mv); number(d.battery_mv); number(d.battery_percent);
        number(d.charging); number(d.full); number(d.external_power_present); number(d.flash_size);
        number(d.nvs_used_entries); number(d.nvs_total_entries);
        number(d.psram_total); number(d.psram_used); number(d.psram_free);
        text(d.firmware_version); text(d.idf_target); text(d.idf_version); text(d.content_sync_label);
        text(d.git_commit); text(d.build_time); text(d.reset_reason_label); text(d.uptime_label);
        number(d.heap_free); number(d.heap_min_free); text(d.sync_diag_summary);
        for (const auto& line : d.sync_diag_lines) text(line);
        number(d.error_line_count);
        for (const auto& line : d.error_lines) { number(line.valid); text(line.text); }
        number(d.sleep_diag_line_count);
        for (const auto& line : d.sleep_diag_lines) { number(line.valid); text(line.text); }
    }
    for (const wqn::UiLine& line : frame.lines) {
        signature.push_back('|');
        signature.append(std::to_string(static_cast<int>(line.style)));
        signature.push_back(':');
        signature.append(line.text);
    }
    return signature;
}

// ---- Producer-side: enqueue a new frame -------------------------------------

wqn::display::DisplaySubmission RequestEpdUiRefresh(
    const wqn::UiFrame& frame,
    const std::string& signature,
    wqn::display::DisplayRevision revision,
    RefreshSchedule schedule,
    wqn::display::WaveformRequirement waveform)
{
    wqn::display::DisplaySubmission submission;
    if (g_refresh_mutex == nullptr || g_refresh_task == nullptr ||
        g_display_result_queue == nullptr || schedule == RefreshSchedule::kNone ||
        revision == wqn::display::kInvalidDisplayRevision) {
        ESP_LOGW(kTag, "RequestEpdUiRefresh rejected: prereqs (mutex=%p task=%p schedule=%s revision=%llu)",
                 g_refresh_mutex, g_refresh_task, RefreshScheduleName(schedule),
                 static_cast<unsigned long long>(revision));
        return submission;
    }

    const TickType_t now = xTaskGetTickCount();
    TickType_t due_tick = now + RefreshDelay(schedule);

    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    if (!g_display_recovery.status().CanQueue(esp_timer_get_time() / 1000)) {
        xSemaphoreGive(g_refresh_mutex);
        return submission;
    }
    const bool recovering = g_display_recovery.status().RequiresFull();
    if (recovering) waveform = WaveformRequirement::kFull;
    if (HasOutstandingRevisionLocked(revision)) {
        xSemaphoreGive(g_refresh_mutex);
        ESP_LOGE(kTag, "RequestEpdUiRefresh rejected: duplicate revision=%llu",
                 static_cast<unsigned long long>(revision));
        return submission;
    }
    if (g_outstanding_display_intents >= wqn::display::kDisplayResultQueueDepth) {
        xSemaphoreGive(g_refresh_mutex);
        ESP_LOGW(kTag, "RequestEpdUiRefresh deferred: result ledger full (%u)",
                 static_cast<unsigned>(g_outstanding_display_intents));
        return submission;
    }
    if (!g_display_sleep_lease) {
        wqn::runtime::SleepLease lease =
            wqn::runtime::SleepLease::TryAcquire(
                wqn::runtime::SleepBlocker::kDisplay, "display-refresh", __FILE__, __LINE__);
        if (!lease) {
            xSemaphoreGive(g_refresh_mutex);
            ESP_LOGI(kTag, "RequestEpdUiRefresh deferred: sleep quiesce in progress");
            return submission;
        }
        g_display_sleep_lease = std::move(lease);
    }

    // [ui-stack] A UiFrame is >4 KiB. Merge only the scalar safety policy;
    // copy pixels/state directly into the existing slot after supersession
    // succeeds, under the same mutex. Failed supersession leaves slots intact.
    bool merged_prefer_full_refresh = frame.prefer_full_refresh || recovering;
    wqn::display::DisplayIntent merged_intent =
        NewDisplayIntent(revision, schedule, due_tick, waveform);

    if (g_refresh_busy) {
        // Consumer is rendering: the main path buffer cannot be written without breaking
        // the in-flight frame. The newest pixels replace the secondary intent, while safety
        // policy is monotonic: never weaken its waveform and never postpone its deadline.
        if (g_secondary.pending) {
            MergeDisplayPolicy(g_secondary.intent,
                               &merged_prefer_full_refresh, &merged_intent, &due_tick);
            if (!PublishDisplayResult(
                    SupersededResult(g_secondary.intent.revision, revision), 0)) {
                xSemaphoreGive(g_refresh_mutex);
                return submission;
            }
        }
        const RefreshSchedule effective_schedule =
            EffectiveSchedule(schedule, merged_intent);
        ESP_LOGI(kTag,
                 "display intent accepted: revision=%llu path=secondary requested=%s effective=%s deadline=%u reasons=0x%lx waveform=%d sig_len=%zu",
                 static_cast<unsigned long long>(revision), RefreshScheduleName(schedule),
                 RefreshScheduleName(effective_schedule),
                 static_cast<unsigned>(due_tick),
                 static_cast<unsigned long>(merged_intent.reason_mask),
                 static_cast<int>(merged_intent.waveform), signature.size());
        g_secondary.frame = frame;
        g_secondary.frame.prefer_full_refresh = merged_prefer_full_refresh;
        g_secondary.signature = signature;
        g_secondary.intent = merged_intent;
        g_secondary.schedule = effective_schedule;
        g_secondary.due_tick = due_tick;
        g_secondary.pending = true;
        if (!TrackOutstandingRevisionLocked(revision)) {
            g_secondary.pending = false;
            xSemaphoreGive(g_refresh_mutex);
            ESP_LOGE(kTag, "display outstanding ledger full: revision=%llu",
                     static_cast<unsigned long long>(revision));
            return submission;
        }
        xSemaphoreGive(g_refresh_mutex);
        // [epd-owner] An accepted intent IS EPD activity: bump the generation
        // so an idle-maintenance request armed before this cancels itself
        // (the cleanup full refresh must never run just before a fresh frame).
        wqn::NoteEpdActivity();
        submission.accepted = true;
        submission.revision = revision;
        submission.waveform = merged_intent.waveform;
        submission.deadline_tick = merged_intent.deadline_tick;
        return submission;
    }

    // Main path: if a not-yet-started primary intent exists, it is superseded. Keep the
    // newest pixels and drawing schedule, but merge the old safety/latency constraints.
    const int consumer_holds = g_consumer_index.load(std::memory_order_acquire);
    const int producer_slot = 1 - consumer_holds;
    if (g_refresh_pending) {
        MergeDisplayPolicy(g_pending_intents[consumer_holds],
                           &merged_prefer_full_refresh, &merged_intent, &due_tick);
        if (!PublishDisplayResult(
                SupersededResult(g_pending_intents[consumer_holds].revision, revision), 0)) {
            xSemaphoreGive(g_refresh_mutex);
            return submission;
        }
    }
    const RefreshSchedule effective_schedule =
        EffectiveSchedule(schedule, merged_intent);
    ESP_LOGI(kTag,
             "display intent accepted: revision=%llu path=primary requested=%s effective=%s deadline=%u reasons=0x%lx waveform=%d sig_len=%zu slot=%d",
             static_cast<unsigned long long>(revision), RefreshScheduleName(schedule),
             RefreshScheduleName(effective_schedule),
             static_cast<unsigned>(due_tick),
             static_cast<unsigned long>(merged_intent.reason_mask),
             static_cast<int>(merged_intent.waveform), signature.size(), producer_slot);
    g_pending_frames[producer_slot] = frame;
    g_pending_frames[producer_slot].prefer_full_refresh = merged_prefer_full_refresh;
    g_pending_signatures[producer_slot] = signature;
    g_pending_intents[producer_slot] = merged_intent;
    g_refresh_pending = true;
    g_refresh_schedule = effective_schedule;
    g_refresh_due_tick = due_tick;
    if (!TrackOutstandingRevisionLocked(revision)) {
        g_refresh_pending = false;
        xSemaphoreGive(g_refresh_mutex);
        ESP_LOGE(kTag, "display outstanding ledger full: revision=%llu",
                 static_cast<unsigned long long>(revision));
        return submission;
    }
    // Index flip must happen inside the lock, atomic with pending/schedule, to avoid
    // an idx vs busy reorder race with the consumer promotion critical section.
    g_consumer_index.store(producer_slot, std::memory_order_release);
    xSemaphoreGive(g_refresh_mutex);
    // [epd-owner] See the secondary path: an accepted intent counts as EPD
    // activity and cancels a stale idle-maintenance request.
    wqn::NoteEpdActivity();
    xTaskNotifyGive(g_refresh_task);
    taskYIELD();
    submission.accepted = true;
    submission.revision = revision;
    submission.waveform = merged_intent.waveform;
    submission.deadline_tick = merged_intent.deadline_tick;
    return submission;
}

void AcknowledgeDisplayResult(wqn::display::DisplayRevision revision)
{
    if (g_refresh_mutex == nullptr) {
        return;
    }
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    if (!UntrackOutstandingRevisionLocked(revision)) {
        ESP_LOGE(kTag, "display result ack for unknown revision=%llu outstanding=%u",
                 static_cast<unsigned long long>(revision),
                 static_cast<unsigned>(g_outstanding_display_intents));
    }
    MaybeReleaseDisplayLeaseLocked();
    xSemaphoreGive(g_refresh_mutex);
}

// ---- Consumer-side: EPD render task -----------------------------------------

DisplayRecoveryStatus CopyDisplayRecoveryStatus()
{
    if (g_refresh_mutex == nullptr) return {};
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const auto status = g_display_recovery.status();
    xSemaphoreGive(g_refresh_mutex);
    return status;
}

bool RequestDisplayRecovery(int64_t input_at_ms)
{
    if (g_refresh_mutex == nullptr || g_refresh_task == nullptr) return false;
    xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
    const bool requested = g_display_recovery.RequestProbe(input_at_ms, esp_timer_get_time() / 1000);
    xSemaphoreGive(g_refresh_mutex);
    if (requested) {
        ESP_LOGI(kTag, "display recovery probe requested by fresh key press");
        xTaskNotifyGive(g_refresh_task);
    }
    return requested;
}

// [epd-owner] Run only from the owner's idle command point. Revalidate the
// sampled activity generation and frame queue before touching the panel.
void RunIdleMaintenanceIfStillValid(uint32_t armed_generation)
{
    const uint32_t current_generation = wqn::GetEpdActivityGeneration();
    if (current_generation != armed_generation) {
        // Activity landed after sampling the deadline. Retire this attempt;
        // the owner recomputes from the new activity epoch before waiting.
        ESP_LOGI(
            kTag,
            "EPD idle maintenance skipped: activity since arm (generation %u -> %u)",
            static_cast<unsigned>(armed_generation),
            static_cast<unsigned>(current_generation));
        return;
    }
    {
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        const bool busy_or_pending =
            g_refresh_pending || g_refresh_busy || g_secondary.pending;
        xSemaphoreGive(g_refresh_mutex);
        if (busy_or_pending) {
            ESP_LOGI(kTag, "EPD idle maintenance skipped: frame pending or in flight");
            return;
        }
    }
    // No lease is held during deadline waits. Acquire only for the hardware
    // operation; a closed sleep gate must prevent cleanup from repowering a
    // panel while PowerCoordinator is quiescing.
    auto maintenance_lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kDisplay, "display-idle-maintenance", __FILE__, __LINE__);
    if (!maintenance_lease || wqn::GetEpdActivityGeneration() != armed_generation) return;
#if CONFIG_ESP_TASK_WDT_EN
    const bool wdt_subscribed =
        esp_task_wdt_add(xTaskGetCurrentTaskHandle()) == ESP_OK;
#endif
    wqn::PowerOffEpdAfterIdleIfNeeded();
#if CONFIG_ESP_TASK_WDT_EN
    if (wdt_subscribed) {
        esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
    }
#endif
}

#if CONFIG_WQN_INK_MOTION_ENABLE
// A panel cooldown may outlast the design's dwell or hold. Wake at the later
// deadline so the decoration never occupies the owner just to wait.
constexpr int64_t kInkMotionDebounceMs = std::max<int64_t>(420, CONFIG_WQN_EPD_PARTIAL_COOLDOWN_MS);
constexpr int64_t kInkMotionHoldMs = std::max<int64_t>(180, CONFIG_WQN_EPD_PARTIAL_COOLDOWN_MS);
constexpr int64_t kInkMotionRestoreRetryMs = 50;
uint32_t g_ink_motion_input_seq = 0;  // EPD owner only.
std::atomic<bool> g_ink_motion_repaint{false};

bool ConsumeInkMotionRepaint()
{
    return g_ink_motion_repaint.exchange(false, std::memory_order_acq_rel);
}

bool InkMotionMayContinue()
{
    if (!wqn::ButtonInputIdleForMotion(g_ink_motion_input_seq) ||
        wqn::runtime::IsSleepQuiescing() ||
        xSemaphoreTake(g_refresh_mutex, 0) != pdTRUE) {
        return false;
    }
    const auto recovery = g_display_recovery.status();
    const bool idle = !g_refresh_pending && !g_refresh_busy && !g_secondary.pending &&
        !recovery.RequiresFull();
    xSemaphoreGive(g_refresh_mutex);
    return idle;
}

void RunInkMotionIfDue(NavigationMotion* motion, std::string* displayed_signature, int64_t now_ms)
{
    if (!motion->Due(now_ms)) return;

    const bool moving = motion->phase == NavigationMotionPhase::kWaiting;
    g_ink_motion_input_seq = moving ? motion->focus_seq : 0;
    auto lease = wqn::runtime::SleepLease::TryAcquire(
        wqn::runtime::SleepBlocker::kDisplay, "navigation-icon", __FILE__, __LINE__);
    if (!lease || !InkMotionMayContinue()) {
        if (moving) {
            ESP_LOGI(kTag, "ink motion: skipped focus=%lu input or display busy",
                     static_cast<unsigned long>(motion->focus_seq));
            motion->Cancel();
        } else {
            motion->due_ms = now_ms + kInkMotionRestoreRetryMs;
        }
        return;
    }

#if CONFIG_ESP_TASK_WDT_EN
    const bool wdt_subscribed = esp_task_wdt_add(xTaskGetCurrentTaskHandle()) == ESP_OK;
#endif
    const auto ret = RefreshNavigationIcon(motion->selected, moving, InkMotionMayContinue);
#if CONFIG_ESP_TASK_WDT_EN
    if (wdt_subscribed) esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
#endif
    ESP_LOGI(kTag, "ink motion: phase=%s focus=%lu result=%s elapsed_ms=%lld",
             moving ? "motion" : "rest", static_cast<unsigned long>(motion->focus_seq),
             esp_err_to_name(ret),
             static_cast<long long>(esp_timer_get_time() / 1000 - now_ms));
    if (ret == ESP_OK && moving) {
        // Round the completion up so the first attempt cannot precede the
        // driver's microsecond cooldown by a fraction of a millisecond.
        motion->Shown((esp_timer_get_time() + 999) / 1000, kInkMotionHoldMs);
        return;
    }
    if (ret == ESP_ERR_NOT_FINISHED && !moving) {
        motion->due_ms = esp_timer_get_time() / 1000 + kInkMotionRestoreRetryMs;
        return;
    }
    motion->Cancel();
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FINISHED) {
        // An attempted waveform can leave the panel unknown. The next
        // foreground refresh rebuilds the baseline under the usual policy.
        displayed_signature->clear();
        g_ink_motion_repaint.store(true, std::memory_order_release);
        NotifyUiTask();
    }
}
#endif

// Owner-local state: no cross-task publication or additional timer/task.
struct EpdIdleSchedule {
    int64_t retry_not_before_ms = 0;
    uint32_t retry_generation = 0;
    bool sleep_prepared = false;
#if CONFIG_WQN_INK_MOTION_ENABLE
    NavigationMotion motion;
    std::string* displayed_signature = nullptr;
#endif
};

TickType_t EpdIdleWaitTicks(const EpdIdleSchedule& idle)
{
    if (idle.sleep_prepared) return portMAX_DELAY;
    int64_t delay_ms = wqn::EpdIdleMaintenanceDelayMs();
    if (delay_ms >= 0 && idle.retry_generation == wqn::GetEpdActivityGeneration()) {
        delay_ms = std::max(delay_ms, idle.retry_not_before_ms - esp_timer_get_time() / 1000);
    }
#if CONFIG_WQN_INK_MOTION_ENABLE
    if (idle.motion.phase != NavigationMotionPhase::kIdle) {
        const auto motion_ms = std::max<int64_t>(0, idle.motion.due_ms - esp_timer_get_time() / 1000);
        delay_ms = delay_ms < 0 ? motion_ms : std::min(delay_ms, motion_ms);
    }
#endif
    if (delay_ms < 0) return portMAX_DELAY;
    // Round up and reserve portMAX_DELAY for a truly indefinite wait. A due
    // deadline which could not execute must never become a zero-tick spin.
    const uint64_t ticks = (static_cast<uint64_t>(std::max<int64_t>(1, delay_ms)) *
                            configTICK_RATE_HZ + 999) / 1000;
    return static_cast<TickType_t>(std::min<uint64_t>(portMAX_DELAY - 1,
                                                   std::max<uint64_t>(1, ticks)));
}

void WaitForEpdFrameOrIdleMaintenance(EpdIdleSchedule* idle)
{
    constexpr int64_t kMaintenanceRetryMs = 500;
    while (true) {
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        const bool pending = g_refresh_pending;
        const TickType_t frame_wait = pending ? TicksUntil(xTaskGetTickCount(), g_refresh_due_tick) : 0;
        if (!pending) {
            g_refresh_schedule = RefreshSchedule::kNone;
            MaybeReleaseDisplayLeaseLocked();
        }
        xSemaphoreGive(g_refresh_mutex);
        if (pending) {
#if CONFIG_WQN_INK_MOTION_ENABLE
            if (idle->motion.phase == NavigationMotionPhase::kWaiting &&
                idle->motion.Due(esp_timer_get_time() / 1000)) idle->motion.Cancel();
#endif
            // A fresh accepted frame owns wake/re-init after sleep prep, even
            // when the eventual render can be deduplicated.
            idle->sleep_prepared = false;
            idle->retry_not_before_ms = 0;
            if (frame_wait == 0) return;
            ulTaskNotifyTake(pdTRUE, frame_wait);
            continue;
        }
        // Sleep-prep has priority. After success leave the panel alone until
        // a fresh frame, including after an aborted sleep. Failure must keep
        // the bounded retry alive rather than park a still-powered panel.
        bool prepared = false;
        if (wqn::ServiceDisplaySleepPrepCommand(&prepared)) {
#if CONFIG_WQN_GRAY16_TEST_ENABLE
            if (prepared) {
                xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
                g_gray16_white_reset_series = {};
                xSemaphoreGive(g_refresh_mutex);
            }
#endif
            idle->sleep_prepared = prepared;
#if CONFIG_WQN_INK_MOTION_ENABLE
            if (prepared) {
                if (idle->motion.phase == NavigationMotionPhase::kVisible) {
                    idle->displayed_signature->clear();
                }
                idle->motion.Cancel();
            }
#endif
            idle->retry_generation = wqn::GetEpdActivityGeneration();
            idle->retry_not_before_ms = esp_timer_get_time() / 1000 + kMaintenanceRetryMs;
        } else if (!idle->sleep_prepared) {
            const uint32_t generation = wqn::GetEpdActivityGeneration();
            const int64_t now_ms = esp_timer_get_time() / 1000;
#if CONFIG_WQN_INK_MOTION_ENABLE
            if (idle->motion.Due(now_ms)) {
                RunInkMotionIfDue(&idle->motion, idle->displayed_signature, now_ms);
                // Re-check for foreground work submitted during the attempt.
                continue;
            }
#endif
            if (wqn::EpdIdleMaintenanceDelayMs() == 0 &&
                (generation != idle->retry_generation || now_ms >= idle->retry_not_before_ms)) {
                RunIdleMaintenanceIfStillValid(generation);
                idle->retry_generation = generation;
                idle->retry_not_before_ms = esp_timer_get_time() / 1000 + kMaintenanceRetryMs;
            }
        }
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        if (Gray16TestPending()) return;
#endif
        ulTaskNotifyTake(pdTRUE, EpdIdleWaitTicks(*idle));
    }
}

void EpdRefreshTask(void*)
{
    ESP_LOGI(kTag, "EPD refresh task started");
    // [epd-owner] Register as the panel owner so PrepareDisplayForSleep routes
    // the rail power-off here instead of running on the power coordinator task.
    wqn::RegisterEpdOwnerTask(xTaskGetCurrentTaskHandle());

    // [hang-fix] TWDT coverage is scoped to the render window below instead of
    // unsubscribing for the whole task lifetime: the idle notify wait may
    // legitimately block forever, but a render that stops feeding (SPI
    // transmit wedged, BUSY loop stuck past its own timeout logic) must
    // panic-reset after CONFIG_ESP_TASK_WDT_TIMEOUT_S instead of leaving the
    // display pipeline silently dead. display_service feeds the TWDT from its
    // BUSY-wait and row-write loops, so healthy multi-second refreshes never
    // trip it.

    {
        const UBaseType_t stack_high_water = uxTaskGetStackHighWaterMark(nullptr);
        ESP_LOGI(
            kTag,
            "EPD refresh task initial stack HWM: %u bytes free",
            static_cast<unsigned>(stack_high_water * sizeof(StackType_t)));
    }

    std::string displayed_signature;
    EpdIdleSchedule idle_schedule;
#if CONFIG_WQN_INK_MOTION_ENABLE
    idle_schedule.displayed_signature = &displayed_signature;
#endif
    while (true) {
        WaitForEpdFrameOrIdleMaintenance(&idle_schedule);
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        if (RunPendingGray16Test(idle_schedule.sleep_prepared, &displayed_signature)) continue;
#endif

        // Critical section: copy only the signature (24 bytes SSO); the frame is const-reffed
        // outside the lock (because g_consumer_index.store is inside the lock, the frame is
        // guaranteed not to be overwritten while the consumer renders it).
        std::string local_sig;
        wqn::display::DisplayIntent local_intent;
        RefreshSchedule schedule = RefreshSchedule::kNone;
        int consume_idx = 0;
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        if (!g_refresh_pending) {
            MaybeReleaseDisplayLeaseLocked();
            xSemaphoreGive(g_refresh_mutex);
            continue;
        }
        consume_idx = g_consumer_index.load(std::memory_order_acquire);
        schedule = g_refresh_schedule;
        local_sig = g_pending_signatures[consume_idx];
        local_intent = g_pending_intents[consume_idx];
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        g_gray16_white_reset_series = {};
#endif
        g_refresh_pending = false;
        g_refresh_schedule = RefreshSchedule::kNone;
        g_refresh_due_tick = 0;
        g_refresh_busy = true;
        xSemaphoreGive(g_refresh_mutex);

        // const-ref outside the lock (producer can only write secondary; promotion only touches the opposite slot)
        const wqn::UiFrame& frame = g_pending_frames[consume_idx];

#if CONFIG_WQN_GRAY16_TEST_ENABLE
        const int64_t frame_started_us = esp_timer_get_time();
#endif
        esp_err_t render_result = ESP_OK;
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        const bool recovering = g_display_recovery.status().RequiresFull();
        const bool permitted = g_display_recovery.TryBegin(esp_timer_get_time() / 1000);
        xSemaphoreGive(g_refresh_mutex);
        if (recovering) {
            // Also upgrade a secondary intent accepted before the failure.
            local_intent.waveform = wqn::display::WaveformRequirement::kFull;
            schedule = RefreshSchedule::kCommit;
        }
        const bool can_deduplicate =
#if CONFIG_WQN_INK_MOTION_ENABLE
            idle_schedule.motion.phase != NavigationMotionPhase::kVisible &&
#endif
            local_sig == displayed_signature &&
            local_intent.waveform != wqn::display::WaveformRequirement::kFull;
        if (!permitted) {
            // Accepted work still receives its terminal/ACK. Backoff must not
            // park a queued frame/lease or delay the owner's sleep-prep loop.
            render_result = ESP_ERR_INVALID_STATE;
        } else if (!can_deduplicate) {
            const int64_t refresh_start_us = esp_timer_get_time();
#if CONFIG_ESP_TASK_WDT_EN
            const bool wdt_subscribed =
                esp_task_wdt_add(xTaskGetCurrentTaskHandle()) == ESP_OK;
#endif
            render_result = RenderFrameToEpd(frame, schedule);
#if CONFIG_ESP_TASK_WDT_EN
            if (wdt_subscribed) {
                esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
            }
#endif
            const int64_t refresh_elapsed_ms = (esp_timer_get_time() - refresh_start_us) / 1000;
            if (render_result == ESP_OK) {
                displayed_signature = local_sig;
                g_last_rendered_screen = frame.screen;
                g_last_rendered_navigation_visible = frame.navigation.visible;
                wqn::NoteEpdActivity();
                ESP_LOGI(
                    kTag,
                    "display presented: revision=%llu schedule=%s elapsed_ms=%lld",
                    static_cast<unsigned long long>(local_intent.revision),
                    RefreshScheduleName(schedule),
                    static_cast<long long>(refresh_elapsed_ms));
            } else {
                ESP_LOGW(
                    kTag,
                    "display failed: revision=%llu error=%s",
                    static_cast<unsigned long long>(local_intent.revision),
                    esp_err_to_name(render_result));
            }
        } else {
            ESP_LOGI(
                kTag,
                "display presented by dedup: revision=%llu",
                static_cast<unsigned long long>(local_intent.revision));
        }

#if CONFIG_WQN_INK_MOTION_ENABLE
        if (render_result == ESP_OK) {
            const bool eligible = frame.navigation.visible && frame.night_sleep_notice == 0 &&
                wqn::IsEpdFramebufferSynchronized();
            idle_schedule.motion.Presented(
                eligible ? frame.navigation.motion_focus_seq : 0, frame.navigation.selected,
                (esp_timer_get_time() + 999) / 1000, kInkMotionDebounceMs);
        } else {
            if (idle_schedule.motion.phase == NavigationMotionPhase::kVisible) displayed_signature.clear();
            idle_schedule.motion.Cancel();
        }
#endif
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        LogGray16TestRestore(local_intent.revision, "ui", frame_started_us,
                             render_result, permitted && !can_deduplicate);
#endif
        wqn::display::DisplayResult terminal_result;
        terminal_result.revision = local_intent.revision;
        terminal_result.error = render_result;
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        if (permitted) {
            if (render_result == ESP_OK) g_display_recovery.Presented();
            else g_display_recovery.Failed(esp_timer_get_time() / 1000);
        }
        const auto recovery_status = g_display_recovery.status();
#if CONFIG_WQN_GRAY16_TEST_ENABLE
        g_gray16_test_base_presented = render_result == ESP_OK &&
            frame.screen == wqn::UiScreen::kSettings && !frame.navigation.visible &&
            frame.settings.dialog == wqn::SettingsDialog::kGray16Test;
        if (g_gray16_test_base_presented) g_gray16_test_base_mode = frame.settings.gray16_test_mode;
#endif
        if (render_result == ESP_OK) {
            g_last_presented_revision = local_intent.revision;
            terminal_result.status = wqn::display::DisplayStatus::kPresented;
        } else {
            terminal_result.status = wqn::display::DisplayStatus::kFailed;
        }
        terminal_result.presented_revision = g_last_presented_revision;
        xSemaphoreGive(g_refresh_mutex);
        if (permitted && render_result != ESP_OK) {
            ESP_LOGW(kTag, "display recovery: failures=%u paused=%d retry_at_ms=%lld",
                     static_cast<unsigned>(recovery_status.consecutive_failures),
                     recovery_status.paused ? 1 : 0,
                     static_cast<long long>(recovery_status.retry_at_ms));
            if (recovery_status.paused) {
                wqn::RecordError("display", "paused after %u failures (%s); fresh key retries once",
                                 static_cast<unsigned>(recovery_status.consecutive_failures),
                                 esp_err_to_name(render_result));
            }
        }
        // Admission reserves a result slot until UI receive+ACK. With equal
        // queue/ledger capacities and one terminal per accepted intent, this
        // publication has room even if the UI stops draining. Send failure
        // therefore indicates a broken delivery contract/queue fault, not
        // ordinary backpressure. The defensive cleanup below is best effort;
        // it does not reconcile a lost terminal with the UI's separate ledger.
        if (!PublishDisplayResult(terminal_result, pdMS_TO_TICKS(10000))) {
            xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
            UntrackOutstandingRevisionLocked(local_intent.revision);
            MaybeReleaseDisplayLeaseLocked();
            xSemaphoreGive(g_refresh_mutex);
        }

        // After render: check secondary slot (producer may have submitted during render).
        // Move it into the opposite primary slot and self-notify.
        // The store(new_slot) must happen inside the lock, atomic with pending/busy, to keep
        // the new idx and the promotion state visible to the consumer's next loop iteration
        // without risking access to a slot we are mid-move on.
        bool do_promote = false;
        RefreshSchedule promote_sched = RefreshSchedule::kNone;
        int new_slot = 0;
        xSemaphoreTake(g_refresh_mutex, portMAX_DELAY);
        do_promote = g_secondary.pending;
        if (do_promote) {
            const int consumer_holds = g_consumer_index.load(std::memory_order_relaxed);
            new_slot = 1 - consumer_holds;
            promote_sched = g_secondary.schedule;
            g_pending_frames[new_slot] = std::move(g_secondary.frame);
            g_pending_signatures[new_slot] = std::move(g_secondary.signature);
            g_pending_intents[new_slot] = g_secondary.intent;
            g_refresh_schedule = g_secondary.schedule;
            g_refresh_due_tick = g_secondary.due_tick;
            g_secondary.intent = {};
            g_secondary.schedule = RefreshSchedule::kNone;
            g_secondary.due_tick = 0;
            g_secondary.pending = false;
            g_refresh_pending = true;
            g_refresh_busy = true;          // keep busy: about to render again
            // Index flip inside the lock, atomic with promotion state, visible to the consumer.
            g_consumer_index.store(new_slot, std::memory_order_release);
        } else {
            g_refresh_busy = false;
            MaybeReleaseDisplayLeaseLocked();
        }
        xSemaphoreGive(g_refresh_mutex);
        if (do_promote) {
            ESP_LOGI(
                kTag,
                "EPD refresh promoting secondary: primary_slot=%d schedule=%s",
                new_slot,
                RefreshScheduleName(promote_sched));
            xTaskNotifyGive(g_refresh_task);
        }
    }
}

}  // namespace device_ui_internal
