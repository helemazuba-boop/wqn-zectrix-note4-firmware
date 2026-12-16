#include "runtime/recovery_candidate_checkpoint.h"

#include "esp_timer.h"
#include "runtime/recovery_word_window.h"

namespace wqn::runtime {
namespace {

esp_err_t Check(const RecoveryJournalReplayBudget& budget)
{
    if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()<budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool SameWordContinuation(const BoundedWordSession& left,const BoundedWordSession& right)
{
    // Only these fields can change during native Word replay and the pause
    // overlay. Immutable fields originate from the same bound source.
    return left.position==right.position &&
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
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget& budget,RecoveryCandidateCheckpointProof& proof)
{
    if (!source.word || !source.checkpoint_word_source) return ESP_ERR_INVALID_STATE;
    const auto& retained=*source.checkpoint_word_source;
    const BoundedWordSession* replay_input=&retained;
    BoundedWordSessionOwner expanded,replayed;
    if (source.descriptor_binding.descriptor_bound) {
        if (!source.descriptor || !source.word_traversal.traversal_complete) return ESP_ERR_INVALID_STATE;
        const bool shuffle=retained.remote.mode==protocol::word_study_v1::Mode::kShuffle;
        if (shuffle && (!source.eligibility || !source.word_traversal.eligibility_bound))
            return ESP_ERR_INVALID_STATE;
        RecoveryDescriptorBindingProof binding;
        const auto error=BindRecoveryWordDescriptor(retained,*source.descriptor,budget,&expanded,&binding);
        if (error!=ESP_OK) return error;
        if (!binding.descriptor_bound || binding.window_first!=source.descriptor_binding.window_first ||
            binding.window_items!=source.descriptor_binding.window_items ||
            binding.segment_items!=source.descriptor_binding.segment_items) return ESP_ERR_INVALID_STATE;
        replay_input=expanded.get();
    }

    auto error=ReplayWord(source,*replay_input,budget,&replayed,&projection);
    if (error!=ESP_OK) return error;
    if (!SameWordContinuation(*replayed,*source.word)) return ESP_ERR_INVALID_STATE;
    const BoundedWordSession* expected=source.word.get();
    if (expanded) {
        RecoveryWordWindow window;
        if (!ResolveRecoveryWordWindow(source.descriptor_binding.window_first,retained.remote.items.size(),
                replayed->remote.items.size(),replayed->position,&window) ||
            !StoreRecoveryWordWindow(*replayed,window,expanded.get())) return ESP_ERR_INVALID_STATE;
        expected=expanded.get();
        proof.relocated=window.relocated;
    }
    error=MatchBoundedRetainedWordSessionBytes(bytes,size,*expected);
    if (error!=ESP_OK) return error;
    proof.position=expected->position;
    proof.next_sequence=expected->remote.next_sequence;
    return Check(budget);
}

esp_err_t ReviewNote(const RecoveryNativeState& source,const RecoveryJournalAckProjection& projection,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget& budget,RecoveryCandidateCheckpointProof& proof)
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
    if (error!=ESP_OK) return error;
    proof.position=replayed->position;
    proof.next_sequence=replayed->remote.next_sequence;
    return Check(budget);
}
} // namespace

esp_err_t ReviewRecoveryCandidateCheckpoint(const RecoveryNativeState& source,
    const RecoveryJournalAckProjection& projection,const uint8_t* bytes,size_t size,
    const RecoveryJournalReplayBudget& input,RecoveryCandidateCheckpointProof* output)
{
    const auto budget=input;
    if (!bytes || !size || !output) return ESP_ERR_INVALID_ARG;
    const auto error=Check(budget);
    if (error!=ESP_OK) return error;
    if (!source.journal.complete() || !source.replay.native_replay_complete ||
        !source.replay.all_groups_covered) return ESP_ERR_INVALID_STATE;
    RecoveryCandidateCheckpointProof staged;
    const auto status=source.domain==RecoveryJournalDomain::kWord ?
        ReviewWord(source,projection,bytes,size,budget,staged) :
        source.domain==RecoveryJournalDomain::kNote ?
            ReviewNote(source,projection,bytes,size,budget,staged) : ESP_ERR_INVALID_ARG;
    if (status==ESP_OK) *output=staged;
    return status;
}
esp_err_t ReviewReconstructedRecoveryCheckpoint(const RecoveryNativeState& source,
    const uint8_t* bytes,size_t size,const RecoveryJournalReplayBudget& budget,RecoveryCandidateCheckpointProof* output)
{
    if (!bytes || !size || !output) return ESP_ERR_INVALID_ARG;
    auto error=Check(budget);
    if (error!=ESP_OK) return error;
    if (!source.journal.complete() || !source.replay.native_replay_complete ||
        !source.replay.all_groups_covered) return ESP_ERR_INVALID_STATE;
    RecoveryCandidateCheckpointProof proof;
    if (source.domain==RecoveryJournalDomain::kWord) {
        if (!source.word || !source.checkpoint_word_source) return ESP_ERR_INVALID_STATE;
        const BoundedWordSession* expected=source.word.get();
        BoundedWordSessionOwner bounded;
        if (source.descriptor_binding.descriptor_bound) {
            if (!source.descriptor || !source.word_traversal.traversal_complete) return ESP_ERR_INVALID_STATE;
            RecoveryDescriptorBindingProof binding;
            error=BindRecoveryWordDescriptor(*source.checkpoint_word_source,*source.descriptor,budget,&bounded,&binding);
            if (error!=ESP_OK) return error;
            RecoveryWordWindow window;
            if (!bounded || !binding.descriptor_bound ||
                !ResolveRecoveryWordWindow(source.descriptor_binding.window_first,
                    source.checkpoint_word_source->remote.items.size(),expected->remote.items.size(),
                    expected->position,&window) || !StoreRecoveryWordWindow(*expected,window,bounded.get()))
                return ESP_ERR_INVALID_STATE;
            expected=bounded.get();
            proof.relocated=window.relocated;
        }
        error=MatchBoundedRetainedWordSessionBytes(bytes,size,*expected);
        proof.position=expected->position;
        proof.next_sequence=expected->remote.next_sequence;
    } else if (source.domain==RecoveryJournalDomain::kNote) {
        if (!source.note || !source.checkpoint_note_source) return ESP_ERR_INVALID_STATE;
        error=MatchBoundedRetainedNoteSessionBytes(bytes,size,*source.note);
        proof.position=source.note->position;
        proof.next_sequence=source.note->remote.next_sequence;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    if (error==ESP_OK && (error=Check(budget))==ESP_OK) *output=proof;
    return error;
}
} // namespace wqn::runtime
