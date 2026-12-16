// Clock utilities: epoch time, build-time seeding, formatted labels, time-app state queries.
// Extracted from device_ui.cpp.

#include "ui_internal.h"

#include <cstdio>
#include <ctime>

#include "power/rtc_timekeep.h"
#include "runtime/wall_clock.h"
#include "provision_manager.h"

namespace device_ui_internal {

std::time_t CurrentUnixTime()
{
    std::time_t now = 0;
    std::time(&now);
    return now;
}

void SeedClockFromBuildTimeIfNeeded()
{
    (void)wqn::power::timekeep::SeedSystemTimeFromBuildTimeIfNeeded();
}

std::string CurrentDateLabel()
{
    if (!wqn::runtime::IsLearningTimeReady()) return "时间未校正";
    const std::time_t now = CurrentUnixTime();
    if (now < kMinReasonableUnixTime) {
        return "--月--日";
    }

    std::tm time_info = {};
    localtime_r(&now, &time_info);
    static constexpr const char* kWeekdays[] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六",
    };
    char buffer[32] = {};
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%d月%d日 %s",
        time_info.tm_mon + 1,
        time_info.tm_mday,
        kWeekdays[time_info.tm_wday]);
    return buffer;
}

std::string CurrentClockLabel()
{
    if (!wqn::runtime::IsLearningTimeReady()) return "--:--";
    const std::time_t now = CurrentUnixTime();
    if (now < kMinReasonableUnixTime) {
        return "--:--";
    }

    std::tm time_info = {};
    localtime_r(&now, &time_info);
    char buffer[8] = {};
    if (std::strftime(buffer, sizeof(buffer), "%H:%M", &time_info) == 0) {
        return "--:--";
    }
    return buffer;
}

std::string CurrentIsoTimestamp()
{
    const auto clock = wqn::runtime::GetWallClockSnapshot();
    const std::time_t now = CurrentUnixTime();
    if (!wqn::runtime::IsCalibratedLearningTime(clock, now)) {
        return "";
    }

    std::tm time_info = {};
    if (gmtime_r(&now, &time_info) == nullptr) return "";
    char buffer[24] = {};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &time_info) == 0) {
        return "";
    }
    const auto after = wqn::runtime::GetWallClockSnapshot();
    if (!after.network_calibrated() || after.epoch != clock.epoch) return "";
    return buffer;
}

const char* TimeTileTitle(wqn::TimeTile tile)
{
    switch (tile) {
        case wqn::TimeTile::kCountdown:
            return "倒计时";
        case wqn::TimeTile::kPomodoro:
            return "番茄钟";
        case wqn::TimeTile::kClock:
        default:
            return "时间";
    }
}

std::string TwoDigit(int value)
{
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "%02d", std::max(0, value));
    return buffer;
}

int CountdownStartField()
{
    return wqn::TimeAppStartField(wqn::TimeTile::kCountdown);
}

int PomodoroStartField()
{
    return wqn::TimeAppStartField(wqn::TimeTile::kPomodoro);
}

std::string ChooseHomePrimaryTimeLine(const wqn::TimeAppState& time_app)
{
    if (!wqn::TimeAppHasActiveTimer(time_app)) return "";
    if (time_app.status == wqn::TimerStatus::kPaused) return "已暂停";
    if (time_app.status == wqn::TimerStatus::kAlerting) return "计时结束";
    if (time_app.phase_ends_unix_seconds >= kMinReasonableUnixTime) {
        const std::time_t end = time_app.phase_ends_unix_seconds;
        std::tm info = {};
        localtime_r(&end, &info);
        char label[24] = {};
        std::strftime(label, sizeof(label), "%H:%M 结束", &info);
        return label;
    }
    return "计时进行中";
}

void UpdateHomePrimaryTimeLine(wqn::UiState* state)
{
    if (state == nullptr) {
        return;
    }
    state->home.primary_time_line = ChooseHomePrimaryTimeLine(state->time_app);
}

bool ScreenShowsStatusBar(const wqn::UiState& state)
{
    if (state.navigation.visible || state.night_sleep_notice != 0 ||
        wqn::IsProvisioningActive()) return false;
    switch (state.screen) {
        case wqn::UiScreen::kProvisioning:
        case wqn::UiScreen::kOpenCode:
            return false;
        case wqn::UiScreen::kNote:
            if (state.problem_app.active)
                return !wqn::ProblemShowsFullScreenImage(state.problem_app);
            return state.note_app.mode != wqn::NoteAppMode::kNoteImageView ||
                state.note_app.image_error || !state.note_app.image_wqni;
        case wqn::UiScreen::kSettings:
#if CONFIG_WQN_GRAY16_TEST_ENABLE
            if (state.settings.dialog == wqn::SettingsDialog::kGray16Test) return false;
#endif
            return state.settings.dialog != wqn::SettingsDialog::kProvisioningResult;
        case wqn::UiScreen::kHome:
        case wqn::UiScreen::kAi:
        case wqn::UiScreen::kTime:
        case wqn::UiScreen::kWord:
        case wqn::UiScreen::kTodo:
            return true;
    }
    return false;
}

bool ScreenUsesClockMinute(const wqn::UiState& state)
{
    if (!ScreenShowsStatusBar(state)) return false;
    if (state.screen == wqn::UiScreen::kTime) {
        return state.time_app.tile == wqn::TimeTile::kClock || state.time_app.config_mode ||
            !wqn::TimeAppHasActiveTimer(state.time_app);
    }
    return state.screen == wqn::UiScreen::kHome || state.screen == wqn::UiScreen::kTodo ||
        state.screen == wqn::UiScreen::kNote;
}

}  // namespace device_ui_internal
