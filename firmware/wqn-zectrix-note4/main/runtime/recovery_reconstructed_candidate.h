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
    RecoveryReconstructedCandidateReader(RecoveryCandidateDomain domain,const RecoveryCandidateBudget& budget)
        : domain_(static_cast<RecoveryJournalDomain>(domain)),budget_(budget) {}
    RecoveryCandidateSink Sink();
    uint16_t observations() const { return count_; }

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
    uint8_t previous_kind_=0;
    bool acks_started_=false,complete_journal_=false;
    std::array<char,65> previous_request_{};
    std::array<RecoveryReconstructedSourcePin,kRecoveryReconstructedSourceCount> pins_{};
    std::unique_ptr<uint8_t[],Free> source_wire_;
    RecoveryJournalRecord frame_;
    RecoveryJournal journal_;
};

} // namespace wqn::runtime
