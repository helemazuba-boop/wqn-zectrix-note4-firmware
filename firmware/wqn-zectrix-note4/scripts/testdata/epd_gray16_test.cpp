#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include "display/gray16_test.h"
#include "ssd2683_gray16_waveform.h"

constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_ERR_NOT_FINISHED = 1;
constexpr esp_err_t ESP_ERR_TIMEOUT = 2;
constexpr esp_err_t ESP_ERR_INVALID_ARG = 3;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 4;
constexpr esp_err_t ESP_ERR_NO_MEM = 5;

#define ESP_RETURN_ON_ERROR(expr, ...) do { const auto result_ = (expr); if (result_ != ESP_OK) return result_; } while (0)
#define ESP_RETURN_ON_FALSE(test, error, ...) do { if (!(test)) return (error); } while (0)
template <typename... Args>
void Log(const char*, Args...) {}
#define ESP_LOGI(tag, ...) Log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) Log(__VA_ARGS__)
#define CONFIG_ESP_TASK_WDT_EN 0
#define CONFIG_WQN_GRAY16_TEST_ENABLE 1

int64_t now_us = 0;
int64_t esp_timer_get_time() { return now_us; }
uint8_t last_command = 0;
std::vector<uint8_t> commands, window, pixels;
bool running = true, cancel_at_pon = false, fail_drf = false, fail_write = false;
int lut_loads = 0, white_bases = 0, power_offs = 0;
bool MayContinue() { return running; }

namespace driver {
using namespace wqn;
struct DirtyRect { int x_start_byte, x_end_byte, y_start, y_end; bool valid; };
struct EpdWaveformScope { ~EpdWaveformScope() {} };
@@TRACE_TYPE@@
constexpr int kEpdWidth = 400, kEpdHeight = 300;
constexpr int kCommandBusyTimeoutMs = 5000, kBusyTimeoutMs = 8000, kPartialCommandBusyTimeoutMs = 1500;
constexpr int kPartialRefreshBusyTimeoutMs = 2500, kPanelStatusProbeTimeoutMs = 800;
bool g_epd_powered, g_epd_booster_on;
bool g_epd_rail_powered = false;
bool g_hot_refresh_ok = false;
int64_t g_last_epd_refresh_us = 0;
bool g_previous_framebuffer_synced = false;
bool g_rtc_last_frame_crc_valid = false;
int g_epd_owner_task = 1;
int caller = 1;
int xTaskGetCurrentTaskHandle() { return caller; }
struct EpdFrameTransaction { bool locked() const { return true; } ~EpdFrameTransaction() {} };
int kEpdBytesPerRow = 50;
uint8_t card[15000];
uint8_t* g_framebuffer = card;
int mono_baselines = 0, mono_partials = 0, hard_power_offs = 0;
unsigned g_partial_refreshes_since_full = 0;
Gray16TestTrace* g_gray16_test_trace = nullptr;
struct spi_transaction_t { size_t length; };
int g_spi = 1;
esp_err_t tx_result = ESP_OK;
esp_err_t spi_device_polling_transmit(int, spi_transaction_t*)
{
    now_us += 10;
    return tx_result;
}
@@TRACE_TX@@

constexpr int MALLOC_CAP_INTERNAL = 1, MALLOC_CAP_8BIT = 2, MALLOC_CAP_DMA = 4, MALLOC_CAP_SPIRAM = 8;
int heap_caps_get_free_size(int) { return 1; }
int heap_caps_get_largest_free_block(int) { return 1; }
int uxTaskGetStackHighWaterMark(void*) { return 1; }

void PowerOffEpd(bool send_deep_sleep = true)
{
    if (!send_deep_sleep) ++hard_power_offs;
    g_epd_rail_powered = g_epd_powered = g_epd_booster_on = g_hot_refresh_ok = false;
}
void DropEpdHotState(bool, bool) { g_epd_powered = g_epd_booster_on = g_hot_refresh_ok = false; }
esp_err_t TryPowerOffEpd(int) { PowerOffEpd(); return ESP_OK; }
esp_err_t RefreshEpdFull(bool local, bool full)
{
    assert(!local && full && !g_previous_framebuffer_synced && !g_rtc_last_frame_crc_valid);
    ++mono_baselines;
    g_previous_framebuffer_synced = g_rtc_last_frame_crc_valid = true;
    return ESP_OK;
}
void DrawEpdPixel(int x, int y, bool black)
{
    const uint8_t mask = 0x80 >> (x % 8);
    auto& byte = card[y * kEpdBytesPerRow + x / 8];
    byte = black ? byte & ~mask : byte | mask;
}
esp_err_t SendDirtyRectToPanel(const DirtyRect& rect)
{
    assert(rect.x_start_byte == 23 && rect.x_end_byte == 26 && rect.y_start == 128 && rect.y_end == 151);
    assert(card[128 * 50 + 23] == 0 && card[140 * 50 + 26] == 0xff);
    ++mono_partials;
    return ESP_OK;
}

int pdMS_TO_TICKS(int ms) { return ms; }
void vTaskDelay(int) {}
void FeedTwdtIfSubscribed() {}
const char* esp_err_to_name(int) { return "status"; }
esp_err_t SendCommand(uint8_t value)
{
    commands.push_back(value);
    last_command = value;
    return ESP_OK;
}
esp_err_t SendData(uint8_t value)
{
    if (last_command == 0x83) window.push_back(value);
    return ESP_OK;
}
esp_err_t WaitBusyTimeout(int, const char* operation = "")
{
    if (cancel_at_pon && std::string(operation) == "PON") running = false;
    return fail_drf && std::string(operation) == "DRF" ? ESP_ERR_TIMEOUT : ESP_OK;
}
esp_err_t WriteBytes(const uint8_t* data, size_t size)
{
    if (fail_write) return ESP_ERR_TIMEOUT;
    pixels.insert(pixels.end(), data, data + size);
    return ESP_OK;
}
bool ReadEpdPixel(int x, int y) { return x < 8 && y == 0; }
esp_err_t InitPanelSequence() { return ESP_OK; }
esp_err_t EnsurePanelReadyForWrite(bool hot_reuse) { assert(!hot_reuse); return ESP_OK; }
esp_err_t PreparePanelForLocalPartialWrite() { return ESP_OK; }
esp_err_t WaitPanelStatusReady(int retries, int timeout_ms)
{
    assert(retries == 1 && timeout_ms == kPanelStatusProbeTimeoutMs);
    return ESP_OK;
}
esp_err_t WriteOtpWhiteBase(bool (*)()) { ++white_bases; return ESP_OK; }
void PowerOnEpd() { g_epd_rail_powered = true; }
esp_err_t InitGrayExternalWaveform(const uint8_t*) { ++lut_loads; return ESP_OK; }
esp_err_t LoadGrayExternalWaveform(const uint8_t*) { ++lut_loads; return ESP_OK; }
esp_err_t TurnGrayInternalPowerOff() { ++power_offs; return ESP_OK; }

@@WINDOW@@
@@TRIGGER@@
@@MONO_TRIGGER@@
@@TEST_DRIVER@@
@@DITHER@@
@@RUNNER@@

void Reset()
{
    commands.clear(); window.clear(); pixels.clear();
    running = true;
    cancel_at_pon = fail_drf = fail_write = false;
    lut_loads = white_bases = power_offs = 0;
    mono_baselines = mono_partials = hard_power_offs = 0;
    g_partial_refreshes_since_full = 0;
    g_epd_rail_powered = g_epd_powered = g_epd_booster_on = g_hot_refresh_ok = false;
    std::fill(std::begin(card), std::end(card), 0xff);
}

void Test()
{
    Reset();
    assert(WriteGray16TestPass(Gray16TestMode::kLocalSingle, 0) == ESP_OK);
    assert(commands == std::vector<uint8_t>({0x83, 0x10}));
    assert(window == std::vector<uint8_t>({0, 184, 0, 215, 0, 128, 0, 151, 1}));
    const auto local = pixels;
    assert(local.size() == 192);
    assert(local[0] == 0x55 && local[4] == 0xaa && local[96] == 0xff && local[100] == 0);
    Reset();
    assert(WriteGray16TestPass(Gray16TestMode::kFullHold, 0) == ESP_OK);
    assert(window.empty() && pixels.size() == 30000);
    for (size_t i = 0; i < pixels.size(); ++i) {
        const size_t x = i % 100, y = i / 100;
        const bool inside = x >= 46 && x < 54 && y >= 128 && y < 152;
        assert(pixels[i] == (inside ? local[(y - 128) * 8 + x - 46] : 0));
    }
    Reset();
    Gray16TestTrace trace{1};
    assert(RunGray16TestLut(Gray16TestMode::kFullFive, MayContinue, trace) == ESP_OK);
    assert(lut_loads == 5 && white_bases == 1 && power_offs == 1);
    assert(std::count(commands.begin(), commands.end(), 0x12) == 5);
    assert(pixels[0] == 0x55 && pixels[30000] == 0);
    Reset();
    assert(RunGray16TestLut(Gray16TestMode::kFullSingle, MayContinue, trace) == ESP_OK);
    assert(lut_loads == 1 && white_bases == 1 && pixels[0] == 0x55);
    Reset();
    cancel_at_pon = true;
    assert(RunGray16TestLut(Gray16TestMode::kLocalSingle, MayContinue, trace) == ESP_ERR_NOT_FINISHED);
    assert(std::count(commands.begin(), commands.end(), 0x12) == 0 && power_offs == 0);
    Reset();
    fail_drf = true;
    assert(RunGray16TestLut(Gray16TestMode::kFullFive, MayContinue, trace) == ESP_ERR_TIMEOUT);
    assert(lut_loads == 1 && power_offs == 0);
    Reset();
    fail_write = true;
    assert(RunGray16TestLut(Gray16TestMode::kLocalSingle, MayContinue, trace) == ESP_ERR_TIMEOUT);
    assert(std::count(commands.begin(), commands.end(), 0x12) == 0 && power_offs == 0);
    Reset();
    g_gray16_test_trace = &trace;
    spi_transaction_t tx{64};
    trace.last_command = 0x20;
    assert(TransmitDisplayWrite(&tx, true) == ESP_OK);
    assert(trace.spi_bytes == 8 && trace.pixel_bytes == 0);
    trace.last_command = 0x10;
    assert(TransmitDisplayWrite(&tx) == ESP_OK);
    assert(TransmitDisplayWrite(&tx, true) == ESP_OK);
    assert(trace.spi_bytes == 24 && trace.pixel_bytes == 8 && trace.pixel_us == 10);
    tx_result = ESP_ERR_TIMEOUT;
    assert(TransmitDisplayWrite(&tx, true) == ESP_ERR_TIMEOUT);
    assert(trace.spi_bytes == 24 && trace.pixel_bytes == 8 && trace.spi_us == 40);
    tx_result = ESP_OK;
    g_gray16_test_trace = nullptr;

    Reset();
    caller = 2;
    assert(driver::RunGray16Test(Gray16TestMode::kLocalSingle, 1, MayContinue,
                        Gray16TestStep::kBaselineAndPaint) == ESP_ERR_INVALID_STATE);
    assert(mono_baselines == 0);
    caller = 1;
    running = false;
    assert(driver::RunGray16Test(Gray16TestMode::kLocalSingle, 2, MayContinue,
                        Gray16TestStep::kBaselineAndPaint) == ESP_ERR_NOT_FINISHED);
    assert(mono_baselines == 0);

    Reset();
    assert(driver::RunGray16Test(Gray16TestMode::kMonoDither, 3, MayContinue,
                        Gray16TestStep::kBaselineAndPaint) == ESP_OK);
    assert(mono_baselines == 1 && mono_partials == 1 && hard_power_offs == 0);
    assert(!g_previous_framebuffer_synced && !g_rtc_last_frame_crc_valid && !g_gray16_test_trace);
    assert(std::all_of(std::begin(card), std::end(card), [](auto byte) { return byte == 0xff; }));

    Reset();
    fail_drf = true;
    assert(driver::RunGray16Test(Gray16TestMode::kLocalSingle, 4, MayContinue,
                        Gray16TestStep::kBaselineAndPaint) == ESP_ERR_TIMEOUT);
    assert(mono_baselines == 1 && hard_power_offs == 1 && power_offs == 0);
    assert(!g_previous_framebuffer_synced && !g_rtc_last_frame_crc_valid && !g_gray16_test_trace);
}

void TestWhiteReset()
{
    const auto check_otp_pixels = [](uint8_t drive) {
        assert(window == std::vector<uint8_t>({0, 184, 0, 215, 0, 128, 0, 151, 1}));
        assert(commands == std::vector<uint8_t>({0x83, 0x10, 0x04, 0x12}));
        assert(pixels.size() == 192);
        for (size_t i = 0; i < pixels.size(); ++i) {
            assert(pixels[i] == (i >= 96 && i % 8 >= 4 ? 0xff : drive));
        }
        assert(lut_loads == 0 && white_bases == 0 && power_offs == 1 && hard_power_offs == 0);
        assert(g_partial_refreshes_since_full == 1 && !g_epd_rail_powered);
        assert(!g_previous_framebuffer_synced && !g_rtc_last_frame_crc_valid);
    };
    Reset();
    assert(driver::RunGray16Test(Gray16TestMode::kMonoWhiteReset, 5, MayContinue,
                        Gray16TestStep::kBaselineAndPaint) == ESP_OK);
    assert(mono_baselines == 1);
    check_otp_pixels(0xaa);
    for (const auto mode : {Gray16TestMode::kMonoWhiteReset, Gray16TestMode::kLocalWhiteReset}) {
        Reset();
        assert(driver::RunGray16Test(mode, 6, MayContinue, Gray16TestStep::kResetWhite) == ESP_OK);
        assert(mono_baselines == 0);
        check_otp_pixels(0x55);
    }
    for (const auto step : {Gray16TestStep::kBaselineAndPaint, Gray16TestStep::kPaint}) {
        Reset();
        assert(driver::RunGray16Test(Gray16TestMode::kLocalWhiteReset, 7, MayContinue, step) == ESP_OK);
        assert(mono_baselines == (step == Gray16TestStep::kBaselineAndPaint ? 1 : 0));
        assert(lut_loads == 1 && white_bases == 0 && pixels.size() == 192);
    }
    Reset();
    cancel_at_pon = true;
    assert(driver::RunGray16Test(Gray16TestMode::kLocalWhiteReset, 8, MayContinue,
                        Gray16TestStep::kResetWhite) == ESP_ERR_NOT_FINISHED);
    assert(std::count(commands.begin(), commands.end(), 0x12) == 0);
    assert(g_partial_refreshes_since_full == 0 && hard_power_offs == 1 && power_offs == 0);
    Reset();
    fail_drf = true;
    assert(driver::RunGray16Test(Gray16TestMode::kLocalWhiteReset, 9, MayContinue,
                        Gray16TestStep::kResetWhite) == ESP_ERR_TIMEOUT);
    assert(g_partial_refreshes_since_full == 0 && hard_power_offs == 1 && power_offs == 0);
    Reset();
    assert(driver::RunGray16Test(Gray16TestMode::kLocalSingle, 10, MayContinue,
                        Gray16TestStep::kResetWhite) == ESP_ERR_INVALID_ARG);
    assert(commands.empty() && mono_baselines == 0);
}
}  // namespace driver

namespace wqn {
namespace display {
using DisplayRevision = uint64_t;
constexpr DisplayRevision kInvalidDisplayRevision = 0;
}
namespace runtime {
bool gate_open = true;
enum class SleepBlocker { kDisplay };
struct SleepLease {
    bool acquired;
    static SleepLease TryAcquire(SleepBlocker, const char*, const char*, int) { return {gate_open}; }
    explicit operator bool() const { return acquired; }
};
}
int runs = 0, restored = 0;
Gray16TestStep last_step;
esp_err_t driver_result = ESP_OK, recovery_result = ESP_OK;
void (*while_running)() = nullptr;
esp_err_t RunGray16Test(Gray16TestMode, uint32_t, bool (*may_continue)(), Gray16TestStep step)
{
    ++runs;
    last_step = step;
    assert(may_continue());
    if (while_running) while_running();
    return may_continue() ? driver_result : ESP_ERR_NOT_FINISHED;
}
esp_err_t RefreshEpdFull(bool, bool) { ++restored; return recovery_result; }
bool IsEpdFramebufferSynchronized() { return recovery_result == ESP_OK; }
void NoteEpdActivity() {}
}

namespace owner {
using wqn::display::DisplayRevision;
using wqn::Gray16TestMode;
int g_refresh_mutex = 0, g_refresh_task = 0;
int notifications = 0;
constexpr int portMAX_DELAY = 0;
void xSemaphoreTake(int, int) {}
void xSemaphoreGive(int) {}
void xTaskNotifyGive(int) { ++notifications; }
const char* esp_err_to_name(int) { return "status"; }

bool g_refresh_pending = false, g_refresh_busy = false;
struct { bool pending; } g_secondary{};
struct {
    int failures;
    void Failed(int64_t) { ++failures; }
} g_display_recovery{};
DisplayRevision g_last_presented_revision = 9;

@@OWNER@@

void Test()
{
    const auto mode = Gray16TestMode::kLocalSingle;
    RequestGray16Test(mode);
    assert(!Gray16TestPending());
    g_gray16_test_base_presented = true;
    g_gray16_test_base_mode = mode;
    RequestGray16Test(mode);
    RequestGray16Test(mode);
    std::string signature = "card";
    assert(notifications == 1 && Gray16TestPending());
    assert(RunPendingGray16Test(false, &signature));
    assert(wqn::runs == 1 && wqn::restored == 0 && signature.empty() && !Gray16TestPending());
    assert(g_last_presented_revision == 9);
    const auto completed_run = g_gray16_test_recovery.run_id;
    assert(completed_run != 0);
    CancelGray16Test();
    assert(g_gray16_test_recovery.cancelled_at_us == now_us);
    LogGray16TestRestore(10, "ui", 0, ESP_OK, false);
    assert(g_gray16_test_recovery.run_id == completed_run);
    LogGray16TestRestore(10, "ui", 0, ESP_OK, true);
    assert(g_gray16_test_recovery.run_id == 0);

    RequestGray16Test(mode);
    CancelGray16Test();
    assert(std::strcmp(Gray16TestStopReasonLocked(g_gray16_test_request), "user-cancel") == 0);
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 1);
    RequestGray16Test(mode);
    g_refresh_pending = true;
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 1);
    g_refresh_pending = false;
    RequestGray16Test(mode);
    ++g_last_presented_revision;
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 1);
    RequestGray16Test(mode);
    now_us += kGray16TestBudgetUs;
    assert(std::strcmp(Gray16TestStopReasonLocked(g_gray16_test_request), "deadline") == 0);
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 1);
    RequestGray16Test(mode);
    assert(RunPendingGray16Test(true, &signature) && wqn::runs == 1);
    RequestGray16Test(mode);
    wqn::runtime::gate_open = false;
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 1);
    wqn::runtime::gate_open = true;
    RequestGray16Test(mode);
    wqn::while_running = [] { g_refresh_pending = true; };
    assert(RunPendingGray16Test(false, &signature) && wqn::runs == 2 && wqn::restored == 0);

    g_refresh_pending = false;
    wqn::while_running = nullptr;
    wqn::driver_result = ESP_ERR_TIMEOUT;
    RequestGray16Test(mode);
    assert(RunPendingGray16Test(false, &signature) && wqn::restored == 1);
    wqn::recovery_result = ESP_ERR_TIMEOUT;
    RequestGray16Test(mode);
    assert(RunPendingGray16Test(false, &signature) && g_display_recovery.failures == 1);
    RequestGray16Test(mode);
    assert(!Gray16TestPending());
}

void TestWhiteResetSeries()
{
    using wqn::Gray16TestStep;
    const auto mode = Gray16TestMode::kLocalWhiteReset;
    g_gray16_test_base_presented = true;
    g_gray16_test_base_mode = mode;
    wqn::driver_result = wqn::recovery_result = ESP_OK;
    const auto press = [](Gray16TestMode selected, Gray16TestStep step) {
        std::string signature = "card";
        RequestGray16Test(selected);
        const int before = wqn::runs;
        assert(RunPendingGray16Test(false, &signature));
        assert(wqn::runs == before + 1 && wqn::last_step == step);
    };
    press(mode, Gray16TestStep::kBaselineAndPaint);
    const auto first_series = g_gray16_white_reset_series.id;
    assert(first_series != 0);
    for (unsigned cycle = 1; cycle <= kGray16WhiteResetCycles; ++cycle) {
        assert(g_gray16_white_reset_series.id == first_series);
        assert(g_gray16_white_reset_series.cycle == cycle);
        press(mode, Gray16TestStep::kResetWhite);
        if (cycle < kGray16WhiteResetCycles) {
            assert(g_gray16_white_reset_series.step == Gray16TestStep::kPaint);
            press(mode, Gray16TestStep::kPaint);
        }
    }
    assert(g_gray16_white_reset_series.id == 0);

    press(mode, Gray16TestStep::kBaselineAndPaint);
    const auto expired_id = g_gray16_white_reset_series.id;
    now_us += kGray16WhiteResetSeriesBudgetUs;
    press(mode, Gray16TestStep::kBaselineAndPaint);
    assert(g_gray16_white_reset_series.id != expired_id);
    CancelGray16Test();
    assert(g_gray16_white_reset_series.id == 0);
    press(mode, Gray16TestStep::kBaselineAndPaint);
    ++g_last_presented_revision;
    press(mode, Gray16TestStep::kBaselineAndPaint);
    wqn::driver_result = ESP_ERR_TIMEOUT;
    const int restores = wqn::restored;
    press(mode, Gray16TestStep::kResetWhite);
    assert(g_gray16_white_reset_series.id == 0 && wqn::restored == restores + 1);

    wqn::driver_result = ESP_OK;
    g_gray16_test_base_mode = Gray16TestMode::kMonoWhiteReset;
    press(Gray16TestMode::kMonoWhiteReset, Gray16TestStep::kBaselineAndPaint);
    press(Gray16TestMode::kMonoWhiteReset, Gray16TestStep::kResetWhite);
    assert(g_gray16_white_reset_series.id == 0);
}
}

int main()
{
    driver::Test();
    driver::TestWhiteReset();
    owner::Test();
    owner::TestWhiteResetSeries();
    std::puts("Gray16 developer test: SPI window, pixel packing, phase failures and owner admission PASS");
}
