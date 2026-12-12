#pragma once

#include <cstdint>

#include "ai_session.h"
#include "button_input.h"
#include "display/display_types.h"
#include "flash_session.h"
#include "services/sync_service.h"
#include "ui_model.h"

namespace device_ui_internal {

enum class RefreshSchedule;
struct PersistResultReceipt;
struct TodoCloudResult;
struct WordCloudResult;
struct NoteCloudResult;
struct ProblemCloudResult;

// Every source which is allowed to mutate AppState has a typed entry point in
// UiRuntime.  The enum is also emitted in structured logs so event/revision
// sequences can be replayed during M4 hardware validation.
enum class AppEventKind : uint8_t {
    kBootstrap,
    kButton,
    kTodoCloudResult,
    kWordCloudResult,
    kNoteCloudResult,
    kProblemCloudResult,
    kTimeTick,
    kAiTick,
    kAiStreamingSnapshot,
    kAiSessionSnapshot,
    kAiViewportFollow,
    kFlashSnapshot,
    kAgentSnapshot,
    kClockMinute,
    kStatusBar,
    kStatusEditTimeout,
    kStatusReload,
    kSyncResult,
    kDisplayResult,
    kTransferProgress,
    kWordObservationPersist,
    kNoteObservationPersist,
    kProblemVerdictPersist,
    kSettingsPersist,
    // [picker-stale] Diagnose-only marker for the picker's self-refresh arm.
    kAgentListPoll,
    kWordCardPrefetch,
    kSettingsTick,
    kDisplayRecovery,
};

struct UiUpdate {
    AppEventKind event = AppEventKind::kBootstrap;
    RefreshSchedule refresh;
    uint64_t event_sequence = 0;
    uint64_t revision = 0;
    bool state_changed = false;
    bool revision_advanced = false;
    // Safety policy is independent from drawing cadence and pixel changes.
    bool force_full_refresh = false;
};

// Single-task state owner. All methods must be called from DeviceUiTask; worker
// observations enter through typed snapshots or bounded result queues.
class UiRuntime final {
public:
    UiRuntime() = default;
    UiRuntime(const UiRuntime&) = delete;
    UiRuntime& operator=(const UiRuntime&) = delete;

    void Initialize(wqn::AppState&& initial_state);

    const wqn::AppState& state() const { return state_; }
    uint64_t revision() const { return state_.revision; }

    UiUpdate DispatchButton(const wqn::ButtonEvent& event, int64_t event_time_ms);
    UiUpdate DispatchLearningTimeRequired();
    UiUpdate DispatchTodoCloudResult(const TodoCloudResult& result);
    UiUpdate DispatchWordCloudResult(WordCloudResult& result);
    UiUpdate DispatchNoteCloudResult(NoteCloudResult& result);
    UiUpdate DispatchProblemCloudResult(ProblemCloudResult& result);
    UiUpdate DispatchTimeTick(int64_t now_ms);
    UiUpdate DispatchAiTick(int64_t now_ms);
    UiUpdate DispatchAiStreamingSnapshot(const wqn::AiStreamingStatusView& view);
    UiUpdate DispatchAiSessionSnapshot(const wqn::AiSessionState& snapshot);
    // [follow] Per-tick auto-follow step. Must run after the session/agent
    // snapshots (it reads their flags) and before RenderUiFrame (it mirrors the
    // offset it writes into the UI copy so this tick renders the new position).
    // Safe to call unconditionally: it no-ops unless the AI screen is up, the
    // auto-follow setting is on and a turn has armed the follow.
    UiUpdate DispatchAiViewportFollow();
    UiUpdate DispatchFlashSnapshot(const wqn::FlashUiState& snapshot);
    UiUpdate DispatchAgentSnapshot(const wqn::AgentSessionState& snapshot);
    UiUpdate DispatchStatusBar(int64_t now_ms, bool visible, bool power_changed);
    UiUpdate DispatchClockMinute(bool panel_needs_refresh);
    UiUpdate DispatchStatusEditTimeout(int64_t now_ms);
    UiUpdate DispatchSettingsTick(int64_t now_ms);
    UiUpdate DispatchStatusReload(wqn::AppState&& snapshot);
    UiUpdate DispatchSyncResult(const wqn::services::SyncEvent& event);
    UiUpdate DispatchDisplayResult(const wqn::display::DisplayResult& result);
    UiUpdate DispatchDisplayRecovery();
    // Folds the runner-side transfer-progress mailbox into the note domain's
    // waiting-page presentation (quantize + throttle live in note_app).
    UiUpdate DispatchTransferProgress(
        uint8_t kind,
        uint32_t generation,
        uint32_t done_bytes,
        uint32_t total_bytes,
        int64_t now_us);
    bool TakeWordSessionStartRequest(
        wqn::protocol::word_study_v1::CreateSessionRequest* request);
    void RestoreWordSessionStartRequest();
    bool TakeWordCandidatePageRequest(
        wqn::protocol::word_study_v1::CandidatePageRequest* request,
        wqn::PersistedWordSession* snapshot,
        std::string* session_id);
    void RestoreWordCandidatePageRequest();
    bool TakeNoteCandidatePageRequest(
        wqn::protocol::note_study_v1::CandidatePageRequest* request,
        std::string* session_id);
    void RestoreNoteCandidatePageRequest();
    bool TakeNoteImageRequest(
        std::string* note_id, uint8_t* image_index, std::string* image_id,
        bool* gray4,
        uint32_t* progress_generation);
    void RestoreNoteImageRequest();
    bool TakeNoteBodyFetchRequest(std::string* notebook_id,
                                  uint32_t* progress_generation);
    void RestoreNoteBodyFetchRequest();
    bool TakeNoteObservationEffect(
        const std::string& request_id,
        const std::string& occurred_at,
        uint32_t operation_id,
        wqn::DurableNoteObservation* observation,
        wqn::PersistedNoteSession* advanced_session);
    bool TakeProblemImageRequest(
        std::string* problem_id,
        bool* is_solution,
        uint8_t* image_index,
        std::string* image_id,
        bool* gray4);
    void RestoreProblemImageRequest();
    bool TakeProblemVerdictEffect(
        const std::string& request_id,
        const std::string& occurred_at,
        uint32_t operation_id,
        wqn::DurableProblemObservation* observation);

    // [persist-worker] Word observation commit moved to the persist worker
    // (see ui/persist_worker.h). Take mirrors the note/problem effect wrappers;
    // the persist result is applied on the UI task here and returns the
    // card-advance refresh (the worker never touches AppState).
    bool TakeWordObservationEffect(
        const std::string& request_id,
        const std::string& occurred_at,
        uint32_t operation_id,
        wqn::DurableWordObservation* observation,
        wqn::PersistedWordSession* advanced_session);
    UiUpdate DispatchWordObservationPersistResult(const PersistResultReceipt& receipt);
    UiUpdate DispatchWordObservationBuffered(const std::string& request_id,
        const std::string& occurred_at, int64_t now_ms);
    bool TakeWordSessionCursorEffect(uint32_t operation_id,
        wqn::PersistedWordSession* session);
    UiUpdate DispatchWordSessionCursorResult(esp_err_t result, uint32_t operation_id);
    bool TakeWordObservationBatch(uint32_t operation_id, int64_t now_ms,
        std::vector<wqn::DurableWordObservation>* observations,
        wqn::PersistedWordSession* advanced_session);
    void RequestWordBatchFlush();
    bool TakeWordCardPrefetchEntry(uint32_t operation_id, int64_t now_ms,
        wqn::WordPackIndexEntry* entry);
    UiUpdate DispatchWordCardPrefetchResult(esp_err_t result, uint32_t operation_id,
        wqn::WqnWordEntry entry);
    // Take failed inside the pump (cursor desync -> session already moved to
    // kFailed). Route it through FinishEvent so the revision advances and the
    // failure frame is not deduped against the "正在保存" frame's revision.
    UiUpdate DispatchWordObservationTakeFailed();

    // [persist-worker] Note observation commit moved to the persist worker
    // (c3). Same shape as word: bound operation_id, applied only when it still
    // matches the pending commit; Take-failure advances the revision. A success
    // does not refresh (invisible bookkeeping); a failure / Take-failure returns
    // kSelection so the error status reaches the note screen.
    UiUpdate DispatchNoteObservationPersistResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchNoteObservationTakeFailed();

    // [persist-worker] Problem verdict commit moved to the persist worker (c3).
    // Success advances the problem view -> kCommit when on screen; a storage
    // failure / Take-failure only flips the status message -> kSelection.
    UiUpdate DispatchProblemVerdictPersistResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchProblemVerdictTakeFailed();

    // [persist-worker] Async settings saves (c4). op_id must match the pending
    // record armed at Confirm; success installs the value ("已保存", auto-sync
    // additionally triggers RequestSyncNow), failure keeps the displayed value
    // untouched and asks for a re-Confirm. Settings-area refresh either way.
    UiUpdate DispatchAutoSyncSaveResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchImageRenderSaveResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchVolumeSaveResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchNightSleepSaveResult(esp_err_t result, uint32_t operation_id);
    UiUpdate DispatchNightSleepNotice(uint32_t token);
    // [deck-scope] Default-deck switch result (c5). Success installs the deck,
    // resets the in-memory word session (the durable clears already happened
    // inside the worker's marker transaction) and rebuilds the [词] rows;
    // failure keeps the displayed deck and the armed pending pair for retry.
    UiUpdate DispatchDefaultDeckChangeResult(esp_err_t result, uint32_t operation_id);
    // [deck-autorepair] Per-tick pump for the independent auto-repair intent:
    // supplies gates, decides with bounded backoff, and calls
    // SubmitDefaultDeckChange only on kSubmit. Must run after the persist
    // result dispatch (an ACK clears attribution first) and before the word
    // session/prefetch pumps. Owns the state mutation as a typed entry point.
    void PumpDefaultDeckAutoRepair(int64_t now_ms);
    // [word-scope-reset] Applies the durable ACK of a word-page scope switch.
    UiUpdate DispatchWordSessionResetResult(esp_err_t result, uint32_t operation_id);
    // [ai-follow] Durable follow-toggle result (c4 shape). Success installs the
    // armed choice, pushes it to the worker (SetAiAutoFollow, the only bridge to
    // the copy the follow step reads) and relabels the row; a failure keeps the
    // durable value displayed and the armed choice for a re-Confirm.
    UiUpdate DispatchAiFollowSaveResult(esp_err_t result, uint32_t operation_id);
    // [detail] Debounced detail-tier write result. The status-bar value is
    // already mirrored (it has to draw on the cycle's own tick); this only moves
    // the durable bookkeeping. A failure re-anchors the debounce so the retry
    // waits a full window instead of spinning on a failing NVS commit.
    UiUpdate DispatchAgentDetailSaveResult(
        esp_err_t result, uint32_t operation_id, int64_t now_ms);
    // [detail] Per-tick debounce hook -- there is no Confirm gesture to hang the
    // write off. Submits the pending tier once it has been stable for
    // kAgentDetailSaveDebounceMs; a no-op while a write is in flight or when the
    // desired value is already the persisted one.
    UiUpdate DispatchAgentDetailPersist(int64_t now_ms);
    // [picker-stale] Per-tick hook that refreshes the session list while the
    // picker is open and claims a run it cannot re-check. No gesture can do it:
    // the picker is a modal surface that answers only confirm and up/down, so the
    // status-bar slot that reloads the list is unreachable while it is up and the
    // screen-navigation long-press is swallowed by it. The list is therefore
    // frozen for as long as the user sits there, and every row's 运行中 marker is
    // a claim about the moment the list was fetched. See ui_runtime.cpp for the
    // conditions and their cost.
    UiUpdate DispatchAgentSessionListPoll(int64_t now_ms);
    UiUpdate DispatchHomeStatusPoll(int64_t now_ms);

private:
    UiUpdate FinishEvent(
        AppEventKind event,
        RefreshSchedule refresh,
        bool state_changed,
        bool force_revision = false);
    uint64_t NextRevision();

    wqn::AppState state_;
    bool word_boundary_pending_ = false;
    wqn::ButtonEvent word_boundary_event_{};
    uint64_t event_sequence_ = 0;
    int64_t next_signal_sample_ms_ = 0;
    int64_t next_battery_sample_ms_ = 0;
    int64_t home_poll_next_ms_ = 0;
    int64_t home_activity_at_ms_ = 0;
    // [picker-stale] Last attempt at the picker's self-refresh, whether or not
    // the worker accepted it: a rejected poll must not retry on the next tick.
    int64_t agent_list_poll_at_ms_ = 0;
    wqn::ProvisionState settings_provision_phase_ = wqn::ProvisionState::kIdle;
    bool settings_provision_active_ = false;
    std::string settings_provision_ssid_;
};

const char* AppEventKindName(AppEventKind event);

}  // namespace device_ui_internal
