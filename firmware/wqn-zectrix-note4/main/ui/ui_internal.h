// Internal header for device_ui subsystem (split from device_ui.cpp).
// Exposes cross-file symbols: types, enums, constants, free function declarations,
// and external globals shared between translation units in main/ui/.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "esp_err.h"
#include "display_recovery.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "ui_model.h"
#include "markdown_layout.h"
#include "ai_text_layout.h"
#include "wqn_api.h"
#include "config.h"
#include "display_service.h"
#include "button_input.h"
#include "time_app.h"
#include "services/sync_service.h"
#include "esp_timer.h"
#include "power_manager.h"
#include "ui_layout.h"
#include "typography.h"
#include "ui/ui_widgets.h"
#include "ui/assets/wqn_bitmap_asset.h"
#include "display/display_types.h"

// [agent] Forward-declared rather than including opencode_session.h here: this
// header only needs the type for the label below, and the enum has an explicit
// underlying type so the declaration is complete on its own.
namespace wqn {
enum class OpenCodeRejectReason : uint8_t;
}  // namespace wqn

namespace device_ui_internal {

class UiRuntime;

constexpr std::time_t kMinReasonableUnixTime = 1704067200;  // 2024-01-01 UTC

// ---- Schedule enum and helpers ---------------------------------------------

enum class RefreshSchedule {
    kNone,
    kConfig,
    kAi,
    kClock,
    kSelection,
    kTimer,
    kCoalesced,
    kCommit,
    kImmediate,
    kNavigation,
};

int RefreshRank(RefreshSchedule schedule);
const char* RefreshScheduleName(RefreshSchedule schedule);
TickType_t RefreshDelay(RefreshSchedule schedule);
bool TickReached(TickType_t now, TickType_t due);
TickType_t TicksUntil(TickType_t now, TickType_t due);
RefreshSchedule StrongerSchedule(RefreshSchedule a, RefreshSchedule b);
DisplayRecoveryStatus CopyDisplayRecoveryStatus();
bool RequestDisplayRecovery(int64_t input_at_ms);
#if CONFIG_WQN_GRAY16_TEST_ENABLE
void RequestGray16Test(wqn::Gray16TestMode mode);
void CancelGray16Test();
#endif

// ---- Shared types -----------------------------------------------------------

// UiRect is now defined in ui_layout.h (geometry owned alongside layout
// tokens so ui_widgets.h can reference it without including ui_internal.h).

constexpr TickType_t kCommitRefreshDelay = pdMS_TO_TICKS(120);
constexpr TickType_t kClockRefreshDelay = pdMS_TO_TICKS(80);
constexpr TickType_t kTimerRefreshDelay = pdMS_TO_TICKS(80);
// [feel] Coalescing window for selection moves. 180 ms rarely merged anything
// (real key intervals sit above the ~400-700 ms refresh time) but added its
// full length to EVERY single press; 100 ms keeps burst coalescing while
// cutting ~80 ms off each visible cursor step.
constexpr TickType_t kSelectionRefreshDelay = pdMS_TO_TICKS(100);
constexpr TickType_t kConfigRefreshDelay = pdMS_TO_TICKS(120);
constexpr TickType_t kAiRefreshDelay = pdMS_TO_TICKS(120);
// UI frame sampling only; panel waveform/owner timing stays with DisplayService.
constexpr int64_t kAiStreamingRefreshFloorMs = 500;

// Aliases the model-layer constant (ui_model.h) — the row count must have
// exactly one definition because ui_model.cpp clamps against it too.
constexpr size_t kSettingsItemCount = wqn::kSettingsItemCount;
constexpr size_t kSettingsVisibleRows = 5;
constexpr uint32_t kAutoSyncOptions[] = {0, 15, 30, 60, 240};
constexpr std::size_t kAutoSyncOptionsCount = sizeof(kAutoSyncOptions) / sizeof(kAutoSyncOptions[0]);
constexpr int kVolumeOptions[] = {0, 25, 50, 75, 100};
constexpr std::size_t kVolumeOptionsCount = sizeof(kVolumeOptions) / sizeof(kVolumeOptions[0]);

// kStatusBarRect removed: dead constant (height 30 was never referenced).
// Use kStatusBarHeight / kStatusBarDividerY in ui_layout.h instead.
constexpr UiRect kHomePrimaryRect = {0, kStatusBarHeight, wqn::kEpdWidth,
                                   kHomeAiDividerY + 2 - kStatusBarHeight, "home-clock-and-date"};
constexpr UiRect kTimeStandbyRect = {0, 42, wqn::kEpdWidth, 172, "time-standby"};
constexpr UiRect kTimerRunRect = {0, 32, wqn::kEpdWidth, 268, "timer-run"};
constexpr UiRect kCountdownConfigRect = {0, 70, wqn::kEpdWidth, 205, "countdown-config"};
constexpr UiRect kPomodoroConfigRect = {0, 54, wqn::kEpdWidth, 218, "pomodoro-config"};
constexpr UiRect kSettingsContentRect = {0, 0, wqn::kEpdWidth, wqn::kEpdHeight, "settings-page"};

UiRect ConfigRefreshRect(const wqn::TimeAppState& time_app);

struct BatteryReading {
    int raw = 0;
    int adc_mv = 0;
    int battery_mv = 0;
    int percent = 0;
    int chrg_l = 1;
    int stdby_h = 0;
    bool usb_host_connected = false;
    bool charging = false;
    bool full = false;
    bool external_power_present = false;
    const char* pmu_status = "unknown";
    bool pmu_implemented = false;
};

bool ReadBatteryStatus(BatteryReading* reading);
void CheckLowBatteryProtection(const BatteryReading* reading);
void CheckBatteryProtection();

size_t AutoSyncOptionIndex(uint32_t minutes);
size_t VolumeOptionIndex(int percent);
std::string OnlineSyncStatusLabel(const char* status);
std::string BytesLabel(size_t bytes);
void UpdateSettingsDiagnostics(wqn::UiState* state);

// ---- Time-page internal helpers (defined in page_time.cpp) ----------------

void DrawStatusBar(const char* title, const wqn::HomeSummary& home);
void DrawClockStatusBar(const wqn::HomeSummary& home);
void DrawConfigBox(int x, int y, int width, int height, const std::string& value, const std::string& label, bool selected);
void DrawActionBox(int x, int y, int width, int height, const std::string& label, bool selected);

// ---- Todo/Word cloud request/result types ----------------------------------

enum class TodoCloudOp {
    kRefresh,
    kComplete,
};

struct TodoCloudRequest {
    TodoCloudOp op = TodoCloudOp::kRefresh;
    char todo_id[64] = {};
    char cursor[160] = {};
    uint64_t content_target_revision = 0;
};

struct TodoCloudResult {
    TodoCloudOp op = TodoCloudOp::kRefresh;
    bool cursor_request = false;
    bool has_refreshed_page = false;
    char cursor[160] = {};
    esp_err_t result = ESP_FAIL;
    bool auth_required = false;
    char todo_id[64] = {};
    uint64_t content_target_revision = 0;
    wqn::WqnTodoListPage page;
    wqn::WqnTodoItem todo;
};

enum class WordCloudOp {
    kPackSync,
    kStartSession,
    kFetchSessionPage,
    kClearSession,
};

struct WordCloudRequest {
    bool resume_existing = false;
    bool local_walk = false;
    WordCloudOp op = WordCloudOp::kPackSync;
    char request_id[65] = {};
    char session_id[37] = {};
    char cursor[65] = {};
    // Stable local segment UUID at start; immutable pinned seed (1..64 chars).
    char seed[65] = {};
    // Absolute end cursor recovered from the replayed slot/journal. Used to
    // select a mid-segment resume and arm an exact next-segment start.
    uint32_t local_absolute_cursor = 0;
    bool local_resume_expected = false;
    uint16_t limit = 0;
    uint8_t study_mode = 0;
    // [word-modes-v2] kStartSession only: the sequential walk's continuation
    // point and the intake head's daily new-word budget. The runner rebuilds
    // the protocol request from this struct, so both must travel here.
    // -1 = unset: only the sequential builder branch serializes start_index,
    // and a uint32_t here turned the sentinel into a literal 0 the server
    // rejected (WORD_START_INDEX_UNSUPPORTED).
    int32_t start_index = -1;
    uint16_t new_word_limit = 0;
    // [deck-scope] kStartSession only: the deck the UI scoped the session to.
    // Empty means "every visible deck", which is what the cloud falls back to
    // -- but without carrying the id the device's deck choice silently never
    // reached the server at all. Mirrors NoteCloudRequest::notebook_id.
    char deck_id[37] = {};
    // [ui-gates] kFetchSessionPage only: handle of the session snapshot parked
    // for this page (see g_page_extension in word_cloud.cpp). The snapshot is
    // 168 bytes but not trivially copyable, and CloudJob must stay POD for the
    // union -- and only one candidate page is ever in flight, so a handle is
    // cheaper than a copy and just as safe.
    uint32_t page_extension_handle = 0;
    // [deck-scope] Scope epoch sampled when the request was QUEUED (session
    // ops only). The runner stamps it into the persisted session (the store
    // rejects a save whose epoch is stale) and echoes it in the result so the
    // apply side drops results that straddled a default-deck switch.
    uint32_t scope_generation = 0;
    // kPackSync only: coordinator claim bound to this bulk command.
    uint32_t content_sync_generation = 0;
    uint64_t content_target_revision = 0;
};

struct WordCloudResult {
    std::string control_session_id;
    WordCloudOp op = WordCloudOp::kPackSync;
    esp_err_t result = ESP_FAIL;
    bool auth_required = false;
    bool review_queue_unavailable = false;
    bool legacy_online_fallback = false;
    bool pack_index_ready = false;
    wqn::WordPackIndex pack_index;
    wqn::protocol::word_study_v1::SessionData session;
    wqn::protocol::word_study_v1::CandidatePageData candidate_page;
    wqn::protocol::v3::Error protocol_error;
    std::string message;
    // kStartSession: the compacted session snapshot, already persisted on the
    // runner thread so the 36 KB fsync never runs on the UI task. The apply
    // step only installs it in memory.
    wqn::PersistedWordSession persisted_session;
    esp_err_t session_compact_result = ESP_OK;
    esp_err_t session_persist_result = ESP_OK;
    // Local sequential descriptor identity for the UI's whole-round cursor.
    // total_count is the selected scope total, not one <=500 segment.
    bool local_walk = false;
    uint32_t local_round_total = 0;
    std::string local_scope_deck_id;
    bool local_round_complete = false;
    // Exact segment base and pinned snapshot identity for coherent UI install.
    uint32_t local_segment_start = 0;
    // [deck-scope] Echo of the request's scope epoch (see WordCloudRequest).
    uint32_t scope_generation = 0;
    // [deck-autorepair] kPackSync: the mounted deck catalog built on the
    // RUNNER (bulk lane) after a CONFIRMED full manifest success. The UI apply
    // step only installs this payload in memory and must NEVER read SPIFFS.
    // catalog_authoritative is true ONLY for a full successful manifest walk,
    // for BOTH changed and unchanged manifests -- an unchanged or authoritative
    // empty catalog (all decks deleted) is still evidence about which decks
    // exist, so boot/partial loads stay false and never clear NVS.
    std::vector<wqn::WordDeckInfo> catalog;
    bool catalog_authoritative = false;
};

struct TodoCloudResultReady {
    uint32_t generation = 0;
};

struct WordCloudResultReady {
    uint32_t generation = 0;
};

enum class NoteCloudOp {
    kPackSync,
    kStartSession,
    kFetchSessionPage,
    kFetchImage,
    // Targeted single-notebook pack fetch: the user opened a note whose pack
    // is not on disk and is actively waiting, so it rides the interactive
    // lane (kPackSync stays the bulk full-catalog walk).
    kFetchNotebookPack,
};

struct NoteCloudRequest {
    NoteCloudOp op = NoteCloudOp::kPackSync;
    char request_id[65] = {};
    char session_id[37] = {};
    char cursor[65] = {};
    char notebook_id[37] = {};
    uint16_t limit = 0;
    // kFetchImage: which note/attachment and the content hash to verify.
    char note_id[37] = {};
    char image_id[65] = {};
    uint8_t image_index = 0;
    bool image_gray4 = false;
    // kFetchImage / kFetchNotebookPack: identity of this dispatch in the
    // transfer-progress mailbox; the UI only consumes progress whose
    // generation matches its own record (stale-download defense).
    uint32_t progress_generation = 0;
    // kPackSync only: coordinator claim bound to this bulk command.
    uint32_t content_sync_generation = 0;
    uint64_t content_target_revision = 0;
};

struct NoteCloudResult {
    NoteCloudOp op = NoteCloudOp::kPackSync;
    esp_err_t result = ESP_FAIL;
    bool auth_required = false;
    bool pack_index_ready = false;
    // kFetchNotebookPack: which notebook this result actually belongs to.
    // The UI may have re-armed for a DIFFERENT notebook while this fetch was
    // in flight (browse A -> open B); the apply step must only consume the
    // open intent when these match, otherwise A's result masquerades as B's
    // (false "云端暂无该笔记内容" + a manual retry).
    std::string fetched_notebook_id;
    wqn::NotePackIndex pack_index;
    wqn::protocol::note_study_v1::SessionData session;
    wqn::protocol::note_study_v1::CandidatePageData candidate_page;
    wqn::protocol::v3::Error protocol_error;
    std::string message;
    // kFetchImage: validated WQNI bytes (header + payload) and their id.
    std::string image_id;
    std::shared_ptr<const std::vector<uint8_t>> image_wqni;
    // kStartSession: compacted + already-persisted session snapshot (see
    // WordCloudResult); apply installs it without touching storage.
    wqn::PersistedNoteSession persisted_session;
    esp_err_t session_compact_result = ESP_OK;
    esp_err_t session_persist_result = ESP_OK;
};

struct NoteCloudResultReady {
    uint32_t generation = 0;
};

enum class ProblemCloudOp {
    kPackSync,
    kFetchImage,
};

struct ProblemCloudRequest {
    ProblemCloudOp op = ProblemCloudOp::kPackSync;
    // kFetchImage: which problem/attachment and the content hash to verify.
    char problem_id[37] = {};
    char image_id[65] = {};
    uint8_t image_index = 0;
    // 0 = assets, 1 = solution (the /v3 image route path segment).
    uint8_t image_kind = 0;
    bool image_gray4 = false;
    // kPackSync only: coordinator claim bound to this bulk command.
    uint32_t content_sync_generation = 0;
    uint64_t content_target_revision = 0;
};

struct ProblemCloudResult {
    ProblemCloudOp op = ProblemCloudOp::kPackSync;
    esp_err_t result = ESP_FAIL;
    bool auth_required = false;
    bool pack_index_ready = false;
    wqn::ProblemPackIndex pack_index;
    std::string message;
    // kFetchImage: validated WQNI bytes (header + payload) and their id.
    std::string image_id;
    std::shared_ptr<const std::vector<uint8_t>> image_wqni;
};

// --- Unified cloud runner ---------------------------------------------------
// One executor replaces the three per-domain cloud tasks. Two lanes so bulk
// transfers (pack sync: multi-MB downloads + index rebuilds) can never sit in
// front of interactive work the user is actively waiting on (session start,
// candidate pages, images, todo refresh) -- the "late candidate result blocks
// the word page" class of stalls. Per-domain busy flags, sleep leases, result
// slots and generations keep their existing semantics; only the task/queue
// plumbing is shared.
enum class CloudDomain : uint8_t {
    kTodo,
    kWord,
    kNote,
    kProblem,
    kWordBulk,
    kNoteBulk,
    kProblemBulk,
};
inline constexpr size_t kCloudDomainCount = 7;

enum class CloudLane : uint8_t {
    kInteractive,
    kBulk,
};

struct CloudJob {
    CloudDomain domain = CloudDomain::kTodo;
    // Requests are PODs, so one job slot carries any domain's request.
    union {
        TodoCloudRequest todo;
        WordCloudRequest word;
        NoteCloudRequest note;
        ProblemCloudRequest problem;
    };
    CloudJob() : todo() {}
};

struct CloudResultReady {
    CloudDomain domain = CloudDomain::kTodo;
    uint32_t generation = 0;
};

esp_err_t StartCloudRunner();
bool EnqueueCloudJob(const CloudJob& job);
// [hang-fix] Busy-watch (see cloud_runner.cpp): armed on enqueue, cleared by
// Finish*CloudRequest; the UI loop polls WarnStuckCloudDomains so a domain
// stuck busy past its lane budget is loudly logged instead of dying silent.
void ClearCloudDomainBusyWatch(CloudDomain domain);
void WarnStuckCloudDomains();

// [transfer-progress] Single-writer atomic mailbox for interactive-lane
// downloads (note image / targeted notebook pack). The runner writes freely
// from the HTTP read loop; the UI task polls, quantizes and throttles before
// any e-ink repaint. Latest-value-wins semantics: no queue, no lock, torn
// reads are harmless after quantization. INTERACTIVE LANE ONLY -- the bulk
// lane runs concurrently and must never write here.
enum class CloudTransferKind : uint8_t {
    kNone = 0,
    kNoteImage = 1,
    kNotebookPack = 2,
};
struct CloudTransferSnapshot {
    CloudTransferKind kind = CloudTransferKind::kNone;
    uint32_t generation = 0;
    uint32_t done_bytes = 0;
    uint32_t total_bytes = 0;
};
void BeginCloudTransferProgress(CloudTransferKind kind, uint32_t generation);
void ReportCloudTransferBytes(uint32_t done_bytes, uint32_t total_bytes);
void EndCloudTransferProgress();
CloudTransferSnapshot ReadCloudTransferProgress();
// [input-capture] Register the UI task and wake it on result/sync arrival.
void SetUiTaskToNotify(TaskHandle_t ui_task);
void NotifyUiTask();
// [ack-mailbox] Terminal-result handshake (replaces the retired cloud result
// queue). Producer publishes; UI scans, applies, then acks; busy clears after
// ack.
void PublishCloudResult(CloudDomain domain, uint32_t generation);
bool TakeCloudResultToApply(CloudDomain domain, uint32_t* generation);
void AckCloudResult(CloudDomain domain, uint32_t generation);
// [deferral-observability] Non-consuming twin of TakeCloudResultToApply: is a
// published result still waiting to be applied? Needed because the
// commit-pending deferral in DeviceUiTask only misbehaves when it is actually
// holding a result back -- probing with Take* would consume it. Same mailbox
// state, same atomics, no side effects.
bool HasCloudResultPending(CloudDomain domain);

static_assert(std::is_trivially_copyable_v<TodoCloudResultReady>);
static_assert(std::is_trivially_copyable_v<WordCloudResultReady>);
static_assert(std::is_trivially_copyable_v<NoteCloudResultReady>);
static_assert(std::is_trivially_copyable_v<CloudJob>);
static_assert(std::is_trivially_copyable_v<CloudResultReady>);

void SendTodoCloudResult();
void SendWordCloudResult(CloudDomain domain);
void SendNoteCloudResult(CloudDomain domain);
void SendProblemCloudResult(CloudDomain domain);
const TodoCloudResult* PeekTodoCloudResult(uint32_t generation);
WordCloudResult* PeekWordCloudResult(CloudDomain domain, uint32_t generation);
NoteCloudResult* PeekNoteCloudResult(CloudDomain domain, uint32_t generation);
ProblemCloudResult* PeekProblemCloudResult(CloudDomain domain, uint32_t generation);

bool IsTodoCloudBusy();
bool IsWordCloudBusy();
bool IsNoteCloudBusy();
bool IsProblemCloudBusy();
bool IsWordPackCloudBusy();
bool IsNotePackCloudBusy();
bool IsProblemPackCloudBusy();
void FinishTodoCloudRequest();
void FinishWordCloudRequest(CloudDomain domain = CloudDomain::kWord);
void FinishNoteCloudRequest(CloudDomain domain = CloudDomain::kNote);
void FinishProblemCloudRequest(CloudDomain domain = CloudDomain::kProblem);

bool QueueTodoCloudRequest(const TodoCloudRequest& request);
bool QueueWordCloudRequest(const WordCloudRequest& request);
bool QueueNoteCloudRequest(const NoteCloudRequest& request);
bool QueueProblemCloudRequest(const ProblemCloudRequest& request);

bool QueueTodoRefresh();
bool QueueTodoRefreshForRevision(uint64_t target_revision);
bool QueueTodoRefreshCursor(const std::string& cursor);
bool QueueTodoComplete(const std::string& todo_id, const std::string& cursor);

bool QueueWordReviewRefresh();
bool QueueWordSessionStart(
    const wqn::protocol::word_study_v1::CreateSessionRequest& request);
// [ui-gates] `snapshot` is the session as of THIS request: the runner extends
// and persists it, so a page that lands after the user has answered more words
// cannot clobber the newer durable state (the apply step stamps it).
bool QueueWordCandidatePage(
    const std::string& session_id,
    const wqn::protocol::word_study_v1::CandidatePageRequest& request,
    const wqn::PersistedWordSession& snapshot);
void PumpWordSessionStart(UiRuntime* runtime);
void PumpWordCandidatePrefetch(UiRuntime* runtime);
void PumpWordCardPrefetch(UiRuntime* runtime);
// Rebuilds the note screen's [词] rows from word_app.deck_catalog, excluding
// the current default deck (it lives on the word page itself).
void RebuildNoteWordDeckRows(wqn::UiState* state);

bool QueueNotePackSync();
bool QueueNoteSessionStart(
    const wqn::protocol::note_study_v1::CreateSessionRequest& request);
bool QueueNoteCandidatePage(
    const std::string& session_id,
    const wqn::protocol::note_study_v1::CandidatePageRequest& request);
void PumpNoteCandidatePrefetch(UiRuntime* runtime);
bool QueueNoteImageFetch(
    const std::string& note_id, uint8_t image_index, const std::string& image_id,
    bool gray4,
    uint32_t progress_generation);
void PumpNoteImageFetch(UiRuntime* runtime);
bool QueueNoteBodyPackFetch(
    const std::string& notebook_id, uint32_t progress_generation);
void PumpNoteBodyPackFetch(UiRuntime* runtime);
// [persist-worker] Note observation commit pump (c3). Reserves a persist slot,
// takes the armed effect and enqueues it to the worker (was the cloud lane).
// Returns a refresh to fold into the next iteration's pending schedule for the
// Take-failure path (mirrors word).
RefreshSchedule PumpNoteObservationCommit(UiRuntime* runtime);
// [persist-worker] Word observation commit pump (commit #2). Reserves a persist
// slot, then takes the armed effect and enqueues it to the worker; the card
// stays in kPersisting until the worker result is applied on the UI task.
// Returns a refresh to fold into the NEXT iteration's pending schedule: the
// Take-failure path (cursor desync) mutates state to kFailed after this
// iteration's display commit, so it must request its own repaint.
RefreshSchedule PumpWordObservationCommit(UiRuntime* runtime);
// [persist-worker] Typed pause/resume cursor overlay. Buffer flush must
// finish first; the Word domain gate excludes concurrent observation commits.
RefreshSchedule PumpWordSessionCursor(UiRuntime* runtime);

bool QueueProblemPackSync();
bool QueueProblemImageFetch(
    const std::string& problem_id,
    bool is_solution,
    uint8_t image_index,
    const std::string& image_id,
    bool gray4);
void PumpProblemImageFetch(UiRuntime* runtime);
// [persist-worker] Problem verdict commit pump (c3). Reserves a persist slot,
// takes the armed verdict and enqueues it to the worker (was the cloud lane).
// Returns a refresh to fold into the next iteration's pending schedule.
RefreshSchedule PumpProblemVerdictCommit(UiRuntime* runtime);

bool ApplyTodoCloudResult(
    wqn::UiState* state,
    const TodoCloudResult& result,
    bool* content_changed = nullptr);
bool ApplyWordCloudResult(wqn::UiState* state, WordCloudResult& result);
bool ApplyNoteCloudResult(
    wqn::UiState* state,
    NoteCloudResult& result,
    bool* content_changed = nullptr);
bool ApplyProblemCloudResult(wqn::UiState* state, ProblemCloudResult& result);

bool RefreshTodosFromCloud(wqn::UiState* state);
RefreshSchedule CompleteSelectedTodo(wqn::UiState* state);
RefreshSchedule HandleTodoInput(wqn::UiState* state, wqn::UiInput input);

void ExecuteTodoCloudRequest(const TodoCloudRequest& request);
void ExecuteWordCloudRequest(const WordCloudRequest& request);
void ExecuteNoteCloudRequest(const NoteCloudRequest& request);
void ExecuteProblemCloudRequest(const ProblemCloudRequest& request);

bool LoadValidTokenForTodo(std::string* token);

// ---- State / input ----------------------------------------------------------

bool LoadUiState(
    wqn::UiState* state,
    bool restore_screen_from_rtc = false);
void RetainTimeAppState(const wqn::TimeAppState& state);
bool RestoreRetainedTimeApp(wqn::TimeAppState* state);
bool HasRetainedTimeApp();
void ReadStatusBar(wqn::UiState* state, bool sample_battery);
void BuildHomeSummary(wqn::UiState* state);
void UpdateHomeAiSummary(wqn::UiState* state, int64_t now_ms);

bool SameTimeAppState(const wqn::TimeAppState& a, const wqn::TimeAppState& b);
bool TimeAppStructureChanged(const wqn::TimeAppState& before, const wqn::TimeAppState& after);
bool ScreenShowsStatusBar(const wqn::UiState& state);
bool ScreenUsesClockMinute(const wqn::UiState& state);

RefreshSchedule FinishWordNavigationAfterSave(wqn::UiState* state, esp_err_t result);
RefreshSchedule ApplyButtonEvent(
    const wqn::ButtonEvent& event,
    int64_t event_time_ms,
    wqn::UiState* state);

void OpenSettingsDialog(wqn::UiState* state, wqn::SettingsDialog dialog);

// ---- Render -----------------------------------------------------------------

// Read/written only by the EPD owner, never retained across sleep.
extern bool g_last_rendered_navigation_visible;
esp_err_t DrawNavigationOverlay(const wqn::UiFrame& frame);
#if CONFIG_WQN_INK_MOTION_ENABLE
esp_err_t RefreshNavigationIcon(uint8_t selected, bool moving, bool (*may_continue)());
bool ConsumeInkMotionRepaint();
#endif
esp_err_t DrawNightSleepNotice(const wqn::UiFrame& frame);
esp_err_t RefreshNavigationGrayImage(const wqn::UiFrame& frame, const uint8_t* gray4, size_t size);
esp_err_t RenderFrameToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
wqn::display::DisplaySubmission RequestEpdUiRefresh(
    const wqn::UiFrame& frame,
    const std::string& signature,
    wqn::display::DisplayRevision revision,
    RefreshSchedule schedule,
    wqn::display::WaveformRequirement waveform);
void AcknowledgeDisplayResult(wqn::display::DisplayRevision revision);
// [epd-owner] Sole panel owner: renders frames and independently schedules
// idle maintenance, rechecking queued frames and activity before hardware work.
void EpdRefreshTask(void*);
void DeviceUiTask(void*);

std::string FrameSignature(const wqn::UiFrame& frame);

// ---- Clock ------------------------------------------------------------------

std::time_t CurrentUnixTime();
std::string CurrentClockLabel();
std::string CurrentDateLabel();
std::string CurrentIsoTimestamp();
void SeedClockFromBuildTimeIfNeeded();
const char* TimeTileTitle(wqn::TimeTile tile);
std::string ChooseHomePrimaryTimeLine(const wqn::TimeAppState& time_app);
void UpdateHomePrimaryTimeLine(wqn::UiState* state);
int CountdownStartField();
int PomodoroStartField();
std::string TwoDigit(int value);

// ---- Graphics primitives ----------------------------------------------------

void DrawHorizontalLine(int x, int y, int width);
void DrawVerticalLine(int x, int y, int height);
void DrawRect(int x, int y, int width, int height);
// [agent] Dashed outline for the Agent tier's pending bubble (uncommitted
// transcript / permission ask). Same dash/gap cadence as
// DrawDashedVerticalLine.
void DrawDashedRect(int x, int y, int width, int height);
void DrawRoundedRect(int x, int y, int width, int height, int radius);
// [rowfill] Filled rounded rect: the density-list row selection block and the
// rounded reverse-fill action block (SelectionStyle::kRowFill / kInvert).
void FillRoundedRect(int x, int y, int width, int height, int radius, bool black = true);
void FillRect(int x, int y, int width, int height, bool black);
void ClearRect(const UiRect& rect);
// [L3-semantics] Named black-fill wrappers (defined in graphics.cpp). L2 migrates call sites.
void DrawWqnBitmapAsset(int x, int y, const WqnBitmapAsset& asset, bool black = true);
esp_err_t RefreshRegion(const UiRect& rect, RefreshSchedule schedule);
esp_err_t RefreshStableRegion(const UiRect& rect, RefreshSchedule schedule);
esp_err_t RefreshFrame(const wqn::UiFrame& frame, RefreshSchedule schedule);

esp_err_t DrawClippedText(int x, int y, int max_width, const std::string& text, bool black = true);
esp_err_t DrawCenteredText(int x, int y, int width, const std::string& text, bool black = true);
// Shared Markdown row renderer (markdown_render.cpp). The MdLine must come
// from LayoutMarkdown at the same content_w or geometry desyncs.
esp_err_t DrawMarkdownLine(const MdLine& line, int x, int y, int content_w, int line_h,
                            const lv_font_t* font = nullptr);
std::string LimitForEpd(const std::string& text);
// ---- Bitmap digits and status icons ----------------------------------------

void DrawStandbyClockDigits(int y, const std::string& text);
void DrawConfigDigitsCentered(int x, int y, int width, const std::string& ascii, bool black = true);
// Left-aligned run of the 48px time digits ([0-9:] only) plus its width, for
// hero lines that compose digits with a drawn sign and a CJK unit.
void DrawDigit48Run(int x, int y, const std::string& text, bool black = true);
int MeasureDigit48Run(const std::string& text);
// Draw the existing WiFi glyph only, right-aligned at right_edge.
int DrawWifiStatusIcon(int right_edge, int y, const wqn::HomeSummary& home);
// Draw the existing battery glyph only, right-aligned at right_edge.
int DrawBatteryStatusIcon(int right_edge, int y, const wqn::HomeSummary& home);
// Draw [wifi][battery] status icons right-aligned at right_edge.
// Returns the x just left of the cluster (for drawing time/other text before it).
const char* BatteryIconGlyph(const wqn::HomeSummary& home);
const char* WifiIconGlyph(const wqn::HomeSummary& home);
int DrawStatusBarIcons(int right_edge, int y, const wqn::HomeSummary& home);

// ---- Home page --------------------------------------------------------------

esp_err_t RenderHomeToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
esp_err_t RenderHomePrimaryRegion(const wqn::HomeSummary& home, RefreshSchedule schedule);
esp_err_t RenderHomeStatusBarRegion(const wqn::HomeSummary& home, RefreshSchedule schedule);

// ---- Time page --------------------------------------------------------------

esp_err_t RenderClockStandbyContent();
esp_err_t RenderTimeClockRegion(RefreshSchedule schedule, bool include_date);
esp_err_t RenderCountdownConfigToEpd(const wqn::TimeAppState& time_app);
esp_err_t RenderPomodoroConfigToEpd(const wqn::TimeAppState& time_app);
int TimerInitialSeconds(const wqn::TimeAppState& time_app);
esp_err_t RenderTimerRunToEpd(const wqn::TimeAppState& time_app);
esp_err_t RenderTimerRunRegion(const wqn::TimeAppState& time_app, RefreshSchedule schedule);
esp_err_t RenderTimerActionRegion(const wqn::TimeAppState& time_app, RefreshSchedule schedule);
esp_err_t RenderTimeConfigRegion(const wqn::TimeAppState& time_app, RefreshSchedule schedule);
esp_err_t RenderTimeToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);

// ---- AI page ----------------------------------------------------------------

esp_err_t RenderAiToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
const char* AiStatusLabel(wqn::AiSessionStatus status);
void GetAiScrollBounds(
    std::shared_ptr<const wqn::AiHistorySnapshot> snapshot,
    bool expand_content,
    int bottom_pad,
    int32_t* out_min_scroll,
    int32_t* out_max_scroll);

// [agent] Single source of truth for the AI history's vertical geometry
// (page_ai.cpp). The turn-jump helper reuses it so the jump target and the
// scroll clamp can never disagree about where a block sits.
struct AiHistoryLayout {
    std::vector<int> heights;       // chronological, per message
    std::vector<int> virtual_tops;  // chronological, includes kAiLineGap
    std::vector<std::shared_ptr<const AiTextLayout>> text;
    int total_content_h = 0;
    int anchor_top = 0;  // virtual top of the newest user message (0 if none)
};
std::shared_ptr<const AiHistoryLayout> GetAiHistoryLayout(
    const std::shared_ptr<const wqn::AiHistorySnapshot>& snapshot, bool expand_content);
// Scroll offset that brings the previous/next answer to the top of the
// viewport. `direction` < 0 = older, > 0 = newer. Returns false when there is
// no answer in that direction, so the caller can show the "已最新" style hint
// instead of moving.
bool GetAiTurnJumpOffsetLines(
    std::shared_ptr<const wqn::AiHistorySnapshot> snapshot,
    bool expand_content,
    int bottom_pad,
    int32_t current_scroll,
    int direction,
    int32_t* out_scroll);
// [follow] Scroll offset that parks the newest answer's first line at the top
// of the viewport, or false when the newest entry is not a non-empty assistant
// body (nothing to park on yet -- keep following the live tail). Same geometry
// pass and clamp as GetAiScrollBounds, so a follow target and the scroll bounds
// can never disagree.
bool GetAiNewestAnswerTopOffsetLines(
    std::shared_ptr<const wqn::AiHistorySnapshot> snapshot,
    bool expand_content,
    int bottom_pad,
    int32_t* out_scroll);

// [agent] The Agent tier is rendered by the AI page; this is its branch.
esp_err_t RenderAgentAiToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
// Shared chat-viewport draw (page_ai.cpp). The Agent tier renders its own
// status bar and bottom band but reuses this verbatim, so the two tiers can
// never disagree about how a bubble or a tool block looks.
//
// `bottom_pad` is what this frame leaves clear at the panel's bottom. Pass 0
// unless the caller actually draws something there: RenderAiHistoryViewport and
// the three scroll helpers above all read the same value, and a caller that
// answers it one way for the renderer and another for the clamp is the desync
// their comments warn about.
void RenderAiHistoryViewport(const wqn::AiSessionState& ai,
                             const std::shared_ptr<const wqn::AiHistorySnapshot>& snapshot,
                             int32_t scroll_offset_lines,
                             int bottom_pad);
// Option-bar slots for the Agent tier's two-choice states. The order is the
// ↑/↓ cycle order and the confirm action runs the focused slot.
//
// kQuestion is deliberately NOT part of this enum: its slots are the options the
// gateway projected for a form, so their labels are data, not constants. The
// bar still shows two slots at a time (the geometry and the ↑/↓ arithmetic
// assume exactly two), but it now walks the whole list as a window: the
// question item count is the projected options plus one trailing pseudo-option
// (自定义回答), which escapes the ask by interrupting the run.
enum class AgentOption : uint8_t {
    kSend,
    kReinput,
    kApprove,
    kDeny,
    kCount,
};
// Which two-choice state the option bar currently shows, if any.
enum class AgentOptionMode : uint8_t {
    kNone,
    kConfirmSend,   // voice transcript armed: 发送 / 重新输入
    kPermission,    // gateway ask pending: 同意 / 拒绝
    kQuestion,      // gateway form pending: projected options + 自定义回答
};
AgentOptionMode AgentOptionModeFor(const wqn::AgentSessionState& agent);
// [band] How much of the panel's bottom the current frame leaves clear for the
// Agent tier's option bar: its full height while there is something to answer,
// and 0 for everything else -- including on the STD/Flash tier, which has no
// bottom band at all.
//
// Every caller that needs this number asks here rather than deriving it, because
// the renderer and the scroll clamp must agree. A tier that reserved 22 for the
// clip and 0 for the clamp would let a keypress ask for a window the viewport
// cannot draw -- which is precisely the desync page_ai.cpp's geometry comments
// have been warning about for five rounds.
int StdAiBottomReserve(const wqn::AiSessionState& ai);
void DrawStdAiInteraction(const wqn::UiFrame& frame);
void DrawAgentPendingBubble(const std::string& text, const char* title, size_t max_lines = 3);
void DrawAgentOptionBar(AgentOptionMode mode, uint8_t focused, const wqn::AgentSessionState& agent);
bool StdAiInteractionOwnsInput(const wqn::UiState& state);
bool ApplyStdAiInteractionEvent(const wqn::ButtonEvent& event, int64_t now_ms, wqn::UiState* state,
                                RefreshSchedule* schedule);
int AiBottomReserve(const wqn::AgentSessionState& agent);
// [agent] Names why an Agent request was refused. Every one of these used to
// log the same "busy or empty list", which is indistinguishable when reading a
// device log after the fact. Was static in ui_input.cpp; promoted when the
// picker's stale-marker refresh (ui_runtime.cpp) became a second caller.
const char* AgentRejectLabel(wqn::OpenCodeRejectReason reason);
// The focused slot, clamped to the two the current mode actually offers.
AgentOption AgentFocusedOption(AgentOptionMode mode, uint8_t focused);
const char* AgentOptionLabel(AgentOption option);
// Question walk-list length: the projected options plus the trailing
// 自定义回答 escape (so at least one item, even for a zero-option ask).
int AgentQuestionItemCount(const wqn::AgentSessionState& agent);
// First item of the two-slot window that keeps the focused item visible.
int AgentQuestionWindowStart(const wqn::AgentSessionState& agent, uint8_t focused);
// Focus index shared by the kQuestion render and its confirm action: the item
// count is dynamic, so this clamps a carried-over focus into range.
int AgentQuestionFocusedItem(const wqn::AgentSessionState& agent, uint8_t focused);

// ---- Word page --------------------------------------------------------------

esp_err_t RenderWordToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);

// ---- Note page --------------------------------------------------------------

esp_err_t RenderNoteToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);

// ---- Problem browse (hosted by the note page) -------------------------------

esp_err_t RenderProblemBrowseToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);

// ---- Settings page ----------------------------------------------------------

esp_err_t RenderSettingsToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
esp_err_t RenderProvisioningToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
bool UpdateSettingsDeckStatus(wqn::UiState* state);
bool AnyLocalPersistPending(const wqn::UiState& state);
void InstallSettingsDeckOptions(wqn::UiState* state, bool preserve_focus);

// ---- Todo page --------------------------------------------------------------

esp_err_t RenderTodoToEpd(const wqn::UiFrame& frame, RefreshSchedule schedule);
// EPD-owner only: another page can replace the current draw buffer even when
// its presentation fails and g_last_rendered_screen still says Todo.
void InvalidateTodoRenderCache();

// ---- Extern globals (defined in ui_refresh.cpp) ----------------------------

extern SemaphoreHandle_t g_refresh_mutex;
extern TaskHandle_t g_refresh_task;
extern QueueHandle_t g_display_result_queue;
extern wqn::UiFrame g_pending_frames[2];
extern std::string g_pending_signatures[2];
extern wqn::display::DisplayIntent g_pending_intents[2];
extern std::atomic<int> g_consumer_index;
extern bool g_refresh_pending;
extern int g_rtc_screen_val;
extern TickType_t g_refresh_due_tick;
extern RefreshSchedule g_refresh_schedule;

struct SecondarySlot {
    wqn::UiFrame frame;
    std::string signature;
    wqn::display::DisplayIntent intent;
    RefreshSchedule schedule = RefreshSchedule::kNone;
    TickType_t due_tick = 0;
    bool pending = false;
};
extern SecondarySlot g_secondary;

extern volatile wqn::UiScreen g_last_rendered_screen;

}  // namespace device_ui_internal
