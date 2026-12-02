#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "sdkconfig.h"
#if CONFIG_WQN_GRAY16_TEST_ENABLE
#include "display/gray16_test.h"
#endif
#include "ui/navigation_model.h"
#include "ui/home_model.h"
#include "todo_list_model.h"

#include "ai_history.h"
#include "note_app.h"
#include "opencode_model.h"
#include "problem_app.h"
#include "provision_manager.h"
#include "storage.h"
#include "time_app.h"
#include "word_app.h"
#include "wqn_api.h"

namespace wqn {

enum class UiInput {
    kUp,
    kDown,
    kConfirm,
    kLongConfirm,
    kTopPrevious,
    kTopNext,
};

enum class UiTextStyle {
    kTitle,
    kBody,
    kMeta,
    kSelected,
    kWarning,
    kWrappedBody,
};

enum class AiSessionStatus {
    kIdle,
    // WiFi/audio hardware preparation is in progress. Keep this separate
    // from kWaitingReply so the UI does not show the misleading "识别"
    // status before a recording buffer exists.
    kPreparingCapture,
    kListening,
    kTranscribing,
    kAwaitingConfirmation,
    kAwaitingDecision,
    kWaitingReply,
    kStreaming, // v2 SSE: connected, server is producing events
    kReplyReady,
    kError,
};

// [agent] Tier 2 was Pro: a cloud-side model swap behind the exact same
// endpoint, prompts and reasoning-effort mapping as STD, selected only by an
// `X-WQN-Ai-Tier: pro` header no other client ever sends. It is deprecated and
// replaced by Agent, the OpenCode gateway tier, where the model is chosen
// server-side by the WQN binding. AiTier is never persisted (no NVS field and
// SetAiTier has exactly one caller), so this is a pure in-memory rename.
enum class AiTier : uint8_t {
    kFlash = 0,
    kStd = 1,
    kAgent = 2,
    kCount = 3,
};

AiTier NextAiTier(AiTier current);
// [shell] Thinking effort level shown as the status-bar lightbulb icon
// (off/low/med/high = 0..3 rays). Local-only for now (server controls the real
// thinking level); the status-bar toggle cycles this for display.
enum class ThinkingLevel : uint8_t {
    kOff = 0,
    kLow,
    kMed,
    kHigh,
    kCount = 4,
};

struct AiSessionState {
    std::string pending_input;
    int64_t input_armed_at_ms = 0;
    AiInteraction interaction;
    AiSessionStatus status = AiSessionStatus::kIdle;
    AiTier tier = AiTier::kStd;
    std::string user_text;
    std::string assistant_text;
    std::string pending_text;
    std::string status_detail;
    std::vector<std::string> function_call_summaries;
    std::string conversation_id;
    int64_t status_since_ms = 0;
    size_t page = 0;

    // Flash realtime session fields (used when tier == kFlash)
    std::string flash_transcript;
    std::string flash_pending;
    std::string flash_error;
    std::string flash_status_label;  // [phase-fix] 连接/就绪/录音/识别/生成/播放/错误
    bool flash_is_streaming = false;
    uint32_t flash_turn_epoch = 0;

    // v2 SSE incremental render fields (Std/Pro tiers).
    // assistant_partial is a bounded body-started marker for STD/PRO.
    // Streaming answer text is held in bounded AiHistory segments.
    std::string assistant_partial;
    std::string user_partial;          // transient asr.delta buffer
    int64_t last_render_ms = 0;        // last chunked partial-refresh timestamp

    // v2 multi-turn layout fields: scroll offset for the chat viewport
    // (in 18-px line units, 0 == top of newest message) and toast state for
    // status broadcasts above the viewport. The toast never carries an
    // elapsed-seconds counter by design; the user reaches "still working"
    // signal by the toast being present at all, with a blink dot.
    int32_t scroll_offset_lines = 0;
    // [follow] Per-turn viewport-follow state, owned here because this struct
    // owns the offset it drives. Following parks at each answer's first line
    // and watches subsequent thinking/tool rounds until completion. Manual
    // reading disables it. An epoch and revision bind automatic moves to the
    // turn that armed them, as on Agent.
    bool follow_active = false;
    bool user_moved = false;
    uint32_t follow_epoch = 0;
    uint64_t follow_after_revision = 0;
    bool toast_visible = false;
    std::string toast_label;       // e.g. "\xe2\x97\x8f 录音中 00:04" / "\xe2\x97\x8f 上传…"
    int64_t toast_since_ms = 0;
    int32_t toast_recording_ms = 0;  // running counter for the recording label (only)
    int64_t scroll_no_op_hint_ms = 0; // when Down is pressed at the bottom, briefly stamp a "已最新" hint

    // [shell] Status-bar quick toggles (AI page). Local, cyclable via the
    // status-bar edit mode; NOT wired to backend (thinking level is server-
    // controlled, TTS/Flash sound WIP). See docs/13-ui-design-language.md.
    ThinkingLevel thinking_level = ThinkingLevel::kMed;
    bool tts_on = false;
    bool expand_content = true;   // [expand] default full thinking/tool display (Flash can't toggle)
    // Durable settings-page choice, shared by STD and Agent.
    bool auto_follow = true;
};

// Agent detail is selected by its own gateway setting. The STD collapse toggle
// must not hide Agent content or change its viewport geometry.
inline bool AiHistoryContentExpanded(const AiSessionState& ai)
{
    return ai.tier == AiTier::kAgent || ai.tier == AiTier::kFlash || ai.expand_content;
}

// Returns the current scroll offset in 18-px line units (0 == bottom / newest).
// UI tasks read this under the AI mutex; safe to call from any task.
int32_t GetAiScrollOffsetLines();

enum class TodoSyncStatus {
    kIdle,
    kLoading,
    kReady,
    kSyncFailed,
    kCompleting,
    kCompleteFailed,
    kCompleted,
    kAuthRequired,
};

struct TodoUiState {
    std::vector<WqnTodoItem> todos;
    size_t selected = 0;
    size_t window_start = 0;
    std::string current_cursor;
    bool paging_stale = false;
    std::string completion_task_id;
    std::string completion_title;
    TodoSyncStatus sync_status = TodoSyncStatus::kIdle;
    std::string status_message;
    bool loaded_once = false;
    int total_pending = 0;
    std::string previous_cursor;
    std::string next_cursor;
    bool has_earlier = false;
    bool has_later = false;
};

struct HomeSummary {
    std::string wifi_label = "WiFi";
    std::string battery_label = "--%";
    std::string primary_time_line = "--:--";
    bool timer_status_only = false;
    // Raw state for status-bar icons (font_zectrix). Populated by BuildHomeSummary.
    int battery_percent = 0;
    bool charging = false;
    bool full = false;
    bool wifi_connected = false;
    int wifi_rssi = 0;  // dBm (e.g. -65); 0 if not connected.
    HomeAiCard ai;
    HomeStudyCard study;
    std::string review_label;
    std::string todo_label;
    std::string notice;
};

// Settings-page row count, the single source of truth for every layer that
// indexes settings rows (model clamps, button dispatch, row rendering). It
// lives here — not in device_ui_internal — because the model layer
// (ui_model.cpp) clamps the selection without including ui/ headers.
// Structure (rows, order, dialogs) is specified by docs/development/DEV_DIAGNOSTICS.md.
#if CONFIG_WQN_DEV_MENU_ENABLE
constexpr size_t kSettingsItemCount = 13;
#else
constexpr size_t kSettingsItemCount = 12;
#endif

// Row indices as named constants — dispatch and chip-tag code must reference
// these, never row-number literals (the historical hardcoded 9/8 clamp in
// ui_model.cpp is why this rule exists).
constexpr size_t kSettingsRowWifi = 0;
constexpr size_t kSettingsRowSyncNow = 1;
constexpr size_t kSettingsRowAutoSync = 2;
constexpr size_t kSettingsRowBattery = 3;
constexpr size_t kSettingsRowImageRender = 4;
constexpr size_t kSettingsRowVolume = 5;
constexpr size_t kSettingsRowWordDeck = 6;
// [ai-follow] The auto-follow toggle's new home: it left the AI status-bar
// cluster (where a set-once preference did not belong) for the settings page.
constexpr size_t kSettingsRowAiFollow = 7;
constexpr size_t kSettingsRowNightSleep = 8;
constexpr size_t kSettingsRowAbout = 9;
#if CONFIG_WQN_DEV_MENU_ENABLE
constexpr size_t kSettingsRowDevMenu = 10;
constexpr size_t kSettingsRowFactoryReset = 11;
constexpr size_t kSettingsRowPowerOff = 12;
#else
constexpr size_t kSettingsRowFactoryReset = 10;
constexpr size_t kSettingsRowPowerOff = 11;
#endif

// Second-level dev list (docs/development/DEV_DIAGNOSTICS.md §3): six rows in the five-row
// selection-following window. kDevRowBatteryRaw and
// kDevRowStorage carry the two detail dialogs that used to sit on the root
// list; the flag gates only the root entry row, not these constants.
#if CONFIG_WQN_GRAY16_TEST_ENABLE
constexpr size_t kDevRowGray16Test = 6;
constexpr size_t kDevItemCount = 7;
#else
constexpr size_t kDevItemCount = 6;
#endif
constexpr size_t kDevRowDevInfo = 0;
constexpr size_t kDevRowDevSync = 1;
constexpr size_t kDevRowDevErrors = 2;
constexpr size_t kDevRowBatteryRaw = 3;
constexpr size_t kDevRowStorage = 4;
constexpr size_t kDevRowSleepDiag = 5;
// On-panel sleep/power diagnostic lines (docs/development/DEV_DIAGNOSTICS.md §4.6).
constexpr size_t kSleepDiagLines = 6;

// Which row list the settings page is showing. The dev list is a second-level
// view inside the same UiScreen -- deliberately not a new UiScreen, so the
// top-level navigation ring, the retained deep-sleep screen ID and the sleep
// policy per screen all stay untouched.
enum class SettingsView {
    kRoot,
    kDev,
};

enum class SettingsDeckStatus { kReady, kEmpty, kLoading, kFailed };

enum class SettingsDialog {
    kNone,
    kWifiManage,
    kAutoSync,
    kBattery,
    kStorage,
    kImageRendering,
    kVolume,
    kDefaultWordDeck,
    kAiFollow,
    kNightSleep,
    kDevInfo,
    kDevSync,
    kDevErrors,
    kSleepDiag,
    kFactoryReset,
    kPowerOff,
    kAbout,
    kBatterySummary,
    kPairing,
    kProvisioningResult,
#if CONFIG_WQN_GRAY16_TEST_ENABLE
    kGray16Test,
#endif
};

// [dev-diag] One formatted error-log line for the Dev error dialog, built at
// snapshot time by UpdateSettingsDiagnostics from a wqn::ErrorRecord copy.
// POD with a fixed buffer: SettingsAppState (and UiFrame) are copied by value
// on every render, so published payloads stay trivially copyable.
struct SettingsErrorLine {
    bool valid = false;
    char text[96] = {};
};

// [dev-diag] One formatted sleep/power diagnostic line, built at snapshot time
// by UpdateSettingsDiagnostics from a wqn::runtime::SleepDiagnosticEvent copy.
// POD with a fixed buffer for the same reason as SettingsErrorLine above.
struct SettingsSleepDiagLine {
    bool valid = false;
    char text[96] = {};
};

struct SettingsDiagnosticsSnapshot {
    bool battery_valid = false;
    bool external_power_present = false;
    bool flash_valid = false;
    bool nvs_valid = false;
    bool psram_valid = false;
    int adc_raw = 0;
    int adc_mv = 0;
    int battery_mv = 0;
    int battery_percent = 0;
    bool charging = false;
    bool full = false;
    uint32_t flash_size = 0;
    size_t nvs_used_entries = 0;
    size_t nvs_free_entries = 0;
    size_t nvs_total_entries = 0;
    size_t psram_total = 0;
    size_t psram_free = 0;
    size_t psram_used = 0;
    std::string mac_label;
    std::string firmware_version;
    std::string board_id;
    std::string idf_target;
    std::string idf_version;
    std::string content_sync_label;
    // [dev-diag] Dev-menu fields (structure fixed by docs/development/DEV_DIAGNOSTICS.md).
    // Filled by UpdateSettingsDiagnostics on dialog open / state reload; the
    // Kconfig flag only gates the visible rows, these fields always exist.
    std::string git_commit;  // configure-time git describe, "unknown" fallback
    std::string build_time;  // configure-time build timestamp
    std::string reset_reason_label;
    std::string uptime_label;
    size_t heap_free = 0;
    size_t heap_min_free = 0;
    // Sync diagnostics, formatted into fixed display lines at snapshot time
    // (render draws them verbatim; DrawClippedText clips overflow).
    std::string sync_diag_summary;               // row value: last round result
    std::array<std::string, 7> sync_diag_lines;  // dialog body, top to bottom
    // Error-log ring copy, oldest first, formatted one line per record.
    std::string error_count_label;      // row value: "3 条" / "无"
    size_t error_line_count = 0;
    SettingsErrorLine error_lines[6];
    // [dev-diag] Sleep/power diagnostics (docs/development/DEV_DIAGNOSTICS.md §4.6): the ring
    // lives in RTC slow memory and is only readable through
    // CopySleepDiagnosticEntries, so this copy is the on-panel view of it.
    // Newest first, formatted at snapshot time like the error lines.
    std::string sleep_diag_count_label;  // row value: "12 条" / "无"
    size_t sleep_diag_line_count = 0;
    SettingsSleepDiagLine sleep_diag_lines[kSleepDiagLines];
};

struct SettingsAppState {
    size_t selected = 0;
    // Second-level dev list (kDevItemCount rows) opened from the root row
    // kSettingsRowDevMenu; long-Confirm returns to kRoot. Defaults to kRoot so
    // a deep-sleep wake or a fresh state reload never lands in the dev list.
    SettingsView view = SettingsView::kRoot;
    size_t dev_selected = 0;
#if CONFIG_WQN_GRAY16_TEST_ENABLE
    Gray16TestMode gray16_test_mode = Gray16TestMode::kFullFive;
#endif
    size_t wifi_action_selected = 0;
    // A single diagnostic Confirm waits out the driver's double-click window.
    // Transient interaction state, never persisted or restored across sleep.
    bool sync_confirm_pending = false;
    int64_t sync_confirm_at_ms = 0;
    SettingsDialog dialog = SettingsDialog::kNone;
    NightSleepSettings night_sleep;
    NightSleepSettings night_sleep_draft;
    size_t night_sleep_selected = 0;
    uint8_t night_sleep_time_field = 0;  // 0 = list, 1 = hour, 2 = minute.
    uint32_t night_sleep_save_op_id = 0;
    size_t auto_sync_selected = 0;
    uint32_t auto_sync_interval_min = 0;
    int volume_percent = 100;
    size_t volume_selected = 0;
    ImageRenderMode image_render_mode = ImageRenderMode::kGray16;
    size_t image_render_selected = 1;
    // 「WQN Word 默认词库」单选对话框: option 0 is the fixed 「全部词库」
    // (empty id), the rest mirror the mounted word deck catalog.
    std::vector<WordDeckInfo> word_deck_options;
    SettingsDeckStatus word_deck_status = SettingsDeckStatus::kReady;
    size_t word_deck_selected = 0;
    // Display value of the settings row (empty = 全部词库).
    std::string default_word_deck_id;
    std::string default_word_deck_title;
    std::string sync_status;
    std::string notice;
    // [ai-follow] 「AI 回复时翻页」 row (settings index kSettingsRowAiFollow).
    // auto_follow is the durable value the row displays and the value the ACK
    // installs; the worker's AiSessionState::auto_follow is the copy the follow
    // step actually reads, and SetAiAutoFollow is the only bridge. The dialog
    // focus is separate so an Up/Down repaint cannot be deduped away. The
    // pending trio follows the c4 shape: Confirm arms the choice, a successful
    // submit records its op id, and only the matching ACK installs it (a failed
    // one keeps the armed choice so a re-open preselects it).
    bool auto_follow = true;
    size_t ai_follow_selected = 0;  // option index: 0 = 开 (the default), 1 = 关
    bool pending_auto_follow = true;
    bool auto_follow_pending_valid = false;
    uint32_t auto_follow_save_op_id = 0;
    // [detail] Agent-tier detail tier (0 简要 / 1 标准 / 2 详细). There is no
    // Confirm gesture here: a status-bar cycle mirrors the value into the worker
    // and into the UI copy immediately (it has to draw on this tick), and only
    // the DURABLE write is deferred. Rapid cycles -- and the double-confirm
    // undo, which lands back on the persisted value -- therefore collapse into
    // at most one write of the value the user settles on. desired is what the
    // status bar shows, persisted is what NVS holds, and a nonzero save op id
    // means `inflight` is the value being written right now. The defaults match
    // kOpenCodeDetailDefault so an absent key is a no-op at boot.
    uint8_t agent_detail_desired = kOpenCodeDetailDefault;
    uint8_t agent_detail_persisted = kOpenCodeDetailDefault;
    uint8_t agent_detail_inflight = 0;
    uint32_t agent_detail_save_op_id = 0;
    int64_t agent_detail_last_change_ms = 0;
    // [persist-worker] In-flight/failed async settings saves (c4). Confirm arms
    // the chosen value here (pending_* + *_pending_valid) and, on a successful
    // submit, its dispatch operation id. The UI shows "正在保存" and only installs
    // the value ("已保存" and re-arms auto-sync) when the durable
    // result comes back with a matching id. A submit reject or a write failure
    // KEEPS the armed value (*_pending_valid stays true, op id back to 0) so a
    // re-open preselects it and the user re-Confirms; only success/cancel
    // clears it. 0 is a valid interval/volume, so the *_valid flag -- not a zero
    // sentinel -- marks "armed".
    uint32_t pending_auto_sync_minutes = 0;
    bool auto_sync_pending_valid = false;
    uint32_t auto_sync_save_op_id = 0;
    int pending_volume_percent = 0;
    bool volume_pending_valid = false;
    uint32_t volume_save_op_id = 0;
    ImageRenderMode pending_image_render_mode = ImageRenderMode::kGray16;
    bool image_render_pending_valid = false;
    uint32_t image_render_save_op_id = 0;
    // [deck-scope] In-flight/failed default-deck switch (c5). NOTHING is
    // installed optimistically: the deck, the session reset and the [词] rows
    // all wait for the durable ACK of the worker's marker-protocol
    // transaction. On failure the pending pair stays armed (re-open preselects
    // it, re-Confirm retries) and the displayed deck remains the old one.
    std::string pending_word_deck_id;
    std::string pending_word_deck_title;
    bool word_deck_pending_valid = false;
    uint32_t word_deck_save_op_id = 0;
    // [wifi-redundancy] Render-side cache of the stored WiFi identity, filled by
    // UpdateSettingsDiagnostics for the WiFi-manage row/dialog. Empty = not set.
    char wifi_primary_ssid[33] = {};
    char wifi_backup_ssid[33] = {};
    char wifi_active_ssid[33] = {};
    bool wifi_online = false;
    uint32_t wifi_switch_op_id = 0;
    SettingsDiagnosticsSnapshot diagnostics;
};

struct UiRuntimeStatus {
    bool wifi_enabled = false;
    bool wifi_connected = false;
    bool paired = false;
    bool syncing = false;
    std::string token_mask;
    std::string claim_code;
    std::string last_sync_status;
};

// [shell] Status-bar edit mode (global, currently AI page only): which toggle
// icon is selected and when the last edit happened (for the 3 s exit timeout).
// The toggle VALUES themselves live in the per-page app state (e.g. AI's
// thinking_level / tts_on / expand_content in AiSessionState).
struct StatusBarEditState {
    bool active = false;
    uint8_t selected = 0;       // index into the page's toggle list
    int64_t last_action_ms = 0; // for 3 s inactivity auto-exit
    int64_t last_cycle_ms = 0;  // [shell] ts of last forward cycle; a 2nd short
                                // confirm within kStatusBarEditDblMs = save & exit
};

// [agent] Focus inside the Agent tier's bottom option bar (the two-choice
// pending states: 发送/重新输入 and 同意/拒绝). 0 = first slot, 1 = second.
// Purely UI-owned -- the OpenCode session layer never sees it -- and reset by
// the input path whenever the pending state changes, so the focus can never
// point at a slot that no longer exists.
struct AgentOptionState {
    uint8_t focused = 0;
};

// Reducer-owned gesture memory. Keeping these values inside AppState removes
// hidden file-static history from button reduction, so replaying the same
// timestamped input sequence starts from and produces the same state.
struct UiGestureState {
    bool flash_ptt_started = false;
    bool agent_ptt_started = false;
    bool std_ptt_started = false;
    int64_t std_decision_press_ms = 0;
    int64_t last_ai_confirm_tap_ms = 0;
    // [agent] Separate from last_ai_confirm_tap_ms on purpose: on the AI page a
    // double-confirm enters status-bar edit mode, but in the Agent session
    // picker the same gesture re-attaches to a running stream. Sharing one
    // timestamp would let a tap in one mode satisfy the other's window.
    int64_t last_agent_confirm_tap_ms = 0;
};

// M4: the application state has exactly one owner (UiRuntime on DeviceUiTask).
// `revision` is advanced by the reducer for every accepted state mutation and
// is also used as the revision of the resulting DisplayIntent.  Keep the
// UiState alias during page-by-page migration so render code does not need a
// flag-day rename.
struct AppState {
    uint64_t revision = 0;
    uint32_t night_sleep_notice = 0;
    UiScreen screen = UiScreen::kHome;
    NavigationState navigation;
    StatusBarEditState status_edit;
    UiGestureState gestures;
    AgentOptionState agent_option;  // [agent] option-bar focus
    size_t selected_home_task = 0;
    std::string home_viewed_session_id;
    int64_t home_viewed_result_version = 0;
    UiRuntimeStatus status;
    AiSessionState ai;
    AgentSessionState agent;
    TimeAppState time_app;
    WordAppState word_app;
    NoteAppState note_app;
    // Problem browse layer hosted by the note screen ([题] mixed rows).
    ProblemAppState problem_app;
    TodoUiState todo;
    SettingsAppState settings;
    HomeSummary home;
};

using UiState = AppState;

struct UiLine {
    UiTextStyle style = UiTextStyle::kBody;
    std::string text;
};

struct UiFrame {
    uint32_t night_sleep_notice = 0;
    UiScreen screen = UiScreen::kHome;
    NavigationState navigation;
    bool prefer_full_refresh = false;
    bool paired = false;
    std::string claim_code;
    ProvisionState provisioning_phase = ProvisionState::kIdle;
    std::string provisioning_ssid;
    StatusBarEditState status_edit;  // [shell] status-bar edit mode for render
    AgentOptionState agent_option;   // [agent] option-bar focus for render
    HomeSummary home;
    AiSessionState ai;
    AgentSessionState agent;
    std::shared_ptr<const AiHistorySnapshot> ai_history;
    uint64_t ai_history_revision = 0;
    TodoUiState todo;
    TimeAppState time_app;
    WordAppSnapshot word_app;
    NoteAppSnapshot note_app;
    ProblemAppSnapshot problem_app;
    SettingsAppState settings;
    size_t selected_home_task = 0;
    std::vector<UiLine> lines;
};

void ClampUiSelection(UiState* state);
void HandleUiInput(UiState* state, UiInput input);
bool NavigateUiToScreen(UiState* state, UiScreen target);
size_t AiSessionTextPageCount(const AiSessionState& ai);
size_t AiSessionPageCount(const AiSessionState& ai);
bool TickAiSession(UiState* state, int64_t now_ms);
UiFrame RenderUiFrame(const UiState& state);
void RequestForceFullRefresh();  // one-shot: next RenderUiFrame forces full refresh
bool ConsumeForceFullRefresh();  // returns true if flag was set, then clears it

}  // namespace wqn
