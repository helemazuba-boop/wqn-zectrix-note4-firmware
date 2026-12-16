// Included by the RAM batch fixture. Exercise the actual menu, save receipt,
// batch and screen reducers together. The worker and page entry are host seams.
#include "ui/navigation_model.h"
#include <cassert>

namespace wqn {
enum class NoteObservationCommitState { kIdle, kPersisting };
enum class ProblemVerdictCommitState { kIdle, kPersisting };
constexpr int64_t kHomeAgentActiveMs = 1000, kHomeAgentFreshMs = 2000;
struct UiState {
    struct { struct { int64_t checked_at_ms{}; } home; } agent;
    struct {} time_app;
    UiScreen screen = UiScreen::kWord;
    NavigationState navigation;
    WordAppState word_app;
    struct { struct { NoteObservationCommitState commit_state{}; } session; std::string message; } note_app;
    struct { bool active{}; ProblemVerdictCommitState commit_state{}; std::string message; } problem_app;
};
uint32_t worker_operation;
unsigned transitions;
void ApplyUiScreenTransition(UiState*, UiScreen) {
    assert(worker_operation == 0); // A scoped Word exit can now reserve its reset.
    ++transitions;
}
bool IsProvisioningActive() { return false; }
namespace services { void RequestWordOutboxUpload() {} }
@@NAVIGATE@@
}

namespace device_ui_internal {
enum class RefreshSchedule { kNone, kSelection, kNavigation, kCommit };
enum class AppEventKind { kButton, kWordObservationPersist };
enum class PersistKind { kWordObservation };
struct PersistResultReceipt { esp_err_t result; uint32_t generation, operation_id; };
struct UiUpdate { RefreshSchedule refresh; bool changed; };
struct UiRuntime {
    UiState state_;
    int64_t home_activity_at_ms_ = 0, home_poll_next_ms_ = 0;
    UiUpdate DispatchButton(const ButtonEvent&, int64_t);
    bool word_boundary_pending_ = false;
    ButtonEvent word_boundary_event_;
    UiUpdate DispatchWordObservationPersistResult(const PersistResultReceipt&);
    UiUpdate FinishEvent(AppEventKind, RefreshSchedule refresh, bool changed) { return {refresh, changed}; }
};
RefreshSchedule StrongerSchedule(RefreshSchedule a, RefreshSchedule b) { return std::max(a, b); }
int64_t esp_timer_get_time() { return 100000; }
const char* esp_err_to_name(int) { return "test"; }
#define ESP_LOGW(...) Log(__VA_ARGS__)
bool AckPersistResult(PersistKind, uint32_t generation, uint32_t operation_id) {
    if (generation != 1 || worker_operation != operation_id) return false;
    worker_operation = 0;
    return true;
}
void BuildHomeSummary(UiState*) {}
void RetainTimeAppState(const decltype(UiState::time_app)&) {}
RefreshSchedule FinishScreenNavigation(UiState* state, UiScreen previous) {
    return state->screen == previous ? RefreshSchedule::kNone : RefreshSchedule::kCommit;
}
bool CanOpenNavigation(const UiState&) { return true; }
RefreshSchedule ApplyButtonEvent(const ButtonEvent& event, int64_t event_time_ms, UiState* state) {
@@NAV_INPUT@@
    return RefreshSchedule::kNone;
}
@@AFTER_SAVE@@
@@DISPATCH_BUTTON@@
@@DISPATCH_RESULT@@
}

void CheckWordNavigationAfterSave() {
    using namespace device_ui_internal;
    UiRuntime runtime;
    auto& state = runtime.state_;
    auto& word = state.word_app;
    int64_t now = 0;
    auto press = [&](ButtonId button, ButtonEventType type) {
        runtime.DispatchButton({button, ButtonEventType::kPress}, ++now);
        runtime.DispatchButton({button, type}, ++now);
        runtime.DispatchButton({button, ButtonEventType::kRelease}, ++now);
    };
    auto choose_note = [&] {
        press(ButtonId::kDownPower, ButtonEventType::kLongPress);
        press(ButtonId::kDownPower, ButtonEventType::kShortPress);
        press(ButtonId::kConfirm, ButtonEventType::kShortPress);
    };
    auto flush = [&](uint32_t id) {
        std::vector<DurableWordObservation> batch;
        PersistedWordSession cursor;
        Check(TakeWordObservationBatch(&word, id, ++now, &batch, &cursor), "save requested without waiting for timeout");
        worker_operation = id;
    };
    word = Initial();
    Accept(&word, now++, Action::kRevealed);
    Accept(&word, now++);
    Accept(&word, now++, Action::kRevealed);
    choose_note();
    Check(state.screen == UiScreen::kWord && !state.navigation.visible && word.session.batch_flush_requested,
          "three pending COM7 answers keep the Word page until durable");
    flush(3);
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 2});
    Check(state.screen == UiScreen::kWord && worker_operation == 3, "stale result cannot navigate or release the live batch");
    runtime.DispatchButton({ButtonId::kUp, ButtonEventType::kPress}, ++now);
    auto update = runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 3});
    Check(state.screen == UiScreen::kNote && update.refresh == RefreshSchedule::kCommit && transitions == 1 &&
          word.outbox.pending_count == 3, "one confirmation enters Note after all three observations are durable");
    Check(ReduceNavigationInput(&state.navigation, state.screen, {ButtonId::kUp, ButtonEventType::kShortPress},
          ++now, true) == NavigationAction::kConsumed, "key held across completion cannot activate the destination");
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 3});
    Check(transitions == 1, "duplicate receipt does not re-enter the destination");

    state = {};
    word = Initial();
    Accept(&word, now++);
    word.session.batch_flush_requested = true;
    flush(4);
    Accept(&word, now++);
    press(ButtonId::kConfirm, ButtonEventType::kLongPress);
    Check(runtime.word_boundary_pending_, "long confirm queues a pause while answers are buffered");
    choose_note();
    Check(!runtime.word_boundary_pending_, "opening navigation supersedes the earlier deferred pause");
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 4});
    Check(state.screen == UiScreen::kWord && word.session.buffered_observations.size() == 1,
          "durable prefix cannot navigate across a buffered tail");
    flush(5);
    runtime.DispatchWordObservationPersistResult({ESP_FAIL, 1, 5});
    Check(state.screen == UiScreen::kWord && !state.navigation.word_exit_pending &&
          word.session.buffered_observations.size() == 1, "failed tail stays available for retry on Word");
    word.session.batch_retry_after_ms = 0;
    flush(6);
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 6});
    Check(state.screen == UiScreen::kWord && transitions == 1, "retry cannot carry an abandoned exit into a later screen");

    Accept(&word, now++);
    choose_note();
    flush(7);
    press(ButtonId::kUp, ButtonEventType::kLongPress);
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 7});
    Check(state.navigation.visible && state.screen == UiScreen::kWord && transitions == 1,
          "reopening the menu supersedes the old target before its receipt");

    state = {};
    word = Initial();
    Accept(&word, now++);
    word.session.batch_flush_requested = true;
    flush(8);
    word.session.observation_effect_ready = true;
    word.session.commit_state = WordObservationCommitState::kPersisting;
    choose_note();
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 8});
    Check(state.screen == UiScreen::kWord && word.session.batch_flush_requested &&
          word.session.observation_effect_ready, "prefix ACK requests a flush across the Prepare-to-buffer gap");
    Accept(&word, now++);
    flush(9);
    runtime.DispatchWordObservationPersistResult({ESP_OK, 1, 9});
    Check(state.screen == UiScreen::kNote && transitions == 2 && word.outbox.pending_count == 2,
          "prepared tail becomes durable before the selected page opens");
}
