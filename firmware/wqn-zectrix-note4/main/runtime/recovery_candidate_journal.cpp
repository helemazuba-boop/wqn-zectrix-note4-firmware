#include "runtime/recovery_candidate_journal.h"
#include "runtime/recovery_candidate_checkpoint.h"

#include <algorithm>
#include <bitset>
#include <cstring>
#include <string_view>

#include "device_protocol/receipt_values.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
using protocol::outbox::values::RequestId;
using protocol::outbox::values::Uuid;

struct PsramDeleter {
    void operator()(void* memory) const { heap_caps_free(memory); }
};

struct Reader {
    const RecoveryNativeState& original;
    const RecoveryCandidateBudget budget;
    const std::string_view session;
    const RecoveryCandidateReviewSlot slot;
    const bool expected_layout;
    const size_t record_bytes = original.journal.record_bytes();
    const size_t prefix_bytes = original.journal_source.selected.size;
    const size_t pending = original.journal.summary().pending;
    std::unique_ptr<uint16_t[],PsramDeleter> pending_order;
    RecoveryCandidateJournalReview result;
    std::bitset<kWordObservationOutboxCapacity> terminal_conflicts, moved_pending;
    RecoveryCandidateMetadata metadata;
    RecoveryCandidateCheckpointProof checkpoint_proof;
    std::unique_ptr<uint8_t[],PsramDeleter> payload;
    size_t payload_size = 0, payload_read = 0;
    RecoveryCandidateRole role = RecoveryCandidateRole::kManifest;
    uint16_t checkpoint_index = 0;
    mbedtls_sha256_context prefix_hash, request_hash;
    size_t prefix_read = 0, marker_bytes = 0, markers_expected = 0;
    RecoveryJournalRecord marker;
    bool journal_checked = false;
    bool finished = false;

    Reader(const RecoveryNativeState& source,const RecoveryCandidateBudget& limit,std::string_view sid,
            RecoveryCandidateReviewSlot scope,bool expected)
        : original(source),budget(limit),session(sid),slot(scope),expected_layout(expected)
    {
        mbedtls_sha256_init(&prefix_hash);
        mbedtls_sha256_init(&request_hash);
    }
    ~Reader() {
        mbedtls_sha256_free(&request_hash);
        mbedtls_sha256_free(&prefix_hash);
    }

    esp_err_t Check() const {
        if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
        return esp_timer_get_time() < budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
    }

    const RecoveryJournalRecord* Pending(size_t slot) const {
        return original.journal.record(RecoveryJournalGroup::kPending,slot);
    }

    size_t FindPending(const char* id) const {
        const auto domain = original.domain;
        const uint16_t* first = pending_order.get();
        const uint16_t* last = first+pending;
        const auto* found = std::lower_bound(first,last,id,[&](uint16_t entry,const char* key) {
            return std::strcmp(Pending(entry)->request_id(domain),key) < 0;
        });
        return found != last && std::strcmp(Pending(*found)->request_id(domain),id)==0 ? *found : pending;
    }

    esp_err_t IndexTerminalConflicts(RecoveryJournalGroup group,size_t count) {
        for (size_t i = 0; i < count; ++i) {
            if ((i&63)==0) {
                const auto error = Check();
                if (error != ESP_OK) return error;
            }
            const auto* terminal = original.journal.record(group,i);
            const size_t slot = FindPending(terminal->request_id(original.domain));
            if (slot < pending) terminal_conflicts.set(slot);
        }
        return Check();
    }

    esp_err_t Buffer(uint64_t bytes,size_t limit) {
        if (bytes>limit) return ESP_ERR_INVALID_SIZE;
        payload_size=static_cast<size_t>(bytes);
        payload_read=0;
        payload.reset(static_cast<uint8_t*>(heap_caps_malloc(payload_size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        return payload ? ESP_OK : ESP_ERR_NO_MEM;
    }

    esp_err_t Begin(const RecoveryCandidateFile& file) {
        role = file.role;
        checkpoint_index = file.checkpoint;
        if (role!=RecoveryCandidateRole::kManifest && result.metadata_error==ESP_OK && !metadata.MatchesFile(file))
            result.metadata_error=ESP_ERR_INVALID_CRC;
        switch (role) {
        case RecoveryCandidateRole::kManifest:
            result.metadata_error=expected_layout ?
                Buffer(file.bytes,RecoveryCandidateMetadata::kManifestBytes) : ESP_ERR_NOT_SUPPORTED;
            return Check();
        case RecoveryCandidateRole::kProof:
            if (result.metadata_error==ESP_OK)
                result.metadata_error=Buffer(file.bytes,RecoveryCandidateMetadata::ProofBytes(pending));
            return Check();
        case RecoveryCandidateRole::kCheckpoint:
            if (!journal_checked || file.checkpoint>=slot.count) {
                result.checkpoint_error=ESP_ERR_INVALID_STATE;
            } else if (file.checkpoint==slot.index && (original.checkpoint_word_source || original.checkpoint_note_source)) {
                result.checkpoint_file=file;
                const size_t maximum=original.domain==RecoveryJournalDomain::kWord ?
                    RetainedWordSessionMaxBytes() : RetainedNoteSessionMaxBytes();
                result.checkpoint_error=Buffer(file.bytes,maximum);
            }
            return Check();
        case RecoveryCandidateRole::kSources:
            return ESP_ERR_NOT_SUPPORTED;
        case RecoveryCandidateRole::kJournal:
            result.journal_file=file;
            break;
        }
        if (file.bytes <= prefix_bytes || file.bytes % record_bytes != 0 ||
            file.bytes/record_bytes > kRecoveryJournalMaxRecords) return ESP_ERR_INVALID_SIZE;
        markers_expected = (file.bytes-prefix_bytes)/record_bytes;
        if (markers_expected > pending) return ESP_ERR_INVALID_SIZE;
        pending_order.reset(static_cast<uint16_t*>(heap_caps_malloc(pending*sizeof(uint16_t),
            MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        result.proposed.reset(static_cast<const RecoveryJournalRecord**>(heap_caps_malloc(
            markers_expected*sizeof(RecoveryJournalRecord*),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if (!pending_order || !result.proposed) return ESP_ERR_NO_MEM;
        const auto domain = original.domain;
        for (size_t i = 0; i < pending; ++i) {
            if ((i&63)==0) {
                const auto error = Check();
                if (error != ESP_OK) return error;
            }
            if (!RequestId(Pending(i)->request_id(domain))) return ESP_ERR_INVALID_RESPONSE;
            pending_order[i] = static_cast<uint16_t>(i);
        }
        std::sort(pending_order.get(),pending_order.get()+pending,[&](uint16_t a,uint16_t b) {
            return std::strcmp(Pending(a)->request_id(domain),Pending(b)->request_id(domain)) < 0;
        });
        const auto& summary = original.journal.summary();
        auto error = IndexTerminalConflicts(RecoveryJournalGroup::kAcknowledged,summary.acknowledged);
        if (error != ESP_OK) return error;
        error = IndexTerminalConflicts(RecoveryJournalGroup::kSuspended,summary.suspended);
        if (error != ESP_OK) return error;
        if (mbedtls_sha256_starts(&prefix_hash,0) != 0) return ESP_FAIL;
        if (result.metadata_error==ESP_OK && mbedtls_sha256_starts(&request_hash,0)!=0)
            result.metadata_error=ESP_FAIL;
        return Check();
    }

    esp_err_t Marker() {
        const auto domain = original.domain;
        const auto error = ValidateRecoveryCandidateAck(domain,marker);
        if (error != ESP_OK) return error;
        const char* id = marker.request_id(domain);
        if (!RequestId(id) || result.total_acknowledgements >= markers_expected) return ESP_ERR_INVALID_RESPONSE;
        const size_t slot = FindPending(id);
        if (slot == pending) return ESP_ERR_NOT_FOUND;
        if (terminal_conflicts.test(slot)) return ESP_ERR_INVALID_STATE;
        if (moved_pending.test(slot)) return ESP_ERR_INVALID_RESPONSE;
        const auto* row = Pending(slot);
        const bool selected=session==row->session_id(domain);
        if (selected ? original.session_mode!=row->mode() : this->slot.count==1) return ESP_ERR_INVALID_STATE;
        moved_pending.set(slot);
        result.proposed[result.total_acknowledgements++] = row;
        if (selected) ++result.acknowledgements;
        constexpr uint8_t separator='\n';
        if (selected && result.metadata_error==ESP_OK &&
            (mbedtls_sha256_update(&request_hash,reinterpret_cast<const uint8_t*>(id),std::strlen(id))!=0 ||
             mbedtls_sha256_update(&request_hash,&separator,1)!=0))
            result.metadata_error=ESP_FAIL;
        return Check();
    }

    esp_err_t Feed(const uint8_t* bytes,size_t size) {
        if (payload) {
            if (size>payload_size-payload_read) return ESP_ERR_INVALID_SIZE;
            std::memcpy(payload.get()+payload_read,bytes,size);
            payload_read+=size;
            return Check();
        }
        if (role != RecoveryCandidateRole::kJournal) return ESP_OK;
        const size_t prefix = std::min(size,prefix_bytes-prefix_read);
        if (prefix && mbedtls_sha256_update(&prefix_hash,bytes,prefix) != 0) return ESP_FAIL;
        bytes += prefix;
        size -= prefix;
        prefix_read += prefix;
        while (size != 0) {
            const size_t take = std::min(size,record_bytes-marker_bytes);
            std::memcpy(marker.raw.data()+marker_bytes,bytes,take);
            bytes += take;
            size -= take;
            marker_bytes += take;
            if (marker_bytes == record_bytes) {
                const auto error = Marker();
                if (error != ESP_OK) return error;
                marker_bytes = 0;
            }
        }
        return ESP_OK;
    }

    esp_err_t End() {
        if (role!=RecoveryCandidateRole::kJournal) {
            if (payload) {
                if (payload_read!=payload_size) return ESP_ERR_INVALID_SIZE;
                const std::string_view text(reinterpret_cast<const char*>(payload.get()),payload_size);
                if (role==RecoveryCandidateRole::kManifest) {
                    result.metadata_error=metadata.ReadManifest(text,original.domain,slot);
                } else if (role==RecoveryCandidateRole::kProof) {
                    result.metadata_error=metadata.ReadProof(text,original,session,budget);
                } else {
                    const RecoveryJournalAckProjection projection{result.proposed.get(),
                        result.total_acknowledgements,moved_pending};
                    const RecoveryJournalReplayBudget replay_budget{budget.deadline_us,budget.cancelled,budget.context};
                    result.checkpoint_error=ReviewRecoveryCandidateCheckpoint(original,projection,
                        payload.get(),payload_size,replay_budget,&checkpoint_proof);
                }
                payload.reset();
            }
            if (role==RecoveryCandidateRole::kCheckpoint && checkpoint_index==slot.index && result.metadata_error==ESP_OK &&
                (result.checkpoint_error!=ESP_OK || !metadata.MatchesCheckpoint(original,checkpoint_proof)))
                result.metadata_error=ESP_ERR_INVALID_RESPONSE;
            return Check();
        }
        if (prefix_read != prefix_bytes || marker_bytes != 0 || result.total_acknowledgements != markers_expected ||
            result.acknowledgements==0)
            return ESP_ERR_INVALID_SIZE;
        std::array<uint8_t,32> digest;
        if (mbedtls_sha256_finish(&prefix_hash,digest.data()) != 0) return ESP_FAIL;
        if (digest != original.journal_source.selected.sha256) return ESP_ERR_INVALID_CRC;
        if (result.metadata_error==ESP_OK) {
            if (mbedtls_sha256_finish(&request_hash,digest.data())!=0) result.metadata_error=ESP_FAIL;
            else if (!metadata.MatchesJournal(digest,result.acknowledgements,result.total_acknowledgements))
                result.metadata_error=ESP_ERR_INVALID_RESPONSE;
        }
        journal_checked = true;
        return Check();
    }

    RecoveryCandidateSink Sink() {
        return {
            [](const RecoveryCandidateFile& f,void* ctx) { return static_cast<Reader*>(ctx)->Begin(f); },
            [](const uint8_t* p,size_t n,void* ctx) { return static_cast<Reader*>(ctx)->Feed(p,n); },
            [](void* ctx) { return static_cast<Reader*>(ctx)->End(); },
            [](void* ctx) {
                auto* reader = static_cast<Reader*>(ctx);
                reader->finished = reader->journal_checked;
                return reader->finished ? ESP_OK : ESP_ERR_INVALID_STATE;
            },
            [](void* ctx) { static_cast<Reader*>(ctx)->finished = false; },
            this
        };
    }
};
} // namespace

void RecoveryCandidateAckDeleter::operator()(const RecoveryJournalRecord** records) const { heap_caps_free(records); }

bool RecoveryCandidateJournalReview::Contains(const char* request_id,RecoveryJournalDomain domain) const
{
    if (!proposed || acknowledgements == 0) return false;
    auto* const first = proposed.get();
    auto* const last = first+acknowledgements;
    const auto* found = std::lower_bound(first,last,request_id,[domain](const auto* row,const char* id) {
        return std::strcmp(row->request_id(domain),id)<0;
    });
    return found != last && std::strcmp((*found)->request_id(domain),request_id)==0;
}

esp_err_t ReviewRecoveryCandidateJournalOnOwner(const RecoveryCandidateStage& stage,
    const RecoveryNativeState& original,const RecoveryNativeStateProof& proof,const RecoveryCandidateBudget& budget,
    RecoveryCandidateJournalReview* output,RecoveryCandidateReviewSlot slot)
{
    if (stage.transfer.reconstructed) return ESP_ERR_NOT_SUPPORTED;
    if (!output || !slot.Valid()) return ESP_ERR_INVALID_ARG;
    if (!services::IsStorageServiceTask() || proof.error!=ESP_OK || !proof.native_state_complete ||
        !proof.contexts_rechecked || !proof.content_source_complete || !original.journal.complete() ||
        original.journal.domain()!=original.domain || !original.journal_source.source_bytes_decoded ||
        !original.journal_source.selected.bytes_read || original.journal_source.selected.read_error!=ESP_OK ||
        original.journal_source.selected.decode_error!=ESP_OK || !original.material_policy.observation_policy_complete)
        return ESP_ERR_INVALID_STATE;
    const bool word = original.domain == RecoveryJournalDomain::kWord;
    const auto domain = word ? RecoveryCandidateDomain::kWord : RecoveryCandidateDomain::kNote;
    if (stage.candidate.domain!=domain || (word ? !original.word : !original.note) ||
        original.journal_source.selected.size != original.journal.summary().records*original.journal.record_bytes())
        return ESP_ERR_INVALID_STATE;
    const auto session = word ? storage_codec::View(original.word->remote.session_id) :
        storage_codec::View(original.note->remote.session_id);
    if (!Uuid(session)) return ESP_ERR_INVALID_STATE;
    const bool expected_layout=stage.transfer.files==slot.count+3;
    if (slot.count>1 && (!word || !expected_layout)) return ESP_ERR_INVALID_STATE;
    Reader reader(original,budget,session,slot,expected_layout);
    const auto sink = reader.Sink();
    const auto error = RecheckRecoveryCandidateStageOnOwner(stage,reader.budget,&sink);
    if (error!=ESP_OK) return error;
    if (!reader.finished) return ESP_ERR_INVALID_STATE;
    // Replay consumed the ACKs in wire order. Only the subsequent receipt
    // membership lookup uses sorted references.
    auto* const first=reader.result.proposed.get();
    auto* const last=std::remove_if(first,first+reader.result.total_acknowledgements,[&](const auto* row) {
        return session!=row->session_id(original.domain);
    });
    if (size_t(last-first)!=reader.result.acknowledgements) return ESP_ERR_INVALID_STATE;
    std::sort(first,last,[&](const auto* a,const auto* b) {
        return std::strcmp(a->request_id(original.domain),b->request_id(original.domain))<0;
    });
    const auto stop=reader.Check();
    if (stop!=ESP_OK) return stop;
    *output = std::move(reader.result);
    return ESP_OK;
}
} // namespace wqn::runtime
