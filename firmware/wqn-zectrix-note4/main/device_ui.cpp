// Device UI entry points: StartDeviceUiIfEnabled() + DeviceUiTask().
// All other responsibilities (rendering, refresh, cloud, state, input) live in main/ui/.

#include <array>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

#include "ai_session.h"
#include "button_input.h"
#include "config.h"
#include "device_ui.h"
#include "display_service.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "flash_session.h"
#include "opencode_session.h"
#include "power_manager.h"
#include "runtime/sleep_coordinator.h"
#include "runtime/wake_context.h"
#include "services/sync_service.h"
#include "services/connectivity_service.h"
#include "ui/persist_worker.h"
#include "ui/storage_recovery_ui.h"
#include "ui/ui_internal.h"
#include "ui/ui_runtime.h"
#include "ui_model.h"
#include "wqn_api.h"
#include "error_recorder.h"

namespace device_ui_internal {
// Last screen survives deep sleep via RTC slow memory. Initialized to kHome (=3)
// rather than 0 so cold boot / RTC corruption can't accidentally land on kAi.
// LoadUiState() validates the restored value before use.
RTC_DATA_ATTR int g_rtc_screen_val = static_cast<int>(wqn::UiScreen::kHome);

// [timer-skip] Last successfully-rendered screen, clock label and full frame
// signature hash, stored in RTC slow memory. On a timer wake-up we compare the
// freshly-rendered frame against this physical-display commit record and skip
// the refresh pipeline only when the actual pixels are still represented.
// Initialized to a sentinel screen value so the first wake-up after a cold
// boot / RTC reset is never mistakenly skipped.
RTC_DATA_ATTR int g_rtc_last_rendered_screen_id = -1;
RTC_DATA_ATTR char g_rtc_last_rendered_clock[8] = {};
RTC_DATA_ATTR uint32_t g_rtc_last_rendered_frame_hash = 0;
} // namespace device_ui_internal

namespace {

// [input-capture] Reject button events whose production time is too old to act
// on safely after the UI task was blocked and the ring replayed a backlog.
// Navigation events (nav/short/double) replay fine -- the user still wants
// them. But a completed PTT gesture (a Confirm hold: kHoldPress .. kRelease)
// must NOT start capture seconds after the user let go, so stale Confirm
// press/hold events are dropped. Release always reaches the reducer: a hold
// may already have started capture before the UI stalled, and navigation also
// needs it to clear held/blocked state. PTT consumers only stop a started hold.
// Held-key repeats are coalesced in the ring; a straggler older than the
// repeat cadence is also dropped so menus do not lurch on unblock.
bool ShouldDropStaleButtonEvent(const wqn::ButtonEvent& event, int64_t now_ms)
{
    const int64_t age_ms = now_ms - event.occurred_at_ms;
    if (age_ms <= 0) {
        return false;
    }
    // Reject stale capture starts; preserve releases for already-active PTT
    // and navigation cleanup, even when the UI has been blocked for seconds.
    if (event.button == wqn::ButtonId::kConfirm &&
        (event.type == wqn::ButtonEventType::kPress ||
         event.type == wqn::ButtonEventType::kHoldPress)) {
        constexpr int64_t kStalePttMs = 2000;
        return age_ms > kStalePttMs;
    }
    if (event.type == wqn::ButtonEventType::kLongPress && event.repeat) {
        constexpr int64_t kStaleRepeatMs = 500;
        return age_ms > kStaleRepeatMs;
    }
    return false;
}

// [timer-skip] Compute the screen-id that should participate in the
// timer-wakeup skip decision. Configurable / editing screens must never be
// skipped because their state can change between refreshes without touching
// the clock label.
bool ScreenSupportsTimerSkip(wqn::UiScreen screen)
{
    return screen == wqn::UiScreen::kHome ||
           screen == wqn::UiScreen::kTime ||
           screen == wqn::UiScreen::kWord ||
           screen == wqn::UiScreen::kTodo;
}

wqn::DeepSleepUiPolicy DeepSleepPolicyForUiState(const wqn::AppState& state)
{
    switch (state.screen) {
        case wqn::UiScreen::kProvisioning:
            // An unpaired device on battery keeps the existing slow
            // maintenance cadence; an active portal still owns a blocker.
            return wqn::DeepSleepUiPolicy::kDeepSleepNoDisplayTimer;
        case wqn::UiScreen::kHome:
        case wqn::UiScreen::kTime:
        case wqn::UiScreen::kAi:
        case wqn::UiScreen::kTodo:
        case wqn::UiScreen::kSettings:
        case wqn::UiScreen::kWord:
        case wqn::UiScreen::kNote:
        case wqn::UiScreen::kOpenCode:
            // [agent] kOpenCode is a reserved, unreachable ID: the Agent page
            // lives on the AI screen and is covered by the kAi case above.
            // Ordinary application pages enter retained standby. This
            // firmware intentionally exposes no application-page hibernate
            // policy: page identity alone cannot make deep sleep safe because
            // it drops RAM/PSRAM state and GPIO39 wake functionality.
            return wqn::DeepSleepUiPolicy::kRetainedStandbyOnly;
    }
    return wqn::DeepSleepUiPolicy::kRetainedStandbyOnly;
}

bool IsBackgroundSyncTimerWake(
    const wqn::runtime::WakeContext& wake)
{
    if (wake.kind != wqn::runtime::WakeKind::kScheduledTimer ||
        !wake.panel_cache_trusted || !wake.requested_timer_wakeup ||
        wake.requested_display_timer_wakeup) {
        return false;
    }
    // A calendar alarm shares the RTC interrupt pin with the countdown timer.
    // Only suppress the panel for the exact timer source armed by the sync
    // scheduler; a coincident/independent alarm stays conservative and renders.
    return wake.raw_cause == ESP_SLEEP_WAKEUP_TIMER ||
        (wake.raw_cause == ESP_SLEEP_WAKEUP_EXT1 && wake.pcf_flags_valid &&
         wake.pcf_timer && !wake.pcf_alarm);
}

uint32_t FrameSignatureHash(const std::string& signature)
{
    constexpr uint32_t kFnvOffset = 2166136261U;
    constexpr uint32_t kFnvPrime = 16777619U;
    uint32_t hash = kFnvOffset;
    for (const unsigned char byte : signature) {
        hash = (hash ^ byte) * kFnvPrime;
    }
    return hash;
}

bool TrySkipInitRefresh(
    wqn::UiScreen screen,
    const char* clock_label,
    const std::string& frame_signature)
{
    using device_ui_internal::g_rtc_last_rendered_screen_id;
    using device_ui_internal::g_rtc_last_rendered_clock;
    using device_ui_internal::g_rtc_last_rendered_frame_hash;
    const wqn::runtime::WakeContext& wake = wqn::runtime::GetWakeContext();
    ESP_LOGI("wqn_ui",
             "TrySkipInitRefresh: wake=%s raw=%d ext1=0x%llx cache=%d screen=%d clock=%s "
             "rtc_screen=%d rtc_clock=\"%s\"",
             wqn::runtime::WakeKindName(wake.kind), static_cast<int>(wake.raw_cause),
             static_cast<unsigned long long>(wake.ext1_status), wake.panel_cache_trusted ? 1 : 0,
             static_cast<int>(screen), clock_label ? clock_label : "(null)",
             g_rtc_last_rendered_screen_id, g_rtc_last_rendered_clock);
    if (wake.night_wake_unix != 0 ||
        wake.kind != wqn::runtime::WakeKind::kScheduledTimer || !wake.panel_cache_trusted) {
        return false;
    }
    if (IsBackgroundSyncTimerWake(wake) &&
        !device_ui_internal::HasRetainedTimeApp()) {
        ESP_LOGI(
            "wqn_ui",
            "Init refresh skipped: background sync timer wake keeps cached panel untouched");
        return true;
    }
    if (!ScreenSupportsTimerSkip(screen)) {
        return false;
    }
    if (clock_label == nullptr || clock_label[0] == '\0') {
        return false;
    }
    if (g_rtc_last_rendered_screen_id < 0) {
        // True cold boot / RTC never programmed -- nothing valid to compare.
        return false;
    }
    if (static_cast<int>(screen) != g_rtc_last_rendered_screen_id) {
        return false;
    }
    // The frame signature already contains the clock on every page that
    // actually renders it. Do not require the minute label separately here:
    // an active timer page deliberately omits wall-clock minutes, so an
    // unchanged progress bucket remains the exact same physical frame.
    const uint32_t frame_hash = FrameSignatureHash(frame_signature);
    if (g_rtc_last_rendered_frame_hash == 0 ||
        frame_hash != g_rtc_last_rendered_frame_hash) {
        return false;
    }
    ESP_LOGI("wqn_ui", "Init refresh skipped: panel already shows this exact frame (screen=%d clock=%s wake=%s ext1=0x%llx)",
             static_cast<int>(screen), clock_label, wqn::runtime::WakeKindName(wake.kind),
             static_cast<unsigned long long>(wake.ext1_status));
    return true;
}

void RecordPresentedRefresh(
    wqn::UiScreen screen,
    const char* clock_label,
    const std::string& frame_signature)
{
    using device_ui_internal::g_rtc_last_rendered_screen_id;
    using device_ui_internal::g_rtc_last_rendered_clock;
    using device_ui_internal::g_rtc_last_rendered_frame_hash;
    if (!ScreenSupportsTimerSkip(screen) || clock_label == nullptr || clock_label[0] == '\0') {
        return;
    }
    g_rtc_last_rendered_screen_id = static_cast<int>(screen);
    std::strncpy(g_rtc_last_rendered_clock, clock_label, sizeof(g_rtc_last_rendered_clock) - 1);
    g_rtc_last_rendered_clock[sizeof(g_rtc_last_rendered_clock) - 1] = '\0';
    g_rtc_last_rendered_frame_hash = FrameSignatureHash(frame_signature);
}

// [timer-skip] Main-loop minute-tick gate. Returns true when the minute has
// not advanced since the last successful refresh and ScreenUsesClockMinute
// would otherwise issue a kClock schedule. By suppressing the schedule here
// we avoid the full-refresh forced by g_previous_framebuffer_synced=false
// after every deep-sleep wake-up.
bool ShouldSkipMinuteTickRefresh(wqn::UiScreen screen, const char* clock_label)
{
    using device_ui_internal::g_rtc_last_rendered_screen_id;
    using device_ui_internal::g_rtc_last_rendered_clock;
    if (clock_label == nullptr || clock_label[0] == '\0') {
        return false;
    }
    if (!ScreenSupportsTimerSkip(screen)) {
        return false;
    }
    if (g_rtc_last_rendered_screen_id < 0) {
        return false;
    }
    if (static_cast<int>(screen) != g_rtc_last_rendered_screen_id) {
        return false;
    }
    return std::strcmp(clock_label, g_rtc_last_rendered_clock) == 0;
}

constexpr char kTag[] = "wqn_ui";
constexpr TickType_t kUiPollDelayTicks = pdMS_TO_TICKS(50);
constexpr TickType_t kUiIdlePollDelayTicks = pdMS_TO_TICKS(500);
std::atomic<bool> g_power_status_changed{false};
constexpr TickType_t kStatusRefreshDelayTicks = pdMS_TO_TICKS(60000);
// Full UI snapshot reloads touch several persistent domains. Keep them out of
// the word interaction window; typed sync events already update live status.
constexpr int64_t kStatusReloadInteractionQuietUs = 5LL * 1000LL * 1000LL;

TickType_t DelayMsToTicks(int64_t delay_ms)
{
    if (delay_ms <= 0) {
        return 1;
    }
    const uint64_t ticks =
        (static_cast<uint64_t>(delay_ms) + portTICK_PERIOD_MS - 1) /
        portTICK_PERIOD_MS;
    return ticks >= static_cast<uint64_t>(portMAX_DELAY)
        ? portMAX_DELAY - 1
        : static_cast<TickType_t>(std::max<uint64_t>(1, ticks));
}

TickType_t TicksUntilNextClockMinute()
{
    const std::time_t now = std::time(nullptr);
    int64_t second = static_cast<int64_t>(now % 60);
    if (second < 0) {
        second += 60;
    }
    // Cross the wall-clock boundary rather than waking exactly on it; this
    // avoids a scheduler/RTC rounding edge that would reproduce the old label
    // and immediately arm another near-full-minute wait.
    return DelayMsToTicks((60 - second) * 1000 + 25);
}

bool RetainedStandbyIdleWindow(const wqn::AppState& state)
{
    return DeepSleepPolicyForUiState(state) ==
            wqn::DeepSleepUiPolicy::kRetainedStandbyOnly &&
        wqn::IsUiIdleForRetainedStandby() &&
        !wqn::TimeAppHasActiveTimer(state.time_app) &&
        !state.status_edit.active;
}

bool CanPrepareNightSleep(const wqn::AppState& state)
{
    using wqn::AiFeaturePhase;
    using wqn::AiSessionStatus;
    const auto ai = state.ai.status;
    const auto agent = state.agent.ui.phase;
    const auto& settings = state.settings;
    return !device_ui_internal::AnyLocalPersistPending(state) &&
        !state.word_app.session.observation_effect_ready &&
        !state.word_app.session.cursor_intent_armed &&
        state.word_app.session.commit_state != wqn::WordObservationCommitState::kFailed &&
        state.note_app.session.commit_state != wqn::NoteObservationCommitState::kFailed &&
        state.problem_app.commit_state != wqn::ProblemVerdictCommitState::kFailed &&
        !wqn::TimeAppHasActiveTimer(state.time_app) && !state.time_app.is_editing &&
        !state.status_edit.active && state.navigation.held_mask == 0 &&
        state.todo.completion_task_id.empty() &&
        (!state.problem_app.active || state.problem_app.mode != wqn::ProblemAppMode::kVerdict) &&
        settings.dialog != wqn::SettingsDialog::kFactoryReset &&
        settings.dialog != wqn::SettingsDialog::kPowerOff &&
        !(settings.dialog == wqn::SettingsDialog::kNightSleep &&
          wqn::EncodeNightSleepSettings(settings.night_sleep_draft) !=
              wqn::EncodeNightSleepSettings(settings.night_sleep)) &&
        (ai == AiSessionStatus::kIdle || ai == AiSessionStatus::kReplyReady ||
         ai == AiSessionStatus::kError) && !state.ai.flash_is_streaming &&
        (agent == AiFeaturePhase::kIdle || agent == AiFeaturePhase::kComplete ||
         agent == AiFeaturePhase::kError) &&
        state.agent.pending_permission_id.empty() && state.agent.pending_question_id.empty();
}

bool CanWaitInRetainedStandby(const wqn::AppState& state)
{
    return RetainedStandbyIdleWindow(state) &&
        !wqn::runtime::HasActiveSleepBlockers();
}

TickType_t RetainedStandbyWaitTicks(
    bool needs_status_minute,
    uint64_t todo_desired_revision,
    uint64_t todo_applied_revision,
    int64_t todo_retry_not_before_ms)
{
    TickType_t wait_ticks = portMAX_DELAY;
    if (needs_status_minute) {
        wait_ticks = TicksUntilNextClockMinute();
    }
    if (todo_desired_revision > todo_applied_revision &&
        todo_retry_not_before_ms > 0) {
        const int64_t retry_delay_ms =
            todo_retry_not_before_ms - esp_timer_get_time() / 1000;
        if (retry_delay_ms > 0) {
            wait_ticks = std::min(
                wait_ticks, DelayMsToTicks(retry_delay_ms));
        }
    }
    return wait_ticks;
}

using device_ui_internal::BuildHomeSummary;
using device_ui_internal::CheckBatteryProtection;
using device_ui_internal::CurrentClockLabel;
using device_ui_internal::FrameSignature;
using device_ui_internal::RefreshSchedule;
using device_ui_internal::RequestEpdUiRefresh;
using device_ui_internal::SeedClockFromBuildTimeIfNeeded;
using device_ui_internal::StrongerSchedule;
using device_ui_internal::AcknowledgeDisplayResult;
using device_ui_internal::FinishTodoCloudRequest;
using device_ui_internal::FinishWordCloudRequest;
using device_ui_internal::FinishNoteCloudRequest;
using device_ui_internal::FinishProblemCloudRequest;
using device_ui_internal::g_display_result_queue;
using device_ui_internal::g_rtc_screen_val;

// Local copy — only DeviceUiTask reads/writes this; ui_refresh.cpp's
// g_last_active_us is the cross-file symbol declared in ui_internal.h
// (currently only forwarded, no definition site yet).
int64_t g_last_active_us_local = 0;

struct SubmittedDisplayRecord {
    bool occupied = false;
    wqn::display::DisplayRevision revision = wqn::display::kInvalidDisplayRevision;
    std::string signature;
    wqn::UiScreen screen = wqn::UiScreen::kHome;
    char clock_label[8] = {};
    RefreshSchedule schedule = RefreshSchedule::kNone;
    bool full_refresh = false;
    uint32_t night_sleep_notice = 0;
};

struct DisplayTrackingState {
    std::array<SubmittedDisplayRecord, wqn::display::kDisplayResultQueueDepth> records;
    std::string desired_signature;
    std::string submitted_signature;
    std::string presented_signature;
    wqn::display::DisplayRevision submitted_revision =
        wqn::display::kInvalidDisplayRevision;
    wqn::display::DisplayRevision presented_revision =
        wqn::display::kInvalidDisplayRevision;
    RefreshSchedule submitted_schedule = RefreshSchedule::kNone;
    bool submitted_full_refresh = false;
    bool force_next_submission = false;
};

// This ledger is bounded but contains 16 std::string-bearing records. Keeping
// it inside DeviceUiTask inflated that task's fixed stack frame beyond 5 KiB;
// LoadUiState() then nested into the word-pack SHA verifier (1 KiB local read
// buffer) and overflowed the original 8 KiB task stack, corrupting heap TLSF
// metadata. The UI has one owner/task, so static storage is the correct lifetime.
DisplayTrackingState g_display_tracking;
device_ui_internal::UiRuntime g_ui_runtime;
wqn::AppState g_ui_reload_snapshot;
void LogUiStackHighWater(const char* phase)
{
    const UBaseType_t high_water_words = uxTaskGetStackHighWaterMark(nullptr);
    ESP_LOGI(kTag, "UI stack HWM: phase=%s free_bytes=%u",
             phase,
             static_cast<unsigned>(high_water_words * sizeof(StackType_t)));
}

SubmittedDisplayRecord* FindSubmittedRecord(
    DisplayTrackingState* tracking,
    wqn::display::DisplayRevision revision)
{
    for (SubmittedDisplayRecord& record : tracking->records) {
        if (record.occupied && record.revision == revision) {
            return &record;
        }
    }
    return nullptr;
}

void RecomputeLatestSubmission(DisplayTrackingState* tracking)
{
    SubmittedDisplayRecord* latest = nullptr;
    for (SubmittedDisplayRecord& record : tracking->records) {
        if (record.occupied && (latest == nullptr || record.revision > latest->revision)) {
            latest = &record;
        }
    }
    if (latest == nullptr) {
        tracking->submitted_revision = wqn::display::kInvalidDisplayRevision;
        tracking->submitted_signature.clear();
        tracking->submitted_schedule = RefreshSchedule::kNone;
        tracking->submitted_full_refresh = false;
        return;
    }
    tracking->submitted_revision = latest->revision;
    tracking->submitted_signature = latest->signature;
    tracking->submitted_schedule = latest->schedule;
    tracking->submitted_full_refresh = latest->full_refresh;
}

bool TrackDisplaySubmission(
    DisplayTrackingState* tracking,
    const wqn::display::DisplaySubmission& submission,
    const std::string& signature,
    wqn::UiScreen screen,
    const char* clock_label,
    RefreshSchedule schedule,
    uint32_t night_sleep_notice = 0)
{
    for (SubmittedDisplayRecord& record : tracking->records) {
        if (!record.occupied) {
            record.occupied = true;
            record.revision = submission.revision;
            record.signature = signature;
            record.screen = screen;
            std::strncpy(record.clock_label, clock_label ? clock_label : "",
                         sizeof(record.clock_label) - 1);
            record.clock_label[sizeof(record.clock_label) - 1] = '\0';
            record.schedule = schedule;
            record.night_sleep_notice = night_sleep_notice;
            record.full_refresh =
                submission.waveform == wqn::display::WaveformRequirement::kFull;
            tracking->submitted_revision = record.revision;
            tracking->submitted_signature = record.signature;
            tracking->submitted_schedule = record.schedule;
            tracking->submitted_full_refresh = record.full_refresh;
            return true;
        }
    }
    ESP_LOGE(kTag, "display submission ledger overflow: revision=%llu",
             static_cast<unsigned long long>(submission.revision));
    return false;
}

const char* DisplayStatusName(wqn::display::DisplayStatus status)
{
    switch (status) {
        case wqn::display::DisplayStatus::kPresented:
            return "presented";
        case wqn::display::DisplayStatus::kSuperseded:
            return "superseded";
        case wqn::display::DisplayStatus::kFailed:
        default:
            return "failed";
    }
}

wqn::display::WaveformRequirement RequestedWaveform(
    const wqn::UiFrame& frame,
    RefreshSchedule schedule,
    bool force_full)
{
    if (force_full || schedule == RefreshSchedule::kCommit) {
        return wqn::display::WaveformRequirement::kFull;
    }
    // Home frames prefer full redraws for general changes, while clock/timer
    // schedules deliberately use a small regional refresh.
    if (schedule == RefreshSchedule::kClock || schedule == RefreshSchedule::kTimer ||
        schedule == RefreshSchedule::kNavigation) {
        return wqn::display::WaveformRequirement::kPartial;
    }
    if (frame.prefer_full_refresh) {
        return wqn::display::WaveformRequirement::kFull;
    }
    if (schedule == RefreshSchedule::kSelection || schedule == RefreshSchedule::kConfig) {
        return wqn::display::WaveformRequirement::kPartial;
    }
    return wqn::display::WaveformRequirement::kAuto;
}

void MaybeRecoverDisplayForButton(
    const wqn::ButtonEvent& event,
    device_ui_internal::UiRuntime* runtime,
    DisplayTrackingState* tracking,
    RefreshSchedule* schedule)
{
    if (event.type != wqn::ButtonEventType::kPress || event.repeat ||
        !device_ui_internal::RequestDisplayRecovery(event.occurred_at_ms)) return;
    const auto update = runtime->DispatchDisplayRecovery();
    *schedule = StrongerSchedule(*schedule, update.refresh);
    tracking->force_next_submission = true;
}

void ApplyDisplayRecoveryGate(
    device_ui_internal::UiRuntime* runtime,
    DisplayTrackingState* tracking,
    RefreshSchedule* schedule)
{
#if CONFIG_WQN_INK_MOTION_ENABLE
    if (device_ui_internal::ConsumeInkMotionRepaint()) tracking->force_next_submission = true;
#endif
    if (!device_ui_internal::CopyDisplayRecoveryStatus().CanQueue(esp_timer_get_time() / 1000)) {
        if (*schedule != RefreshSchedule::kNone) tracking->force_next_submission = true;
        *schedule = RefreshSchedule::kNone;
    } else if (tracking->force_next_submission && *schedule == RefreshSchedule::kNone) {
        // A completed manual probe can reopen a display whose latest state
        // changed while submissions were paused. Use fresh pixels/revision.
        *schedule = runtime->DispatchDisplayRecovery().refresh;
    }
}

TickType_t DisplayRecoveryPollDelay(const DisplayTrackingState& tracking, TickType_t fallback)
{
    const auto recovery = device_ui_internal::CopyDisplayRecoveryStatus();
    if (tracking.force_next_submission && recovery.HasPendingRetry()) {
        return std::min(fallback, DelayMsToTicks(recovery.retry_at_ms - esp_timer_get_time() / 1000));
    }
    return fallback;
}

void DrainDisplayResults(
    device_ui_internal::UiRuntime* runtime,
    DisplayTrackingState* tracking,
    RefreshSchedule* refresh_schedule)
{
    if (runtime == nullptr || g_display_result_queue == nullptr) {
        return;
    }
    wqn::display::DisplayResult result;
    while (xQueueReceive(g_display_result_queue, &result, 0) == pdTRUE) {
        const device_ui_internal::UiUpdate update =
            runtime->DispatchDisplayResult(result);
        *refresh_schedule = StrongerSchedule(*refresh_schedule, update.refresh);
        SubmittedDisplayRecord* record = FindSubmittedRecord(tracking, result.revision);
        if (record == nullptr) {
            ESP_LOGE(kTag, "display result has no submission record: revision=%llu status=%s",
                     static_cast<unsigned long long>(result.revision),
                     DisplayStatusName(result.status));
            AcknowledgeDisplayResult(result.revision);
            continue;
        }

        ESP_LOGI(kTag,
                 "display result: revision=%llu status=%s presented=%llu replacement=%llu error=%s",
                 static_cast<unsigned long long>(result.revision),
                 DisplayStatusName(result.status),
                 static_cast<unsigned long long>(result.presented_revision),
                 static_cast<unsigned long long>(result.replacement_revision),
                 esp_err_to_name(result.error));
        if (result.status == wqn::display::DisplayStatus::kPresented) {
            tracking->presented_revision = result.revision;
            tracking->presented_signature = record->signature;
            // RTC state is a physical-display commit record. It must never be
            // advanced merely because a request entered the refresh pipeline.
            RecordPresentedRefresh(record->screen, record->clock_label, record->signature);
            wqn::ReportNightSleepNoticePresented(record->night_sleep_notice);
        } else if (result.status == wqn::display::DisplayStatus::kFailed) {
            tracking->force_next_submission = true;
        }

        const bool was_latest = tracking->submitted_revision == result.revision;
        record->occupied = false;
        record->revision = wqn::display::kInvalidDisplayRevision;
        record->signature.clear();
        record->schedule = RefreshSchedule::kNone;
        record->full_refresh = false;
        if (was_latest) {
            RecomputeLatestSubmission(tracking);
        }
        AcknowledgeDisplayResult(result.revision);
    }
}

namespace {
// [deferral-observability] The commit-pending skip in DeviceUiTask's result
// scan is correct but used to be completely silent: while a word observation
// commit never clears, every Word/WordBulk result was dropped from that scan
// with no trace at all, so the word session-start result never landed and the
// word page sat in kSessionStarting ("正在准备") forever with nothing in the
// log to explain it.
//
// This only *observes*; it changes no control flow. It stays quiet during
// normal operation because a healthy observation commit finishes in tens of
// milliseconds (worst measured tier 1224 ms), so a result merely being held
// back for one scan is the intended ordering, not a defect. Only a hold that
// outlasts every healthy commit -- i.e. the commit ACK never arrived -- is
// worth shouting about, and it reports how long the result has actually been
// held rather than claiming to know the root cause.
constexpr int64_t kHeldResultWarnMs = 3000;
constexpr int64_t kHeldResultRepeatMs = 2000;

// Reset to 0 whenever nothing is held, so a later hold is timed from its own
// start instead of inheriting an earlier episode's timestamp.
// Plain int64_t, NOT std::atomic (§4.7): these are touched only from
// DeviceUiTask, the single UI owner, in its result scan. If a second task ever
// reads or writes them, make them atomic first.
int64_t g_held_result_since_ms[device_ui_internal::kCloudDomainCount] = {};
int64_t g_held_result_last_log_ms[device_ui_internal::kCloudDomainCount] = {};

const char* CloudDomainName(device_ui_internal::CloudDomain domain)
{
    switch (domain) {
        case device_ui_internal::CloudDomain::kTodo:
            return "todo";
        case device_ui_internal::CloudDomain::kWord:
            return "word";
        case device_ui_internal::CloudDomain::kNote:
            return "note";
        case device_ui_internal::CloudDomain::kProblem:
            return "problem";
        case device_ui_internal::CloudDomain::kWordBulk:
            return "word-bulk";
        case device_ui_internal::CloudDomain::kNoteBulk:
            return "note-bulk";
        case device_ui_internal::CloudDomain::kProblemBulk:
            return "problem-bulk";
    }
    return "unknown";
}

void TrackHeldCloudResult(device_ui_internal::CloudDomain domain, bool gated)
{
    const size_t i = static_cast<size_t>(domain);
    // Reset must happen for the UNGATED case too. When the gate opens the
    // result is taken and acked on this same pass, so without this branch the
    // stale timestamp survives and the next unrelated hold would immediately
    // report "held for 99997 ms" -- a false reading from our own probe.
    if (!gated || !device_ui_internal::HasCloudResultPending(domain)) {
        g_held_result_since_ms[i] = 0;
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (g_held_result_since_ms[i] == 0) {
        g_held_result_since_ms[i] = now_ms;
        return;
    }
    const int64_t held_ms = now_ms - g_held_result_since_ms[i];
    if (held_ms < kHeldResultWarnMs) {
        return;
    }
    if (now_ms - g_held_result_last_log_ms[i] < kHeldResultRepeatMs) {
        return;
    }
    g_held_result_last_log_ms[i] = now_ms;
    ESP_LOGW(kTag,
             "cloud result held for %lld ms by commit-pending gate (domain=%s) "
             "-- the persist ACK for that domain has not arrived, so this "
             "result will never be applied until it does",
             static_cast<long long>(held_ms), CloudDomainName(domain));
}
}  // namespace

// Entry point retained when the optional EPD UI is disabled.
[[maybe_unused]] void DeviceUiTask(void*)
{
    ESP_LOGI(kTag, "device UI task started");
    LogUiStackHighWater("start");
    // Skip the wake-up timer case: we just woke from RTC and the user did
    // not interact with the device, so recording activity here would
    // defeat the idle-off timer the moment the user stops touching the
    // keypad after a long sleep.
    if (wqn::runtime::GetWakeContext().kind != wqn::runtime::WakeKind::kScheduledTimer) {
        wqn::NoteUserActivity();
    }
    SeedClockFromBuildTimeIfNeeded();

    esp_err_t result = wqn::InitButtonInput();
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "button input init failed: %s", esp_err_to_name(result));
        wqn::RecordError("ui", "button init failed %s", esp_err_to_name(result));
        vTaskDelete(nullptr);
        return;
    }
    // [input-capture] Dedicated ISR-driven sampler; this task only consumes
    // classified events from the ring and gets notified on arrival.
    result = wqn::StartButtonInputTask(xTaskGetCurrentTaskHandle());
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "button task start failed: %s", esp_err_to_name(result));
        wqn::RecordError("ui", "button task start failed %s", esp_err_to_name(result));
        vTaskDelete(nullptr);
        return;
    }
    const wqn::runtime::WakeContext& wake = wqn::runtime::GetWakeContext();
    // An active retained timer may have crossed a visual milestone or its
    // endpoint while asleep. In that case the frame hash, not the sync wake
    // classification, decides whether the cached panel is still current.
    const bool background_timer_wake =
        wake.night_wake_unix == 0 && IsBackgroundSyncTimerWake(wake) &&
        !device_ui_internal::HasRetainedTimeApp();
    if (!background_timer_wake) {
        result = wqn::InitEpdDisplay();
        if (result != ESP_OK) {
            ESP_LOGE(kTag, "EPD display init failed: %s", esp_err_to_name(result));
            wqn::RecordError("ui", "EPD init failed %s", esp_err_to_name(result));
            vTaskDelete(nullptr);
            return;
        }
    } else {
        ESP_LOGI(kTag, "background sync timer wake: deferring EPD initialization");
    }
    // [input-capture] Cloud results and sync events wake this same task.
    device_ui_internal::SetUiTaskToNotify(xTaskGetCurrentTaskHandle());
    wqn::services::SetSyncEventSink(&device_ui_internal::NotifyUiTask);
    wqn::services::SetConnectivityLinkSink(&device_ui_internal::NotifyUiTask);

    ESP_LOGI(kTag, "EPD display setup ready, preparing first frame");

    device_ui_internal::UiRuntime& ui_runtime = g_ui_runtime;
    ESP_LOGI(kTag, "DeviceUiTask: calling LoadUiState");
    const bool state_loaded =
        device_ui_internal::LoadUiState(
            &g_ui_reload_snapshot, /*restore_screen_from_rtc=*/true);
    g_ui_reload_snapshot.settings.night_sleep = wqn::GetNightSleepSettings();
    ui_runtime.Initialize(std::move(g_ui_reload_snapshot));
    const wqn::AppState& state = ui_runtime.state();
    ESP_LOGI(kTag, "DeviceUiTask: LoadUiState done");
    if (!state_loaded) {
        ESP_LOGW(kTag, "UI state loaded in degraded mode");
    }
    LogUiStackHighWater("state-loaded");
    // Do not seed g_last_rendered_screen from freshly loaded logical state.
    // The refresh task retains that value as a physical-display commit and
    // advances it only after a successful panel update; overwriting it here
    // would hide a real screen transition or manufacture one after deep sleep.
    CheckBatteryProtection();
    ESP_LOGI(kTag, "DeviceUiTask: CheckBatteryProtection done");
    std::string last_clock_label = CurrentClockLabel();
    DisplayTrackingState& display_tracking = g_display_tracking;
    RefreshSchedule pending_refresh_schedule = RefreshSchedule::kNone;
    // [ui-stack] Keep the >4 KiB frame out of this long-lived task's fixed
    // stack frame. noinline is intentional: lexical braces alone did not
    // prevent it from consuming stack during unrelated state-load/dispatch.
    [&]() __attribute__((noinline)) {
        const wqn::UiFrame frame = wqn::RenderUiFrame(state);
        display_tracking.desired_signature = FrameSignature(frame);
        RefreshSchedule init_schedule = RefreshSchedule::kImmediate;
        // [epd-crc-bypass-fix] On timer wake-up we want to skip the
        // un-conditional full refresh, but only if the current screen can
        // tolerate a partial pipeline. Screens like AI / Word / Todo have
        // scrolling overlays or partial-screen markers that would ghost if
        // we only refreshed the clock region, so fall back to kImmediate.
        if (wqn::runtime::GetWakeContext().kind == wqn::runtime::WakeKind::kScheduledTimer &&
            (state.screen == wqn::UiScreen::kTime ||
             state.screen == wqn::UiScreen::kHome)) {
            init_schedule = RefreshSchedule::kClock;
        }
        // [timer-skip] If a timer wake-up finds the freshly-rendered frame's
        // (screen, clock label) identical to the last successful render --
        // e.g. a per-minute RTC tick that fires within the same minute --
        // skip the refresh pipeline entirely. The panel already shows this
        // content, so we avoid any SPI traffic and any flicker.
        const char* const init_clock = last_clock_label.c_str();
        const bool skip_init_refresh = TrySkipInitRefresh(
            state.screen,
            init_clock,
            display_tracking.desired_signature);
        ESP_LOGI(kTag, "Requesting initial EPD refresh: signature_len=%zu schedule=%s skip=%d",
                 display_tracking.desired_signature.size(),
                 device_ui_internal::RefreshScheduleName(init_schedule),
                 skip_init_refresh ? 1 : 0);
        if (skip_init_refresh) {
            display_tracking.presented_signature = display_tracking.desired_signature;
        } else {
            const wqn::display::DisplaySubmission submission =
                RequestEpdUiRefresh(
                    frame, display_tracking.desired_signature, ui_runtime.revision(), init_schedule,
                    RequestedWaveform(frame, init_schedule, false));
            ESP_LOGI(kTag,
                     "initial display submission: accepted=%d revision=%llu task=%p",
                     submission.accepted ? 1 : 0,
                     static_cast<unsigned long long>(submission.revision),
                     device_ui_internal::g_refresh_task);
            if (submission.accepted) {
                TrackDisplaySubmission(&display_tracking, submission,
                                       display_tracking.desired_signature,
                                       state.screen, init_clock, init_schedule);
            } else {
                pending_refresh_schedule = init_schedule;
            }
        }
    }();
    LogUiStackHighWater("initial-frame-dispatched");
    TickType_t last_status_refresh = xTaskGetTickCount();
    bool background_panel_deferred = background_timer_wake;
    g_last_active_us_local = esp_timer_get_time();
    TickType_t poll_delay = kUiPollDelayTicks;
    uint32_t last_sync_event_sequence = 0;
    uint64_t todo_desired_revision = 0;
    uint64_t todo_applied_revision = 0;
    int64_t todo_retry_not_before_ms = 0;
    uint8_t todo_retry_attempt = 0;
#if CONFIG_WQN_AI_ENABLE
    bool flash_connected = false;
    bool flash_stop_requested = false;
#endif

    while (true) {
        RefreshSchedule refresh_schedule = pending_refresh_schedule;
        pending_refresh_schedule = RefreshSchedule::kNone;
        DrainDisplayResults(&ui_runtime, &display_tracking, &refresh_schedule);
        refresh_schedule = StrongerSchedule(refresh_schedule,
            ui_runtime.DispatchNightSleepNotice(wqn::NightSleepNoticeToken()).refresh);
        bool todo_cloud_completed = false;
        bool word_cloud_completed = false;
        bool word_bulk_completed = false;
        bool note_cloud_completed = false;
        bool note_bulk_completed = false;
        bool problem_cloud_completed = false;
        bool problem_bulk_completed = false;
        wqn::services::SyncEvent sync_event;
        wqn::services::GetLatestSyncEvent(&sync_event);
        if (sync_event.sequence != 0 &&
            sync_event.sequence != last_sync_event_sequence) {
            last_sync_event_sequence = sync_event.sequence;
            todo_desired_revision = std::max(
                todo_desired_revision, sync_event.todo_revision);
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchSyncResult(sync_event);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }
        // [input-capture] Consume up to a small batch of ring events per loop
        // iteration; each one runs the full dispatch path below. Stale-gesture
        // filtering uses PRODUCTION time: after the UI was blocked for seconds
        // the ring replays, and consumption time would corrupt every window.
        bool button_consumed_this_iter = false;
        for (int consumed = 0; consumed < 4; ++consumed) {
        wqn::ButtonEvent event;
        if (!wqn::ReceiveButtonEvent(&event)) {
            break;
        }
        if (ShouldDropStaleButtonEvent(event, esp_timer_get_time() / 1000)) {
            continue;
        }
        if (event.HasEvent()) {
            button_consumed_this_iter = true;
            background_panel_deferred = false;
            MaybeRecoverDisplayForButton(event, &ui_runtime, &display_tracking, &refresh_schedule);
            // [sleep-race] The activity generation/timestamp were already
            // published at PRODUCTION (PushButtonEvent -> NoteUserActivityAtMs,
            // before the event entered the ring); consuming must not publish
            // again (double-bump + consume-time timestamp). Only the UI-task
            // battery guard runs here.
            wqn::CheckBatteryAfterUserActivity();
            wqn::NoteEpdActivity();
            if (state.screen == wqn::UiScreen::kWord ||
                state.screen == wqn::UiScreen::kNote) {
                // Word and Note feed durable outboxes. Problem is an embedded
                // mode of the Note top-level screen (`problem_app.active`), so
                // it intentionally shares this exact interaction generation:
                // all three domains yield an upload batch on active input.
                wqn::services::NoteWordInteraction();
            }
            poll_delay = kUiPollDelayTicks;
            g_last_active_us_local = event.occurred_at_ms * 1000;
        }
        // Apply the button event regardless of EPD refresh state. The previous
        // "skip while refreshing" guard silently dropped press/release events
        // whenever a slow partial refresh was in flight (a timer-page layout
        // change can stay in flight for 100-300 ms, long enough to swallow the
        // user's next press entirely). The
        // refresh task itself dedups via frame_signature and the primary /
        // secondary queue pair in ui_refresh.cpp, so racing with a refresh in
        // flight is safe -- the worst case is the new event lands in the
        // secondary slot and is picked up on the next consume.
        if (event.HasEvent()) {
            const RefreshSchedule before_sched = refresh_schedule;
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchButton(event, event.occurred_at_ms);
            const RefreshSchedule after_sched =
                StrongerSchedule(refresh_schedule, update.refresh);
            if (after_sched != before_sched && after_sched == RefreshSchedule::kAi) {
                ESP_LOGI(kTag,
                         "AI button refresh scheduled: button=%d type=%d revision=%llu screen=%d tier=%d",
                         static_cast<int>(event.button), static_cast<int>(event.type),
                         static_cast<unsigned long long>(update.revision),
                         static_cast<int>(state.screen),
                         static_cast<int>(state.ai.tier));
            }
            refresh_schedule = after_sched;
        }
        }  // for (consumed) button-event drain

        // [ack-mailbox] Scan each domain's terminal-result mailbox. Applying
        // then acking (below the switch) keeps busy held until the UI has
        // consumed the result, so nothing is lost even if a new request is
        // ready to fire the instant Finish* clears busy.
        {
            static const device_ui_internal::CloudDomain kResultDomains[7] = {
                device_ui_internal::CloudDomain::kTodo,
                device_ui_internal::CloudDomain::kWord,
                device_ui_internal::CloudDomain::kNote,
                device_ui_internal::CloudDomain::kProblem,
                device_ui_internal::CloudDomain::kWordBulk,
                device_ui_internal::CloudDomain::kNoteBulk,
                device_ui_internal::CloudDomain::kProblemBulk,
            };
            // [persist-worker] Unified pending gate: commit_state == kPersisting
            // spans the whole answer (button Prepare -> worker Apply), so it
            // also covers the Prepare->reserve gap where persist-busy is briefly
            // false but the effect is still armed. Read fresh here, after the
            // button drain that may have just armed a new answer.
            const bool word_commit_pending =
                wqn::HasBufferedWordObservations(state.word_app) ||
                state.word_app.session.commit_state ==
                wqn::WordObservationCommitState::kPersisting ||
                state.word_app.session.cursor_intent_armed ||
                device_ui_internal::IsPersistDomainBusy(
                    device_ui_internal::PersistDomain::kWord) ||
                // [deck-scope] A default-deck switch in flight wipes and
                // re-scopes the word sessions; hold Word cloud results until
                // its ACK so a stale session/page result cannot apply against
                // the mid-switch state (the store+epoch guards are the second
                // and third lines of defense).
                device_ui_internal::IsPersistKindBusy(
                    device_ui_internal::PersistKind::kSettingsDefaultDeck);
            // [persist-worker] Same guard for note (c3): ApplyNoteCandidatePage
            // Result rebuilds+saves the session, so a note cloud result applied
            // while a note observation commit is pending would roll back the
            // worker's advanced cursor and re-block the UI on storage.
            const bool note_commit_pending =
                state.note_app.session.commit_state ==
                wqn::NoteObservationCommitState::kPersisting;
            for (device_ui_internal::CloudDomain result_domain : kResultDomains) {
                // [persist-worker] Defer ALL Word/Note cloud results while that
                // domain's observation is pending. Applying one now (candidate
                // page / server-invalid both rebuild+save the session) would use
                // the pre-advance snapshot, roll back the worker's cursor, and
                // re-block the UI on the storage queue. Leave it pending + that
                // domain busy (xxx_cloud_completed stays false, so no Finish);
                // the persist result is applied+acked just below this scan, so
                // next iteration this result merges onto the advanced session.
                //
                // [worker-domain-gate] This is now the THIRD line of defense on
                // this ordering, not the only one. The persist worker refuses a
                // second command in the same domain, so a session-writing kind
                // can no longer even reserve while the observation is in flight;
                // and the candidate-page apply stamps the snapshot it was queued
                // with and merges instead of installing when the session moved.
                // Keep it: it is what makes the ordering visible in one place,
                // and the merge path logs when it fires.
                // [deferral-observability] Observe (never alter) this gate. A
                // domain is either word-ish or note-ish, never both, so the
                // boolean below is exactly the old two-if skip's condition.
                const bool result_gated =
                    ((result_domain == device_ui_internal::CloudDomain::kWord ||
                      result_domain == device_ui_internal::CloudDomain::kWordBulk) &&
                     word_commit_pending) ||
                    ((result_domain == device_ui_internal::CloudDomain::kNote ||
                      result_domain == device_ui_internal::CloudDomain::kNoteBulk) &&
                     note_commit_pending);
                TrackHeldCloudResult(result_domain, result_gated);
                if (result_gated) {
                    continue;
                }
                device_ui_internal::CloudResultReady ready;
                ready.domain = result_domain;
                if (!device_ui_internal::TakeCloudResultToApply(
                        result_domain, &ready.generation)) {
                    continue;
                }
                switch (ready.domain) {
                    case device_ui_internal::CloudDomain::kTodo: {
                        todo_cloud_completed = true;
                        const device_ui_internal::TodoCloudResult* todo_result =
                            device_ui_internal::PeekTodoCloudResult(ready.generation);
                        if (todo_result != nullptr) {
                            if (todo_result->content_target_revision != 0) {
                                if (todo_result->result == ESP_OK) {
                                    todo_applied_revision = std::max(
                                        todo_applied_revision,
                                        todo_result->content_target_revision);
                                    todo_retry_attempt = 0;
                                    todo_retry_not_before_ms = 0;
                                } else {
                                    if (todo_retry_attempt < 7) {
                                        ++todo_retry_attempt;
                                    }
                                    const uint8_t shift =
                                        todo_retry_attempt == 0
                                            ? 0
                                            : todo_retry_attempt - 1;
                                    const uint32_t delay_ms = std::min<uint32_t>(
                                        5000u << shift, 300000u);
                                    todo_retry_not_before_ms =
                                        esp_timer_get_time() / 1000 + delay_ms;
                                }
                            }
                            const device_ui_internal::UiUpdate update =
                                ui_runtime.DispatchTodoCloudResult(*todo_result);
                            refresh_schedule =
                                StrongerSchedule(refresh_schedule, update.refresh);
                        } else {
                            ESP_LOGE(kTag, "stale Todo result signal: generation=%lu",
                                     static_cast<unsigned long>(ready.generation));
                        }
                        break;
                    }
                    case device_ui_internal::CloudDomain::kWord:
                    case device_ui_internal::CloudDomain::kWordBulk: {
                        if (ready.domain == device_ui_internal::CloudDomain::kWord) {
                            word_cloud_completed = true;
                        } else {
                            word_bulk_completed = true;
                        }
                        device_ui_internal::WordCloudResult* word_result =
                            device_ui_internal::PeekWordCloudResult(
                                ready.domain, ready.generation);
                        if (word_result != nullptr) {
                            const device_ui_internal::UiUpdate update =
                                ui_runtime.DispatchWordCloudResult(*word_result);
                            refresh_schedule =
                                StrongerSchedule(refresh_schedule, update.refresh);
                        } else {
                            ESP_LOGE(kTag, "stale Word result signal: generation=%lu",
                                     static_cast<unsigned long>(ready.generation));
                        }
                        break;
                    }
                    case device_ui_internal::CloudDomain::kNote:
                    case device_ui_internal::CloudDomain::kNoteBulk: {
                        if (ready.domain == device_ui_internal::CloudDomain::kNote) {
                            note_cloud_completed = true;
                        } else {
                            note_bulk_completed = true;
                        }
                        device_ui_internal::NoteCloudResult* note_result =
                            device_ui_internal::PeekNoteCloudResult(
                                ready.domain, ready.generation);
                        if (note_result != nullptr) {
                            const device_ui_internal::UiUpdate update =
                                ui_runtime.DispatchNoteCloudResult(*note_result);
                            refresh_schedule =
                                StrongerSchedule(refresh_schedule, update.refresh);
                        } else {
                            ESP_LOGE(kTag, "stale Note result signal: generation=%lu",
                                     static_cast<unsigned long>(ready.generation));
                        }
                        break;
                    }
                    case device_ui_internal::CloudDomain::kProblem:
                    case device_ui_internal::CloudDomain::kProblemBulk: {
                        if (ready.domain == device_ui_internal::CloudDomain::kProblem) {
                            problem_cloud_completed = true;
                        } else {
                            problem_bulk_completed = true;
                        }
                        device_ui_internal::ProblemCloudResult* problem_result =
                            device_ui_internal::PeekProblemCloudResult(
                                ready.domain, ready.generation);
                        if (problem_result != nullptr) {
                            const device_ui_internal::UiUpdate update =
                                ui_runtime.DispatchProblemCloudResult(*problem_result);
                            refresh_schedule =
                                StrongerSchedule(refresh_schedule, update.refresh);
                        } else {
                            ESP_LOGE(kTag, "stale Problem result signal: generation=%lu",
                                     static_cast<unsigned long>(ready.generation));
                        }
                        break;
                    }
                    default:
                        break;
                }
                device_ui_internal::AckCloudResult(result_domain, ready.generation);
            }
        }

        // Read-only cache results are independent of RAM/durable word gates.
        // The command owns its card until the generation/op/slot fenced ACK.
        {
            device_ui_internal::PersistResultReceipt receipt;
            wqn::WqnWordEntry entry;
            if (device_ui_internal::TakeWordCardPrefetchResult(&receipt, &entry)) {
                ui_runtime.DispatchWordCardPrefetchResult(receipt.result,
                    receipt.operation_id, std::move(entry));
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kWordCardPrefetch,
                    receipt.generation, receipt.operation_id);
            }
        }

        // [persist-worker] Drain the word observation commit result (moved off
        // the UI task in commit #2). Apply on the UI task, ack with
        // generation+operation_id (only a matching ack frees the slot), and
        // fold in the card-advance refresh the dispatch returns.
        {
            device_ui_internal::PersistResultReceipt word_persist;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kWordObservation,
                    &word_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchWordObservationPersistResult(
                        word_persist.result, word_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kWordObservation,
                    word_persist.generation, word_persist.operation_id);
            }
        }

        // [persist-worker] Drain the typed Word pause/resume cursor ACK.
        {
            device_ui_internal::PersistResultReceipt cursor_receipt;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kWordSessionCursor,
                    &cursor_receipt)) {
                const device_ui_internal::UiUpdate cursor_update =
                    ui_runtime.DispatchWordSessionCursorResult(
                        cursor_receipt.result, cursor_receipt.operation_id);
                refresh_schedule = StrongerSchedule(
                    refresh_schedule, cursor_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kWordSessionCursor,
                    cursor_receipt.generation, cursor_receipt.operation_id);
            }
        }

        // [persist-worker] Drain the word-page scope-switch result (C6b). The
        // durable half -- new scope generation, four session clears, walk cursor
        // -- already ran on the worker; this installs the in-memory half and
        // switches screens, so the scope switch never blocked the UI task.
        {
            device_ui_internal::PersistResultReceipt scope_reset;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kWordSessionReset,
                    &scope_reset)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchWordSessionResetResult(
                        scope_reset.result, scope_reset.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kWordSessionReset,
                    scope_reset.generation, scope_reset.operation_id);
            }
        }

        // [persist-worker] Drain the note observation commit result (moved off
        // the cloud lane in c3). Apply on the UI task and ack with
        // generation+op_id; the dispatch returns kNone on success (invisible
        // bookkeeping) and kSelection on failure so the error surfaces.
        {
            device_ui_internal::PersistResultReceipt note_persist;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kNoteObservation,
                    &note_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchNoteObservationPersistResult(
                        note_persist.result, note_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kNoteObservation,
                    note_persist.generation, note_persist.operation_id);
            }
        }

        // [persist-worker] Drain the problem verdict commit result (moved off
        // the cloud lane in c3). Unlike note, a successful verdict advances the
        // problem view, so the dispatch returns a refresh on both success and
        // failure when the problem page is on screen.
        {
            device_ui_internal::PersistResultReceipt problem_persist;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kProblemVerdict,
                    &problem_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchProblemVerdictPersistResult(
                        problem_persist.result, problem_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kProblemVerdict,
                    problem_persist.generation, problem_persist.operation_id);
            }
        }

        const int64_t now_ms = esp_timer_get_time() / 1000;

        // [persist-worker] Drain the async settings save results (c4). Success
        // installs the value + "已保存" and re-arms the durable schedule;
        // failure keeps the displayed value and asks for a re-Confirm.
        {
            device_ui_internal::PersistResultReceipt settings_persist;
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsNightSleep, &settings_persist)) {
                const auto update = ui_runtime.DispatchNightSleepSaveResult(
                    settings_persist.result, settings_persist.operation_id);
                if (update.state_changed && settings_persist.result == ESP_OK)
                    wqn::SetNightSleepSettings(state.settings.night_sleep);
                refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsNightSleep,
                    settings_persist.generation, settings_persist.operation_id);
            }
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsAutoSync,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchAutoSyncSaveResult(
                        settings_persist.result, settings_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsAutoSync,
                    settings_persist.generation, settings_persist.operation_id);
            }
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsImageRender,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchImageRenderSaveResult(
                        settings_persist.result, settings_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsImageRender,
                    settings_persist.generation, settings_persist.operation_id);
            }
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsVolume,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchVolumeSaveResult(
                        settings_persist.result, settings_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsVolume,
                    settings_persist.generation, settings_persist.operation_id);
            }
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsDefaultDeck,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchDefaultDeckChangeResult(
                        settings_persist.result, settings_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsDefaultDeck,
                    settings_persist.generation, settings_persist.operation_id);
            }
            // [ai-follow] Durable follow toggle: installs the armed choice and
            // pushes it to the worker, or asks for a re-Confirm.
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsAiFollow,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchAiFollowSaveResult(
                        settings_persist.result, settings_persist.operation_id);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsAiFollow,
                    settings_persist.generation, settings_persist.operation_id);
            }
            // [detail] Agent detail tier: no Confirm gesture, so the write is
            // submitted by a debounce hook below. A failure only logs (the
            // status bar already shows the value the user picked) and the hook
            // retries.
            if (device_ui_internal::TakePersistResultToApply(
                    device_ui_internal::PersistKind::kSettingsAgentDetail,
                    &settings_persist)) {
                const device_ui_internal::UiUpdate persist_update =
                    ui_runtime.DispatchAgentDetailSaveResult(
                        settings_persist.result, settings_persist.operation_id,
                        now_ms);
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, persist_update.refresh);
                device_ui_internal::AckPersistResult(
                    device_ui_internal::PersistKind::kSettingsAgentDetail,
                    settings_persist.generation, settings_persist.operation_id);
            }
            // [detail] Per-tick debounce hook (runs whether or not anything was
            // drained): submits the pending tier once it has been stable for a
            // window, and retries a rejected/failed write the same way.
            const device_ui_internal::UiUpdate detail_persist_update =
                ui_runtime.DispatchAgentDetailPersist(now_ms);
            refresh_schedule =
                StrongerSchedule(refresh_schedule, detail_persist_update.refresh);
        }

        const device_ui_internal::UiUpdate time_update =
            ui_runtime.DispatchTimeTick(now_ms);
        refresh_schedule = StrongerSchedule(refresh_schedule, time_update.refresh);

        // Drain captured gestures before expiring the diagnostic double-click
        // window; a queued second tap still belongs to its production time.
        if (!button_consumed_this_iter) {
            const auto settings_update = ui_runtime.DispatchSettingsTick(now_ms);
            refresh_schedule = StrongerSchedule(refresh_schedule, settings_update.refresh);
        }

        const device_ui_internal::UiUpdate ai_tick_update =
            ui_runtime.DispatchAiTick(now_ms);
        refresh_schedule = StrongerSchedule(refresh_schedule, ai_tick_update.refresh);

        // [shell] Status-bar edit mode: 3 s inactivity auto-exit.
        const device_ui_internal::UiUpdate status_timeout_update =
            ui_runtime.DispatchStatusEditTimeout(now_ms);
        refresh_schedule = StrongerSchedule(
            refresh_schedule, status_timeout_update.refresh);

        // v2: while the user is recording, the top toast label needs to tick
        // up so "录音中 00:04" advances once a second. We do this here on
        // the UI task (the audio task only knows about stream samples).
        if (state.screen == wqn::UiScreen::kAi &&
            state.ai.status == wqn::AiSessionStatus::kListening) {
            // Use the recording start time stored in g_state via status_since_ms.
            const int32_t elapsed = static_cast<int32_t>(now_ms - state.ai.status_since_ms);
            if (elapsed >= 0) {
                wqn::SetAiRecordingLabel(elapsed);
            }
        }

wqn::AiStreamingStatusView streaming_view{};
        bool streaming_changed = false;
#if CONFIG_WQN_AI_ENABLE
        streaming_changed = wqn::CopyAiStreamingStatus(&streaming_view);
#endif
        if (streaming_changed) {
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchAiStreamingSnapshot(streaming_view);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
            // Preserve waveform safety independently from schedule merging.
            // The display path retains this across throttle/rejected submits.
            display_tracking.force_next_submission |= update.force_full_refresh;
        }

#if CONFIG_WQN_AI_ENABLE
        wqn::AiSessionState ai_snapshot;
        if (wqn::CopyAiSessionToUi(&ai_snapshot)) {
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchAiSessionSnapshot(ai_snapshot);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }
        // [amp-fix] Pump the flash amp idle-tail timer regardless of screen so
        // stale open-amp state is closed even when the user has navigated away.
        wqn::PollFlashAmpIdle();
        wqn::FlashUiState flash_ui;
        if (wqn::CopyFlashStateToUi(&flash_ui)) {
            flash_connected = flash_ui.connected;
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchFlashSnapshot(flash_ui);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }
#endif

        wqn::AgentSessionState agent_snapshot;
        if (wqn::CopyOpenCodeSessionToUi(&agent_snapshot)) {
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchAgentSnapshot(agent_snapshot);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }

        {
            const auto update = ui_runtime.DispatchHomeStatusPoll(now_ms);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }

        // [follow] Auto-follow step. Runs on EVERY tick (not only when a
        // refresh is already pending): the whole point is to notice that the
        // answer body landed and move the viewport without waiting for another
        // event. Placed after both session snapshots -- it reads their flags --
        // and before the render below, which must see the offset it writes.
        {
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchAiViewportFollow();
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }

        // [picker-stale] Session-picker self-refresh. Runs on the same tick as
        // the follow step and for the same reason: the thing it corrects (a
        // 运行中 marker for a session that already finished) is only wrong
        // because time passed, so nothing but a tick can notice. It no-ops unless
        // the picker is open AND a row claims a run.
        {
            const device_ui_internal::UiUpdate update =
                ui_runtime.DispatchAgentSessionListPoll(now_ms);
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }

        const std::string clock_label = CurrentClockLabel();
        if (display_tracking.presented_revision != wqn::display::kInvalidDisplayRevision)
            background_panel_deferred = false;
        const bool cosmetic_refresh_allowed = !background_panel_deferred &&
            !wqn::ShouldYieldClockRefreshToDeepSleep() &&
            !(wqn::NightSleepPending() && CanPrepareNightSleep(state));
        const bool status_bar_visible = cosmetic_refresh_allowed &&
            device_ui_internal::ScreenShowsStatusBar(state);
        const bool minute_changed = clock_label != last_clock_label;
        if (minute_changed && cosmetic_refresh_allowed) {
            last_clock_label = clock_label;
            const auto update = ui_runtime.DispatchClockMinute(
                !ShouldSkipMinuteTickRefresh(state.screen, clock_label.c_str()));
            refresh_schedule = StrongerSchedule(refresh_schedule, update.refresh);
        }

        const TickType_t now = xTaskGetTickCount();
        const bool power_edge = g_power_status_changed.exchange(false, std::memory_order_acq_rel);
        refresh_schedule = StrongerSchedule(refresh_schedule,
            ui_runtime.DispatchStatusBar(now_ms, status_bar_visible, power_edge).refresh);
        const bool status_reload_due =
            now - last_status_refresh >= kStatusRefreshDelayTicks;
        const bool retained_standby_candidate =
            refresh_schedule == RefreshSchedule::kNone &&
            RetainedStandbyIdleWindow(state);
        const bool interaction_quiet =
            esp_timer_get_time() - g_last_active_us_local >=
            kStatusReloadInteractionQuietUs;
        // The periodic reload reads storage on THIS task (including per-file
        // word-pack verification). During a pack sync the storage service runs
        // back-to-back ~0.5-1s background writes, so those reads serialize
        // behind the write storm and blocked the UI task for 12+s in HIL --
        // and button gesture sampling lives on this task, so presses were
        // silently dropped. Skip the reload while any cloud domain is busy:
        // its inputs are mid-churn anyway and the sync completion event
        // refreshes the UI when the data is actually stable.
        const bool cloud_quiet = !device_ui_internal::IsTodoCloudBusy() &&
            !device_ui_internal::IsWordCloudBusy() &&
            !device_ui_internal::IsNoteCloudBusy() &&
            !device_ui_internal::IsProblemCloudBusy();
        // [persist-worker] The periodic reload reads storage on THIS task; a
        // word/settings commit in the persist worker holds a foreground storage
        // transaction, so a reload here would queue behind it and re-stall the
        // UI. Skip while any persist is in flight, and also while a word, note
        // or problem answer is Prepared-but-not-yet-applied (the wider
        // kPersisting window, covering the Prepare->reserve gap: its session
        // read/write -- reload even runs InitNoteApp() -- would otherwise race
        // the pending commit).
        const bool persist_quiet = !device_ui_internal::IsAnyPersistBusy() &&
            !wqn::HasBufferedWordObservations(state.word_app) &&
            state.word_app.session.commit_state !=
                wqn::WordObservationCommitState::kPersisting &&
            state.note_app.session.commit_state !=
                wqn::NoteObservationCommitState::kPersisting &&
            state.problem_app.commit_state !=
                wqn::ProblemVerdictCommitState::kPersisting;
        // [hang-fix] Surface domains stuck busy past their lane budget; a
        // silent stuck domain looks identical to "cloud slow" from the UI.
        device_ui_internal::WarnStuckCloudDomains();
        if (status_reload_due && !retained_standby_candidate &&
            refresh_schedule == RefreshSchedule::kNone &&
            !button_consumed_this_iter && interaction_quiet && cloud_quiet &&
            persist_quiet) {
            if (state.screen != wqn::UiScreen::kWord) {
                // Storage/Wi-Fi reads are an effect. Build the typed snapshot
                // outside UiRuntime, then reduce that immutable observation
                // into the single owned AppState. The word page is excluded:
                // its session has one live owner and receives typed sync
                // events, so reloading every persistent domain is stale work.
                g_ui_reload_snapshot = state;
                device_ui_internal::LoadUiState(
                    &g_ui_reload_snapshot, /*restore_screen_from_rtc=*/false);
                const device_ui_internal::UiUpdate update =
                    ui_runtime.DispatchStatusReload(
                        std::move(g_ui_reload_snapshot));
                refresh_schedule =
                    StrongerSchedule(refresh_schedule, update.refresh);
            }
            CheckBatteryProtection();
            last_status_refresh = now;
        }

        // Fold RAM acceptance into this frame; do not paint "saving" and then
        // schedule a second e-ink refresh just to advance the card. The buffer
        // lease is acquired before acceptance; durable work stays off UI.
        if (wqn::NightSleepPending()) ui_runtime.RequestWordBatchFlush();
        refresh_schedule = StrongerSchedule(refresh_schedule,
            device_ui_internal::PumpWordObservationCommit(&ui_runtime));
        refresh_schedule = StrongerSchedule(refresh_schedule,
            device_ui_internal::PumpWordSessionCursor(&ui_runtime));
        ApplyDisplayRecoveryGate(&ui_runtime, &display_tracking, &refresh_schedule);
        if (refresh_schedule != RefreshSchedule::kNone &&
            state.screen == wqn::UiScreen::kNote &&
            (wqn::NoteImageLoadingGraceActive(
                 state.note_app, esp_timer_get_time()) ||
             wqn::ProblemImageLoadingGraceActive(
                 state.problem_app, esp_timer_get_time()))) {
            // Image viewer just entered loading: hold the loading-page commit
            // briefly. A cache hit lands within the grace window and the image
            // paints with ONE full refresh instead of loading-page + image
            // back to back (~2.3s of extra e-ink flashing per entry). Slow
            // fetches fall out of the window and show the loading page.
            pending_refresh_schedule = device_ui_internal::StrongerSchedule(
                pending_refresh_schedule, refresh_schedule);
            refresh_schedule = RefreshSchedule::kNone;
        }
        if (refresh_schedule != RefreshSchedule::kNone) {
            // [ui-stack] As above, the frame lives only on this out-of-line
            // render/submit call; it must not inflate DeviceUiTask's frame.
            [&]() __attribute__((noinline)) {
            wqn::UiFrame frame = wqn::RenderUiFrame(state);
            // [force-full-fix] Consume the one-shot flag HERE, after the final
            // render frame is built. RenderUiFrame above checks (but doesn't
            // clear) the flag, so all signature-comparison calls earlier in
            // this tick also saw it. Now we apply it to the actual frame that
            // will be pushed to the EPD, and clear it for the next tick.
            const bool consumed_force_full = wqn::ConsumeForceFullRefresh();
            if (consumed_force_full || display_tracking.force_next_submission) {
                frame.prefer_full_refresh = true;
            }
            const std::string frame_signature = FrameSignature(frame);
            display_tracking.desired_signature = frame_signature;
            const bool has_submission =
                display_tracking.submitted_revision != wqn::display::kInvalidDisplayRevision;
            const bool same_as_submitted =
                has_submission && frame_signature == display_tracking.submitted_signature;
            const bool same_as_presented =
                frame_signature == display_tracking.presented_signature;
            const bool force_submission =
                consumed_force_full || display_tracking.force_next_submission ||
                refresh_schedule == RefreshSchedule::kCommit;
            const wqn::display::WaveformRequirement waveform =
                RequestedWaveform(frame, refresh_schedule, force_submission);
            const bool requires_full =
                waveform == wqn::display::WaveformRequirement::kFull;
            const bool stronger_than_submitted =
                same_as_submitted &&
                (device_ui_internal::RefreshRank(refresh_schedule) >
                     device_ui_internal::RefreshRank(display_tracking.submitted_schedule) ||
                 (requires_full && !display_tracking.submitted_full_refresh));
            const bool should_submit =
                (!same_as_submitted || stronger_than_submitted || force_submission) &&
                (has_submission || !same_as_presented || force_submission);
            ESP_LOGI(kTag,
                     "dispatch refresh: schedule=%s desired_len=%zu submitted_match=%d presented_match=%d force=%d screen=%d tier=%d",
                     device_ui_internal::RefreshScheduleName(refresh_schedule),
                     frame_signature.size(), same_as_submitted ? 1 : 0,
                     same_as_presented ? 1 : 0, force_submission ? 1 : 0,
                     static_cast<int>(state.screen), static_cast<int>(state.ai.tier));
            if (should_submit) {
                // [flash-throttle] Flash streaming updates the sig every ~70ms but
                // the EPD partial takes ~734ms; coalesce into ~300ms refreshes so
                // the panel isn't buried and partial-charge ghosting stays bounded.
                bool skip_for_throttle = false;
                if (state.screen == wqn::UiScreen::kAi &&
                    state.ai.tier == wqn::AiTier::kFlash &&
                    state.ai.flash_is_streaming) {
                    static int64_t last_flash_render_ms = 0;
                    const int64_t now_ms_d = esp_timer_get_time() / 1000;
                    if (now_ms_d - last_flash_render_ms < 300) {
                        skip_for_throttle = true;
                    } else {
                        last_flash_render_ms = now_ms_d;
                    }
                } else if (state.screen == wqn::UiScreen::kAi &&
                           state.ai.tier == wqn::AiTier::kAgent &&
                           (state.agent.stream_active ||
                            state.agent.ui.phase == wqn::AiFeaturePhase::kTranscribing)) {
                    // Agent events can arrive at token/tool cadence. A 500 ms
                    // sampling floor keeps EPD partial refreshes bounded.
                    // [voice-pipe] The voice-transcribe phase streams ASR
                    // deltas into the pending bubble, so it coalesces under the
                    // same floor.
                    static int64_t last_agent_render_ms = 0;
                    const int64_t now_ms_d = esp_timer_get_time() / 1000;
                    if (now_ms_d - last_agent_render_ms < device_ui_internal::kAiStreamingRefreshFloorMs) {
                        skip_for_throttle = true;
                    } else {
                        last_agent_render_ms = now_ms_d;
                    }
                } else if (state.screen == wqn::UiScreen::kAi &&
                           state.ai.tier == wqn::AiTier::kStd &&
                           (state.ai.status == wqn::AiSessionStatus::kStreaming ||
                            state.ai.status == wqn::AiSessionStatus::kTranscribing ||
                            state.ai.status == wqn::AiSessionStatus::kListening)) {
                    // STD now carries thinking, tools and decision events too.
                    // Sample live content at the same floor as Agent; modal
                    // cards and terminal states are outside this streaming gate.
                    static int64_t last_std_render_ms = 0;
                    const int64_t now_ms_d = esp_timer_get_time() / 1000;
                    if (now_ms_d - last_std_render_ms < device_ui_internal::kAiStreamingRefreshFloorMs) {
                        skip_for_throttle = true;
                    } else {
                        last_std_render_ms = now_ms_d;
                    }
                }
                if (skip_for_throttle) {
                    ESP_LOGI(kTag, "stream refresh throttled (coalescing deltas)");
                    pending_refresh_schedule = StrongerSchedule(
                        pending_refresh_schedule, refresh_schedule);
                    display_tracking.force_next_submission = force_submission;
                } else {
                    const wqn::display::DisplaySubmission submission =
                        RequestEpdUiRefresh(
                            frame, frame_signature, ui_runtime.revision(),
                            refresh_schedule, waveform);
                    if (submission.accepted) {
                        ESP_LOGI(kTag,
                                 "display submitted: revision=%llu schedule=%s",
                                 static_cast<unsigned long long>(submission.revision),
                                 device_ui_internal::RefreshScheduleName(refresh_schedule));
                        if (TrackDisplaySubmission(
                                &display_tracking, submission, frame_signature,
                                state.screen, last_clock_label.c_str(), refresh_schedule,
                                frame.night_sleep_notice)) {
                            display_tracking.force_next_submission = false;
                        }
                        g_last_active_us_local = esp_timer_get_time();
                        poll_delay = kUiPollDelayTicks;
                    } else {
                        ESP_LOGW(kTag, "display submission deferred: schedule=%s",
                                 device_ui_internal::RefreshScheduleName(refresh_schedule));
                        pending_refresh_schedule = StrongerSchedule(
                            pending_refresh_schedule, refresh_schedule);
                        display_tracking.force_next_submission = force_submission;
                    }
                }
            } else {
                ESP_LOGI(kTag, "display submission skipped: desired state already represented");
            }
            }();
            LogUiStackHighWater("frame-dispatched");
        }

        // Hand cloud ownership to the display pipeline without an unguarded
        // gap: if the result changed the visible page, RequestEpdUiRefresh()
        // acquired the display lease above before these cloud leases release.
        if (todo_cloud_completed) {
            FinishTodoCloudRequest();
        }
        if (word_cloud_completed) {
            FinishWordCloudRequest();
        }
        if (word_bulk_completed) {
            FinishWordCloudRequest(device_ui_internal::CloudDomain::kWordBulk);
        }
        if (note_cloud_completed) {
            FinishNoteCloudRequest();
        }
        if (note_bulk_completed) {
            FinishNoteCloudRequest(device_ui_internal::CloudDomain::kNoteBulk);
        }
        if (problem_cloud_completed) {
            FinishProblemCloudRequest();
        }
        if (problem_bulk_completed) {
            FinishProblemCloudRequest(device_ui_internal::CloudDomain::kProblemBulk);
        }
        // [deck-autorepair] Drive the independent auto-repair intent AFTER the
        // persist-result dispatch (an ACK clears attribution first) and BEFORE
        // the session/page pumps, so a pending repair blocks a cross-scope
        // session start and the worker submit sees the current gate state.
        ui_runtime.PumpDefaultDeckAutoRepair(now_ms);
        // Result reducers can arm the next intake/sequential stage. Dispatch
        // only after the previous cloud result has released its busy/lease.
        device_ui_internal::PumpWordSessionStart(&ui_runtime);
        device_ui_internal::PumpWordCandidatePrefetch(&ui_runtime);
        // Speculation begins only after this frame's display submission.
        device_ui_internal::PumpWordCardPrefetch(&ui_runtime);
        device_ui_internal::PumpNoteCandidatePrefetch(&ui_runtime);
        device_ui_internal::PumpNoteImageFetch(&ui_runtime);
        device_ui_internal::PumpNoteBodyPackFetch(&ui_runtime);
        pending_refresh_schedule = device_ui_internal::StrongerSchedule(
            pending_refresh_schedule,
            device_ui_internal::PumpNoteObservationCommit(&ui_runtime));
        // [transfer-progress] Poll the runner-side download mailbox; note_app
        // quantizes/throttles so this only schedules a repaint on a real
        // segment step of a download this page is actually waiting on.
        if (state.screen == wqn::UiScreen::kNote) {
            const device_ui_internal::CloudTransferSnapshot transfer =
                device_ui_internal::ReadCloudTransferProgress();
            const device_ui_internal::UiUpdate transfer_update =
                ui_runtime.DispatchTransferProgress(
                    static_cast<uint8_t>(transfer.kind),
                    transfer.generation,
                    transfer.done_bytes,
                    transfer.total_bytes,
                    esp_timer_get_time());
            refresh_schedule =
                StrongerSchedule(refresh_schedule, transfer_update.refresh);
        }
        device_ui_internal::PumpProblemImageFetch(&ui_runtime);
        pending_refresh_schedule = device_ui_internal::StrongerSchedule(
            pending_refresh_schedule,
            device_ui_internal::PumpProblemVerdictCommit(&ui_runtime));
        // Content convergence is level-triggered by SyncCoordinator's durable
        // desired/applied journal. Bulk has independent admission/result
        // slots, so an image/session request cannot suppress convergence and
        // a multi-MB pack transfer cannot block interactive work.
        const int64_t todo_now_ms = esp_timer_get_time() / 1000;
        if (todo_desired_revision > todo_applied_revision &&
            todo_now_ms >= todo_retry_not_before_ms) {
            device_ui_internal::QueueTodoRefreshForRevision(
                todo_desired_revision);
        }
        device_ui_internal::QueueWordReviewRefresh();
        device_ui_internal::QueueNotePackSync();
        device_ui_internal::QueueProblemPackSync();

        // EPD idle deadlines are owned by the display task. The UI may wait
        // until its next real event/minute without starving rail maintenance.

        g_rtc_screen_val = static_cast<int>(state.screen);
        wqn::SetDeepSleepUiPolicy(DeepSleepPolicyForUiState(state));
        const bool night_ui_ready = CanPrepareNightSleep(state);
#if CONFIG_WQN_AI_ENABLE
        if (!wqn::NightSleepPending() || !flash_connected) flash_stop_requested = false;
        if (night_ui_ready && wqn::NightSleepPending() && flash_connected &&
            !flash_stop_requested) {
            // An idle Flash socket still owns the radio. Let the Flash owner
            // close it using its normal asynchronous lifecycle.
            flash_stop_requested = wqn::StopFlashSession() == ESP_OK;
        }
#endif
        wqn::SetNightSleepUiReady(night_ui_ready &&
            pending_refresh_schedule == RefreshSchedule::kNone &&
            display_tracking.submitted_revision == wqn::display::kInvalidDisplayRevision
#if CONFIG_WQN_AI_ENABLE
            && !flash_connected
#endif
        );

        const int64_t idle_ms = (esp_timer_get_time() - g_last_active_us_local) / 1000;
        const bool screen_active = (state.screen == wqn::UiScreen::kTime ||
                                    state.screen == wqn::UiScreen::kAi ||
                                    state.screen == wqn::UiScreen::kWord);
        const bool todo_convergence_due =
            todo_desired_revision > todo_applied_revision &&
            esp_timer_get_time() / 1000 >= todo_retry_not_before_ms;
        const bool retained_standby_ready =
            refresh_schedule == RefreshSchedule::kNone &&
            pending_refresh_schedule == RefreshSchedule::kNone &&
            !todo_convergence_due &&
            CanWaitInRetainedStandby(state);
        // Keep the managed retained-standby state armed across selective
        // minute/sync/display work. Its SleepLease temporarily prevents light
        // sleep; treating that short wake as a standby exit would spam the RTC
        // diagnostic ring twice per minute and obscure real user exits.
        wqn::SetRetainedStandbyUiReady(RetainedStandbyIdleWindow(state));

        if (retained_standby_ready) {
            // Automatic ESP-PM light sleep owns the actual sleep entry. The
            // UI contributes only real deadlines, so GPIO input/cloud/sync/
            // persist notifications remain ordinary FreeRTOS wakeups and all
            // RAM/PSRAM/framebuffer state stays live.
            poll_delay = RetainedStandbyWaitTicks(
                status_bar_visible && (state.screen != wqn::UiScreen::kAi || state.home.wifi_connected),
                todo_desired_revision,
                todo_applied_revision,
                todo_retry_not_before_ms);
        } else if (refresh_schedule != RefreshSchedule::kNone || screen_active) {
            poll_delay = kUiPollDelayTicks;
        } else if (idle_ms < 3000) {
            poll_delay = kUiPollDelayTicks;
        } else {
            poll_delay = kUiIdlePollDelayTicks;
        }

        // [input-capture] Wait for the next button/cloud/sync notify or the
        // nearest real deadline. Before retained standby the short timeout
        // preserves legacy pump/tick behavior; in retained standby the wait is
        // minute/retry/notification driven and may be indefinite.
        poll_delay = DisplayRecoveryPollDelay(display_tracking, poll_delay);
        ulTaskNotifyTake(pdTRUE, poll_delay);
    }
}

// Entry point retained when the optional EPD UI is disabled.
[[maybe_unused]] esp_err_t EnsureDisplayPipelineStarted()
{
    if (device_ui_internal::g_refresh_mutex == nullptr) {
        device_ui_internal::g_refresh_mutex = xSemaphoreCreateMutex();
        if (device_ui_internal::g_refresh_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (device_ui_internal::g_display_result_queue == nullptr) {
        device_ui_internal::g_display_result_queue =
            xQueueCreate(wqn::display::kDisplayResultQueueDepth,
                         sizeof(wqn::display::DisplayResult));
        if (device_ui_internal::g_display_result_queue == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (device_ui_internal::g_refresh_task == nullptr) {
        const BaseType_t refresh_created =
            xTaskCreate(
                device_ui_internal::EpdRefreshTask,
                "wqn_epd_refresh",
                12288,
                nullptr,
                5,
                &device_ui_internal::g_refresh_task);
        if (refresh_created != pdPASS) {
            device_ui_internal::g_refresh_task = nullptr;
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

}  // namespace

namespace wqn {

void NotifyDeviceUiForPowerStatus()
{
    g_power_status_changed.store(true, std::memory_order_release);
    device_ui_internal::NotifyUiTask();
}

void NotifyDeviceUiForNightSleep()
{
    device_ui_internal::NotifyUiTask();
}

esp_err_t StartDeviceUiIfEnabled()
{
#if CONFIG_WQN_EPD_UI_ENABLE
    const esp_err_t display_result = EnsureDisplayPipelineStarted();
    if (display_result != ESP_OK) {
        return display_result;
    }

    // One two-lane runner replaces the three per-domain cloud tasks; see
    // ui/cloud_runner.cpp for the lane policy.
    const esp_err_t runner_result = device_ui_internal::StartCloudRunner();
    if (runner_result != ESP_OK) {
        return runner_result;
    }

    // [persist-worker] Local-write worker (see ui/persist_worker.cpp): word,
    // note and problem observation/verdict commits run on it (settings follow
    // in c4).
    const esp_err_t persist_result = device_ui_internal::StartPersistWorker();
    if (persist_result != ESP_OK) {
        return persist_result;
    }

    // UI state loading verifies word-pack files with a 1 KiB local read buffer,
    // while page rendering has several deep C++ call chains. Keep explicit
    // headroom and monitor it through the HWM logs above.
    const BaseType_t created = xTaskCreate(DeviceUiTask, "wqn_ui", 12288, nullptr, 4, nullptr);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    ESP_LOGI(kTag, "EPD device UI disabled by CONFIG_WQN_EPD_UI_ENABLE");
    return ESP_OK;
#endif
}

esp_err_t ShowStorageRecoveryUi(esp_err_t storage_error, bool preservation_only)
{
#if CONFIG_WQN_EPD_UI_ENABLE
    const esp_err_t start_result = EnsureDisplayPipelineStarted();
    if (start_result != ESP_OK) {
        return start_result;
    }

    return device_ui_internal::RunStorageRecoveryUi(storage_error, preservation_only);
#else
    (void)preservation_only;
    ESP_LOGE(kTag, "storage recovery UI unavailable because EPD UI is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

}  // namespace wqn
