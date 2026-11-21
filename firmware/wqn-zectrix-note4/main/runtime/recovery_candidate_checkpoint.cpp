#include "runtime/recovery_candidate_checkpoint.h"

#include "esp_timer.h"

namespace wqn::runtime {
namespace {

esp_err_t Check(const RecoveryJournalReplayBudget& budget)
{
    if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()<budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool SameWordContinuation(const BoundedWordSession& left,const BoundedWordSession& right,
    uint32_t left_window_start=0)
{
    // Only these fields can change during native Word replay and the pause
    // overlay. Immutable fields originate from the same bound source.
    return uint64_t(left_window_start)+left.position==right.position &&
        left.phase==right.phase && left.remote.next_sequence==right.remote.next_sequence &&
        left.active==right.active && left.paused==right.paused;
}

esp_err_t ReplayWord(const RecoveryNativeState& source,const BoundedWordSession& session,
    const RecoveryJournalReplayBudget& budget,BoundedWordSessionOwner* output,
    const RecoveryJournalAckProjection* projection)
{
    RecoveryJournalReplayProof replay;
    const auto error=ReplayRecoveryWordJournal(source.journal,session,budget,output,&replay,projection);
    if (error!=ESP_OK) return error;
    if (!replay.native_replay_complete || !replay.all_groups_covered) return ESP_ERR_INVALID_STATE;
    if (source.word_context.overlay_present) (*output)->paused=source.word_context.paused;
    return Check(budget);
}

esp_err_t ReviewWord(const RecoveryNativeState& source,const RecoveryJournalAckProjection& projection,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget& budget)
{
    if (!source.word || !source.checkpoint_word_source) return ESP_ERR_INVALID_STATE;
    const auto& retained=*source.checkpoint_word_source;
    const BoundedWordSession* expected=source.word.get();
    BoundedWordSessionOwner window_expected;
    if (source.descriptor_binding.descriptor_bound) {
        if (!source.descriptor || !source.word_traversal.traversal_complete) return ESP_ERR_INVALID_STATE;
        const auto error=ReplayWord(source,retained,budget,&window_expected,nullptr);
        if (error!=ESP_OK) return error;
        expected=window_expected.get();
    }
    auto error=MatchBoundedRetainedWordSessionBytes(bytes,size,*expected);
    if (error!=ESP_OK) return error;

    BoundedWordSessionOwner window_candidate;
    error=ReplayWord(source,retained,budget,&window_candidate,&projection);
    if (error!=ESP_OK) return error;
    error=MatchBoundedRetainedWordSessionBytes(bytes,size,*window_candidate);
    if (error!=ESP_OK) return error;
    if (!source.descriptor_binding.descriptor_bound) return Check(budget);
    if (!SameWordContinuation(*window_candidate,*source.word,source.descriptor_binding.window_first))
        return ESP_ERR_INVALID_STATE;
    window_expected.reset();
    window_candidate.reset();

    // A valid window does not by itself prove full segment replay invariant.
    BoundedWordSessionOwner expanded, replayed;
    RecoveryDescriptorBindingProof binding;
    error=BindRecoveryWordDescriptor(retained,*source.descriptor,budget,&expanded,&binding);
    if (error!=ESP_OK) return error;
    if (!binding.descriptor_bound || binding.window_first!=source.descriptor_binding.window_first ||
        binding.segment_items!=source.descriptor_binding.segment_items) return ESP_ERR_INVALID_STATE;
    error=ReplayWord(source,*expanded,budget,&replayed,&projection);
    if (error!=ESP_OK) return error;
    return SameWordContinuation(*replayed,*source.word) ? Check(budget) : ESP_ERR_INVALID_STATE;
}

esp_err_t ReviewNote(const RecoveryNativeState& source,const RecoveryJournalAckProjection& projection,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget& budget)
{
    if (!source.note || !source.checkpoint_note_source) return ESP_ERR_INVALID_STATE;
    auto error=MatchBoundedRetainedNoteSessionBytes(bytes,size,*source.note);
    if (error!=ESP_OK) return error;
    BoundedNoteSessionOwner replayed;
    RecoveryJournalReplayProof replay;
    error=ReplayRecoveryNoteJournal(source.journal,*source.checkpoint_note_source,budget,&replayed,&replay,&projection);
    if (error!=ESP_OK) return error;
    if (!replay.native_replay_complete || !replay.all_groups_covered) return ESP_ERR_INVALID_STATE;
    error=MatchBoundedRetainedNoteSessionBytes(bytes,size,*replayed);
    return error==ESP_OK ? Check(budget) : error;
}
} // namespace

esp_err_t ReviewRecoveryCandidateCheckpoint(const RecoveryNativeState& source,
    const RecoveryJournalAckProjection& projection,const uint8_t* bytes,size_t size,
    const RecoveryJournalReplayBudget& input)
{
    const auto budget=input;
    if (!bytes || !size) return ESP_ERR_INVALID_ARG;
    const auto error=Check(budget);
    if (error!=ESP_OK) return error;
    if (!source.journal.complete() || !source.replay.native_replay_complete ||
        !source.replay.all_groups_covered) return ESP_ERR_INVALID_STATE;
    switch (source.domain) {
    case RecoveryJournalDomain::kWord: return ReviewWord(source,projection,bytes,size,budget);
    case RecoveryJournalDomain::kNote: return ReviewNote(source,projection,bytes,size,budget);
    }
    return ESP_ERR_INVALID_ARG;
}
} // namespace wqn::runtime
