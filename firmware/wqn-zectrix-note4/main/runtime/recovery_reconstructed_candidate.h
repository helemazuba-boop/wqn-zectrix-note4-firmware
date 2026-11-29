#pragma once

#include <memory>
#include "runtime/recovery_candidate.h"
#include "runtime/recovery_journal.h"
#include "runtime/recovery_reconstructed_sources.h"

namespace wqn::runtime {

// Consumes an isolated WQC2 spool through the ordinary framed reader. Seal
// rechecks the physical files after the caller has verified the whole spool.
class RecoveryReconstructedCandidateReader {
public:
    RecoveryReconstructedCandidateReader(RecoveryCandidateDomain domain,const RecoveryCandidateBudget& budget,
        uint16_t checkpoint=UINT16_MAX)
        : domain_(static_cast<RecoveryJournalDomain>(domain)),budget_(budget),checkpoint_(checkpoint) {}
    RecoveryCandidateSink Sink();
    uint16_t observations() const { return count_; }
    const auto& pins() const { return pins_; }
    void SwapJournal(RecoveryJournal& journal) { journal_.Swap(journal); }
    const RecoveryCandidateFile& journal_file() const { return journal_file_; }
    const RecoveryCandidateFile& checkpoint_file() const { return checkpoint_file_; }
    const uint8_t* checkpoint_bytes() const { return checkpoint_wire_.get(); }

private:
    struct Free {
        void operator()(uint8_t*) const;
    };
    esp_err_t Begin(const RecoveryCandidateFile&);
    esp_err_t Data(const uint8_t*,size_t);
    esp_err_t End();
    esp_err_t Seal();
    esp_err_t FeedRecord();

    RecoveryJournalDomain domain_;
    RecoveryCandidateBudget budget_;
    RecoveryCandidateRole role_=RecoveryCandidateRole::kManifest;
    size_t bytes_=0,used_=0;
    uint16_t count_=0,observations_read_=0;
    const uint16_t checkpoint_;
    bool selected_checkpoint_=false;
    RecoveryCandidateFile journal_file_,checkpoint_file_;
    std::unique_ptr<uint8_t[],Free> checkpoint_wire_;
    uint8_t previous_kind_=0;
    bool acks_started_=false,complete_journal_=false;
    std::array<char,65> previous_request_{};
    std::array<RecoveryReconstructedSourcePin,kRecoveryReconstructedSourceCount> pins_{};
    std::unique_ptr<uint8_t[],Free> source_wire_;
    RecoveryJournalRecord frame_;
    RecoveryJournal journal_;
};

} // namespace wqn::runtime
