#include "runtime/recovery_reconstructed_candidate.h"

#include <algorithm>
#include <cstring>
#include "esp_heap_caps.h"
#include "runtime/recovery_session_source.h"
#include "note_store.h"
#include "word_study_store.h"

namespace wqn::runtime {
namespace {
uint32_t U32(const uint8_t* bytes)
{
    return uint32_t(bytes[0]) | uint32_t(bytes[1])<<8 | uint32_t(bytes[2])<<16 | uint32_t(bytes[3])<<24;
}
}

esp_err_t DecodeRecoveryReconstructedSourceHeader(const uint8_t* raw,size_t bytes,RecoveryJournalDomain domain,
    RecoveryReconstructedSourcePins* pins,uint16_t* observations)
{
    if (!raw || !pins || !observations || bytes<kRecoveryReconstructedSourceHeaderBytes)
        return ESP_ERR_INVALID_ARG;
    if (std::memcmp(raw,"WQDS1",5)!=0 || raw[5]!=static_cast<uint8_t>(domain))
        return ESP_ERR_INVALID_RESPONSE;
    const auto count=uint16_t(raw[6]|uint16_t(raw[7])<<8);
    if (!count || count>kRecoveryJournalMaxRecords ||
        bytes!=kRecoveryReconstructedSourceHeaderBytes+count*kRecoveryReconstructedLocationBytes)
        return ESP_ERR_INVALID_SIZE;
    raw+=8;
    for (auto& pin:*pins) {
        pin.bytes=U32(raw);
        std::copy_n(raw+4,pin.sha256.size(),pin.sha256.begin());
        raw+=36;
        const bool absent=pin.bytes==UINT32_MAX;
        const bool hashed=std::any_of(pin.sha256.begin(),pin.sha256.end(),[](uint8_t b){return b!=0;});
        if (absent==hashed || (!absent && pin.bytes>kRecoveryCandidateMaxFileBytes))
            return ESP_ERR_INVALID_RESPONSE;
    }
    *observations=count;
    return ESP_OK;
}

void RecoveryReconstructedCandidateReader::Free::operator()(uint8_t* p) const
{
    heap_caps_free(p);
}

RecoveryCandidateSink RecoveryReconstructedCandidateReader::Sink()
{
    using Reader=RecoveryReconstructedCandidateReader;
    return {
        [](const RecoveryCandidateFile& file,void* ctx) { return static_cast<Reader*>(ctx)->Begin(file); },
        [](const uint8_t* bytes,size_t size,void* ctx) { return static_cast<Reader*>(ctx)->Data(bytes,size); },
        [](void* ctx) { return static_cast<Reader*>(ctx)->End(); },
        [](void* ctx) { return static_cast<Reader*>(ctx)->Seal(); },
        [](void*) {}, this,
    };
}

esp_err_t RecoveryReconstructedCandidateReader::Begin(const RecoveryCandidateFile& file)
{
    role_=file.role;
    used_=0;
    bytes_=file.bytes;
    selected_checkpoint_=role_==RecoveryCandidateRole::kCheckpoint && file.checkpoint==checkpoint_;
    if (selected_checkpoint_) {
        const size_t maximum=domain_==RecoveryJournalDomain::kWord ?
            RetainedWordSessionMaxBytes():RetainedNoteSessionMaxBytes();
        if (!bytes_ || bytes_>maximum) return ESP_ERR_INVALID_SIZE;
        checkpoint_file_=file;
        checkpoint_wire_.reset(static_cast<uint8_t*>(heap_caps_malloc(bytes_,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        return checkpoint_wire_?ESP_OK:ESP_ERR_NO_MEM;
    }
    if (role_==RecoveryCandidateRole::kSources) {
        if (bytes_<kRecoveryReconstructedSourceHeaderBytes+kRecoveryReconstructedLocationBytes ||
            bytes_>kRecoveryReconstructedSourcesMaxBytes) return ESP_ERR_INVALID_SIZE;
        source_wire_.reset(static_cast<uint8_t*>(heap_caps_malloc(bytes_,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if (!source_wire_) return ESP_ERR_NO_MEM;
    } else if (role_==RecoveryCandidateRole::kJournal) {
        if (!count_) return ESP_ERR_INVALID_STATE;
        journal_file_=file;
        const size_t stride=domain_==RecoveryJournalDomain::kWord?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
        if (bytes_%stride || bytes_/stride<count_ || bytes_/stride>kRecoveryJournalMaxRecords)
            return ESP_ERR_INVALID_SIZE;
        return journal_.Begin(domain_,bytes_/stride);
    }
    return ESP_OK;
}

esp_err_t RecoveryReconstructedCandidateReader::FeedRecord()
{
    const auto kind=frame_.kind();
    // The native reducer tolerates orphan markers and byte-identical
    // duplicates. Reconstructed candidates require a full observation for
    // each unique marker, with suspensions adjacent and ACKs in a suffix.
    switch (kind) {
    case 1:
        if (acks_started_ || observations_read_>=count_) return ESP_ERR_INVALID_RESPONSE;
        ++observations_read_;
        std::memcpy(previous_request_.data(),frame_.request_id(domain_),previous_request_.size());
        break;
    case 2:
        if (ValidateRecoveryCandidateAck(domain_,frame_)!=ESP_OK) return ESP_ERR_INVALID_RESPONSE;
        acks_started_=true;
        break;
    case 3:
        if (previous_kind_!=1 || std::memcmp(previous_request_.data(),frame_.request_id(domain_),previous_request_.size())!=0)
            return ESP_ERR_INVALID_RESPONSE;
        break;
    default: return ESP_ERR_INVALID_RESPONSE;
    }
    previous_kind_=kind;
    return journal_.Feed(frame_.raw.data(),journal_.record_bytes());
}

esp_err_t RecoveryReconstructedCandidateReader::Data(const uint8_t* bytes,size_t count)
{
    if (selected_checkpoint_) {
        if (count>bytes_-used_) return ESP_ERR_INVALID_SIZE;
        std::memcpy(checkpoint_wire_.get()+used_,bytes,count);
        used_+=count;
    } else if (role_==RecoveryCandidateRole::kSources) {
        if (count>bytes_-used_) return ESP_ERR_INVALID_SIZE;
        std::memcpy(source_wire_.get()+used_,bytes,count);
        used_+=count;
    } else if (role_==RecoveryCandidateRole::kJournal) {
        while (count) {
            const size_t take=std::min(count,journal_.record_bytes()-used_);
            std::memcpy(frame_.raw.data()+used_,bytes,take);
            used_+=take;
            bytes+=take;
            count-=take;
            if (used_==journal_.record_bytes()) {
                const auto error=FeedRecord();
                if (error!=ESP_OK) return error;
                used_=0;
            }
        }
    }
    return ESP_OK;
}

esp_err_t RecoveryReconstructedCandidateReader::End()
{
    if (selected_checkpoint_) return used_==bytes_?ESP_OK:ESP_ERR_INVALID_SIZE;
    if (role_==RecoveryCandidateRole::kSources) {
        if (used_!=bytes_) return ESP_ERR_INVALID_SIZE;
        const auto error=DecodeRecoveryReconstructedSourceHeader(source_wire_.get(),bytes_,domain_,&pins_,&count_);
        if (error!=ESP_OK) return error;
    } else if (role_==RecoveryCandidateRole::kJournal) {
        if (used_ || count_!=observations_read_) return ESP_ERR_INVALID_SIZE;
        const auto error=journal_.Finish();
        if (error!=ESP_OK) return error;
        const auto& totals=journal_.summary();
        if (journal_.source_observation_count()!=count_ ||
            totals.acknowledgements!=totals.acknowledged || totals.suspensions!=totals.suspended ||
            totals.pending+totals.acknowledged+totals.suspended!=count_) return ESP_ERR_INVALID_RESPONSE;
        complete_journal_=true;
    }
    return ESP_OK;
}

esp_err_t RecoveryReconstructedCandidateReader::Seal()
{
    if (!complete_journal_ || (checkpoint_!=UINT16_MAX && !checkpoint_wire_))
        return ESP_ERR_INVALID_STATE;
    return VerifyRecoveryReconstructedSourcesOnOwner(journal_,pins_,
        source_wire_.get()+kRecoveryReconstructedSourceHeaderBytes,count_,
        {budget_.deadline_us,budget_.cancelled,budget_.context});
}

} // namespace wqn::runtime
