#include "runtime/recovery_native_state.h"
#include "runtime/recovery_reconstructed_candidate.h"
#include "runtime/recovery_candidate_checkpoint.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "runtime/pack_stream_path_lease.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_reading=ATOMIC_FLAG_INIT;
struct Release { ~Release(){g_reading.clear(std::memory_order_release);} };
esp_err_t Check(const RecoverySessionSourceBudget& budget) {
    if(budget.cancelled && budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
esp_err_t Fingerprint(const RecoveryNativeState& state,const StorageRecoveryDomainContext& c,
    const RecoveryWordContext& w,
    std::array<uint8_t,32>* result) {
    mbedtls_sha256_context hash;mbedtls_sha256_init(&hash);
    int error=mbedtls_sha256_starts(&hash,0);
    const auto bytes=[&](const void* p,size_t n){
        if(error==0)error=mbedtls_sha256_update(&hash,static_cast<const uint8_t*>(p),n);
    };
    const auto number=[&](uint64_t value){
        uint8_t raw[8];for(unsigned i=0;i<8;++i)raw[i]=value>>(8*i);bytes(raw,sizeof(raw));
    };
    const auto source=[&](const RecoverySessionSourceObservation& s){
        number(s.checked);number(s.absent);number(s.bytes_read);number(s.size);
        bytes(s.basename.data(),s.basename.size());
        bytes(s.sha256.data(),s.sha256.size());number(s.read_error);number(s.decode_error);
    };
    constexpr char tag[]="WQN-R08-NATIVE-STATE-4";bytes(tag,sizeof(tag)-1);
    number(static_cast<uint8_t>(state.domain));number(state.session_mode);
    number(state.session_source.backup);source(state.session_source.primary);source(state.session_source.selected);
    number(static_cast<uint8_t>(state.journal_source.role));
    source(state.journal_source.primary);source(state.journal_source.interrupted);
    source(state.journal_source.selected);
    if(state.damaged_selection){
        constexpr char tag[]="WQN-R08-DAMAGED-1";
        bytes(tag,sizeof(tag)-1);
        bytes(state.damaged_fingerprint.data(),state.damaged_fingerprint.size());
    }
    if(state.reconstructed_journal.bytes){
        constexpr char reconstructed_tag[]="WQN-R08-RECONSTRUCTED-1";
        bytes(reconstructed_tag,sizeof(reconstructed_tag)-1);
        bytes(state.reconstructed_wire_sha256.data(),state.reconstructed_wire_sha256.size());
        number(state.reconstructed_checkpoint.checkpoint);
    }
    number(c.read_complete);number(c.namespace_found);number(c.word_scope_requested);
    number(c.default_deck_found);bytes(c.default_deck.data(),c.default_deck.size());
    number(c.scope_generation_found);number(c.scope_generation);
    number(c.pending_marker_found);number(c.pending_marker_bytes);
    number(c.pairing_binding_found);bytes(c.pairing_binding.data(),c.pairing_binding.size());
    if(state.domain==RecoveryJournalDomain::kWord){
        number(static_cast<uint8_t>(state.word_binding.mode));number(state.word_binding.scope_generation);
        bytes(state.word_binding.session_id.data(),state.word_binding.session_id.size());
        bytes(w.fingerprint.data(),w.fingerprint.size());
    }
    if(state.content_binding.content_complete){
        constexpr char content_tag[]="WQN-R08-CONTENT-1";bytes(content_tag,sizeof(content_tag)-1);
        const auto& content=state.content_binding;
        number(content.pack_count);number(content.candidates);number(content.source_observations);
        number(content.matching);number(content.other_sessions);
        for(size_t i=0;i<content.pack_count;++i){
            const auto& pack=content.packs[i];const auto& request=pack.requested_content;
            number(static_cast<uint8_t>(request.domain));bytes(request.scope_id.data(),request.scope_id.size());
            number(request.content_revision);number(pack.session_pack_revision);bytes(request.sha256.data(),request.sha256.size());
            bytes(pack.source.selected_basename.data(),pack.source.selected_basename.size());
            number(pack.source.bytes);bytes(pack.source.sha256.data(),pack.source.sha256.size());number(pack.entry_count);
            number(pack.source.prefix_candidates);number(pack.source.full_sha_matches);
        }
    }
    if(state.descriptor_binding.descriptor_bound){
        constexpr char descriptor_tag[]="WQN-R08-LOCAL-DESCRIPTOR-1";bytes(descriptor_tag,sizeof(descriptor_tag)-1);
        number(state.descriptor_source.backup);source(state.descriptor_source.primary);source(state.descriptor_source.selected);
        const auto& d=state.descriptor_binding;
        number(d.window_first);number(d.window_items);number(d.segment_items);number(d.segment_position);
        number(d.start_index);number(d.total_count);
    }
    if(state.word_traversal.traversal_complete){
        constexpr char traversal_tag[]="WQN-R08-WORD-TRAVERSAL-1";bytes(traversal_tag,sizeof(traversal_tag)-1);
        const auto& t=state.word_traversal;number(t.eligibility_bound);number(t.universe_items);number(t.eligibility_items);
        number(t.selected_items);number(t.eligible_selected);number(t.segment_start);number(t.segment_items);
        bytes(t.item_set_sha256.data(),t.item_set_sha256.size());number(t.pack_count);
        if(t.eligibility_bound){
            number(state.eligibility_source.backup);source(state.eligibility_source.primary);source(state.eligibility_source.selected);
        }
        for(size_t i=0;i<t.pack_count;++i){
            const auto& pack=t.packs[i];const auto& pin=pack.requested_content;
            bytes(pin.scope_id.data(),pin.scope_id.size());number(pin.content_revision);number(pack.session_pack_revision);
            bytes(pin.sha256.data(),pin.sha256.size());bytes(pack.source.selected_basename.data(),pack.source.selected_basename.size());
            number(pack.source.bytes);bytes(pack.source.sha256.data(),pack.source.sha256.size());number(pack.entry_count);
            number(pack.source.prefix_candidates);number(pack.source.full_sha_matches);
        }
    }
    if(error==0)error=mbedtls_sha256_finish(&hash,result->data());
    mbedtls_sha256_free(&hash);return error==0?ESP_OK:ESP_FAIL;
}
esp_err_t Context(bool word,StorageRecoveryDomainContext* context) {
    const auto error=InspectStorageRecoveryDomainContextOnOwner(word,context);
    if(error!=ESP_OK)return error;
    if(!context->read_complete || !context->namespace_found || !context->pairing_binding_found ||
        (word && (!context->scope_generation_found || context->scope_generation>UINT32_MAX ||
            context->pending_marker_found)))return ESP_ERR_INVALID_STATE;
    return ESP_OK;
}
struct RecheckFile {
    int fd=-1;
    ~RecheckFile(){if(fd>=0)close(fd);}
    bool Close(){const int old=fd;fd=-1;return close(old)==0;}
};
struct RecheckHash {
    mbedtls_sha256_context value;
    RecheckHash(){mbedtls_sha256_init(&value);}
    ~RecheckHash(){mbedtls_sha256_free(&value);}
};
bool SameFile(const struct stat& a,const struct stat& b){
    return S_ISREG(a.st_mode)&&S_ISREG(b.st_mode)&&a.st_size==b.st_size&&a.st_mtime==b.st_mtime;
}
esp_err_t RecheckOriginal(const RecoverySessionSourceObservation& prior,
    const RecoverySessionSourceBudget& budget)
{
    const size_t length=strnlen(prior.basename.data(),prior.basename.size());
    if(!prior.checked||length==0||length==prior.basename.size())return ESP_ERR_INVALID_STATE;
    for(size_t i=0;i<length;++i){
        const char c=prior.basename[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||(c=='.'&&i!=0)))
            return ESP_ERR_INVALID_STATE;
    }
    auto error=Check(budget);if(error!=ESP_OK)return error;
    char path[41]="/storage/";
    std::memcpy(path+9,prior.basename.data(),length+1);
    struct stat before{};
    if(stat(path,&before)!=0){
        if(errno!=ENOENT)return ESP_FAIL;
        return prior.absent&&prior.read_error==ESP_ERR_NOT_FOUND?Check(budget):ESP_ERR_INVALID_STATE;
    }
    if(prior.absent||!prior.bytes_read||prior.read_error!=ESP_OK||!S_ISREG(before.st_mode)||
        before.st_size<0||static_cast<uint64_t>(before.st_size)!=prior.size)return ESP_ERR_INVALID_STATE;
    error=Check(budget);if(error!=ESP_OK)return error;
    RecheckFile file;file.fd=open(path,O_RDONLY);
    if(file.fd<0)return errno==ENOMEM?ESP_ERR_NO_MEM:ESP_FAIL;
    struct stat opened{};
    if(fstat(file.fd,&opened)!=0||!SameFile(before,opened))return ESP_FAIL;
    RecheckHash hash;
    if(mbedtls_sha256_starts(&hash.value,0)!=0)return ESP_FAIL;
    uint8_t buffer[512];
    size_t remaining=prior.size;
    for(;;){
        error=Check(budget);if(error!=ESP_OK)return error;
        const size_t want=remaining?std::min(remaining,sizeof(buffer)):1;
        const ssize_t got=read(file.fd,buffer,want);
        if(got<0){if(errno==EINTR)continue;return ESP_FAIL;}
        if(!remaining){if(got!=0)return ESP_FAIL;break;}
        if(got==0||static_cast<size_t>(got)>want)return ESP_FAIL;
        if(mbedtls_sha256_update(&hash.value,buffer,got)!=0)return ESP_FAIL;
        remaining-=static_cast<size_t>(got);
    }
    struct stat after{},named{};
    if(fstat(file.fd,&after)!=0||stat(path,&named)!=0||!SameFile(before,after)||!SameFile(before,named))return ESP_FAIL;
    if(!file.Close())return ESP_FAIL;
    error=Check(budget);if(error!=ESP_OK)return error;
    std::array<uint8_t,32> digest{};
    if(mbedtls_sha256_finish(&hash.value,digest.data())!=0)return ESP_FAIL;
    if(digest!=prior.sha256)return ESP_ERR_INVALID_CRC;
    return Check(budget);
}
}
void RecoveryNativeStateDeleter::operator()(RecoveryNativeState* p) const {
    if(p){p->~RecoveryNativeState();heap_caps_free(p);}
}
static esp_err_t ReadStateOnOwner(const RecoveryNativeStateRequest& request,
    const RecoverySessionSourceBudget& budget,RecoveryNativeStateOwner* output,RecoveryNativeStateProof* proof,bool verify_content,
    const RecoveryDescriptorPin* descriptor=nullptr,const RecoveryWordTraversalOptions* traversal=nullptr) {
    if(!output || !proof)return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto retained=request;const auto retained_budget=budget;
    const bool verify_descriptor=descriptor!=nullptr;
    const RecoveryDescriptorPin descriptor_pin=descriptor?*descriptor:RecoveryDescriptorPin{};
    const RecoveryWordTraversalOptions traversal_options=traversal?*traversal:RecoveryWordTraversalOptions{};
    const bool verify_traversal=traversal!=nullptr;
    *proof={};const auto fail=[&](esp_err_t e){
        proof->native_state_complete=proof->contexts_rechecked=proof->content_source_complete=proof->local_descriptor_complete=false;proof->word_traversal_complete=false;proof->fingerprint={};return proof->error=e;
    };
    const bool word=retained.domain==RecoveryJournalDomain::kWord;
    const bool damaged=retained.damaged!=nullptr;
    if((!word && retained.domain!=RecoveryJournalDomain::kNote) || retained.journal.domain!=retained.domain ||
        (damaged&&(!verify_content||retained.retain_checkpoint_source||retained.reconstructed))||
        (retained.reconstructed&&(!verify_content||!retained.retain_checkpoint_source||
            !retained.reconstructed->transfer.reconstructed||
            static_cast<RecoveryJournalDomain>(retained.reconstructed->candidate.domain)!=retained.domain))||
        retained_budget.deadline_us<=0 || (verify_descriptor&&(!word||!verify_content||
            (retained.session.mode!=0&&retained.session.mode!=5)))||
       (verify_traversal&&(!verify_descriptor||traversal_options.has_eligibility_pin!=(retained.session.mode==5))))return fail(ESP_ERR_INVALID_ARG);
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    auto error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    StorageEvidenceBootContext boot;
    if(ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK || boot.preservation_only ||
        boot.observed_generation!=kStorageSchemaGeneration || !esp_spiffs_mounted("storage") ||
        HasActiveStorageTempFileLease() || HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    auto* raw=static_cast<RecoveryNativeState*>(heap_caps_malloc(sizeof(RecoveryNativeState),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!raw)return fail(ESP_ERR_NO_MEM);
    RecoveryNativeStateOwner candidate(new(raw) RecoveryNativeState);auto& s=*candidate;s.domain=retained.domain;
    s.session_mode=retained.session.mode;
    error=word?ReadRecoveryWordSessionOnOwner(retained.session,retained_budget,&s.word,&s.session_source):
        ReadRecoveryNoteSessionOnOwner(retained.session,retained_budget,&s.note,&s.session_source);
    if(error!=ESP_OK)return fail(error);
    if(!s.session_source.source_bytes_decoded || (word?!s.word:!s.note))return fail(ESP_ERR_INVALID_STATE);
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    error=Context(word,&s.context);if(error!=ESP_OK)return fail(error);
    auto& binding=s.word_binding;
    const RecoveryWordContextBudget context_budget{retained_budget.deadline_us,retained_budget.cancelled,retained_budget.context};
    if(word){
        binding.mode=s.word->remote.mode;binding.scope_generation=s.word->deck_scope_generation;
        std::memcpy(binding.session_id.data(),s.word->remote.session_id.data(),s.word->remote.session_id.size());
        if(s.context.scope_generation!=binding.scope_generation)return fail(ESP_ERR_INVALID_STATE);
        error=InspectRecoveryWordContextOnOwner(binding,context_budget,&s.word_context);
        if(error!=ESP_OK)return fail(error);
        if(!s.word_context.pause_and_generation_complete)return fail(ESP_ERR_INVALID_STATE);
    }
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    if(verify_descriptor){
        RecoveryDescriptorSourceRequest descriptor_request;
        std::memcpy(descriptor_request.session_id.data(),s.word->remote.session_id.data(),s.word->remote.session_id.size());
        descriptor_request.mode=retained.session.mode;descriptor_request.pin=descriptor_pin;
        error=ReadRecoveryWordDescriptorOnOwner(descriptor_request,retained_budget,&s.descriptor,&s.descriptor_source);
        if(error!=ESP_OK)return fail(error);
        if(!s.descriptor_source.source_bytes_decoded||!s.descriptor)return fail(ESP_ERR_INVALID_STATE);
        const RecoveryJournalReplayBudget binding_budget{retained_budget.deadline_us,retained_budget.cancelled,retained_budget.context};
        BoundedWordSessionOwner expanded;
        error=BindRecoveryWordDescriptor(*s.word,*s.descriptor,binding_budget,&expanded,&s.descriptor_binding);
        if(error!=ESP_OK)return fail(error);
        if(!s.descriptor_binding.descriptor_bound||!expanded)return fail(ESP_ERR_INVALID_STATE);
        if(retained.retain_checkpoint_source)s.checkpoint_word_source=std::move(s.word);
        s.word=std::move(expanded);
    }
    const RecoveryCandidateBudget candidate_budget{
        retained_budget.deadline_us,retained_budget.cancelled,retained_budget.context};
    RecoveryReconstructedCandidateReader reconstructed(static_cast<RecoveryCandidateDomain>(retained.domain),
        candidate_budget,retained.checkpoint_slot);
    if(retained.reconstructed){
        const auto sink=reconstructed.Sink();
        error=RecheckRecoveryCandidateStageOnOwner(*retained.reconstructed,candidate_budget,&sink);
        if(error!=ESP_OK)return fail(error);
        reconstructed.SwapJournal(s.journal);
        const auto* first=s.journal.source_observation(0);
        for(size_t i=0;i<s.journal.summary().pending;++i)
            s.reconstructed_pending.set(s.journal.record(RecoveryJournalGroup::kPending,i)-first);
        for(size_t i=0;i<s.journal.summary().acknowledged;++i)
            s.reconstructed_acked.set(s.journal.record(RecoveryJournalGroup::kAcknowledged,i)-first);
        s.reconstructed_wire_sha256=retained.reconstructed->wire_sha256;
        s.reconstructed_journal=reconstructed.journal_file();
        s.reconstructed_checkpoint=reconstructed.checkpoint_file();
        auto& primary=s.journal_source.primary;
        const auto& pin=reconstructed.pins().front();
        const auto* path=RecoveryJournalCopyPath(retained.domain,RecoveryJournalCopyRole::kPrimary);
        if(!path||!primary.RecordPath(path))return fail(ESP_ERR_INVALID_STATE);
        primary.checked=true;
        primary.absent=pin.bytes==UINT32_MAX;
        primary.bytes_read=!primary.absent;
        primary.read_error=primary.absent?ESP_ERR_NOT_FOUND:ESP_OK;
        primary.size=primary.absent?0:pin.bytes;
        primary.sha256=pin.sha256;
        s.journal_source.source_bytes_decoded=true;
    }else if(damaged){
        const auto sid=word?storage_codec::View(s.word->remote.session_id):storage_codec::View(s.note->remote.session_id);
        if(sid!=std::string_view(retained.damaged_session_id.data(),36))return fail(ESP_ERR_INVALID_RESPONSE);
        error=ReadRecoveryDamagedJournalOnOwner(retained.domain,retained.damaged_session_id,
            retained.damaged->pins.data(),retained.damaged->count,retained_budget,&s.journal,&s.damaged_fingerprint);
        s.damaged_selection=true;
    }else error=ReadRecoveryJournalOnOwner(retained.journal,retained_budget,&s.journal,&s.journal_source);
    if(error!=ESP_OK)return fail(error);
    if((!damaged&&!s.journal_source.source_bytes_decoded) || !s.journal.complete())return fail(ESP_ERR_INVALID_STATE);
    const RecoveryJournalReplayBudget replay_budget{retained_budget.deadline_us,retained_budget.cancelled,retained_budget.context};
    error=word?(verify_descriptor?ValidateRecoveryLocalWordMaterial(*s.word,s.journal,replay_budget,&s.material_policy):
        ValidateRecoveryWordMaterial(*s.word,s.journal,replay_budget,&s.material_policy)):
        ValidateRecoveryNoteMaterial(*s.note,s.journal,replay_budget,&s.material_policy);
    if(error!=ESP_OK)return fail(error);
    if(!s.material_policy.session_policy_complete || !s.material_policy.observation_policy_complete)return fail(ESP_ERR_INVALID_STATE);
    if(verify_content){
        error=word?BindRecoveryWordContentOnOwner(*s.word,s.journal,retained_budget,&s.content_binding):
            BindRecoveryNoteContentOnOwner(*s.note,s.journal,retained_budget,&s.content_binding);
        if(error!=ESP_OK)return fail(error);
        if(!s.content_binding.content_complete)return fail(ESP_ERR_INVALID_STATE);
    }
    if(verify_traversal){
        if(traversal_options.has_eligibility_pin){
            RecoveryEligibilitySourceRequest eligibility_request;
            const auto seed=storage_codec::View(s.descriptor->remote.seed);
            if(seed.size()!=36)return fail(ESP_ERR_INVALID_STATE);
            std::memcpy(eligibility_request.round_id.data(),seed.data(),seed.size());
            eligibility_request.backup=traversal_options.eligibility_backup;
            eligibility_request.expected_bytes=traversal_options.eligibility_bytes;
            eligibility_request.expected_sha256=traversal_options.eligibility_sha256;
            error=ReadRecoveryWordEligibilityOnOwner(eligibility_request,retained_budget,&s.eligibility,&s.eligibility_source);
            if(error!=ESP_OK)return fail(error);
            if(!s.eligibility_source.source_bytes_decoded||!s.eligibility)return fail(ESP_ERR_INVALID_STATE);
        }
        error=BindRecoveryWordTraversalOnOwner(*s.descriptor,s.eligibility.get(),s.context.pairing_binding,s.content_binding,retained_budget,&s.word_traversal);
        if(error!=ESP_OK)return fail(error);
        if(!s.word_traversal.traversal_complete)return fail(ESP_ERR_INVALID_STATE);
    }
    if(damaged){
        if(s.material_policy.matching!=s.journal.source_observation_count())return fail(ESP_ERR_INVALID_RESPONSE);
    }else if(word){
        BoundedWordSessionOwner replayed;
        error=ReplayRecoveryWordJournal(s.journal,*s.word,replay_budget,&replayed,&s.replay);
        if(error==ESP_OK){
            if(s.word_context.overlay_present)replayed->paused=s.word_context.paused;
            if(retained.retain_checkpoint_source && !verify_descriptor)s.checkpoint_word_source=std::move(s.word);
            s.word=std::move(replayed);
        }
    }else{
        BoundedNoteSessionOwner replayed;
        error=ReplayRecoveryNoteJournal(s.journal,*s.note,replay_budget,&replayed,&s.replay);
        if(error==ESP_OK){
            if(retained.retain_checkpoint_source)s.checkpoint_note_source=std::move(s.note);
            s.note=std::move(replayed);
        }
    }
    if(error!=ESP_OK)return fail(error);
    if(!damaged&&(!s.replay.native_replay_complete || !s.replay.all_groups_covered))return fail(ESP_ERR_INVALID_STATE);
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    if(retained.reconstructed){
        RecoveryCandidateCheckpointProof checkpoint;
        s.reconstructed_checkpoint_error=ReviewReconstructedRecoveryCheckpoint(s,
            reconstructed.checkpoint_bytes(),s.reconstructed_checkpoint.bytes,replay_budget,&checkpoint);
        if(s.reconstructed_checkpoint_error!=ESP_OK)return fail(s.reconstructed_checkpoint_error);
    }
    error=Context(word,&s.rechecked_context);if(error!=ESP_OK)return fail(error);
    if(word){
        error=InspectRecoveryWordContextOnOwner(binding,context_budget,&s.rechecked_word_context);
        if(error!=ESP_OK)return fail(error);
        if(!s.rechecked_word_context.pause_and_generation_complete)return fail(ESP_ERR_INVALID_STATE);
    }
    std::array<uint8_t,32> before{},after{};
    error=Fingerprint(s,s.context,s.word_context,&before);if(error!=ESP_OK)return fail(error);
    error=Fingerprint(s,s.rechecked_context,s.rechecked_word_context,&after);if(error!=ESP_OK)return fail(error);
    if(before!=after)return fail(ESP_ERR_INVALID_STATE);
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    *output=std::move(candidate);proof->fingerprint=before;
    proof->content_source_complete=verify_content;
    proof->local_descriptor_complete=verify_descriptor;
    proof->word_traversal_complete=verify_traversal;
    proof->contexts_rechecked=proof->native_state_complete=true;return proof->error=ESP_OK;
}
esp_err_t ReadRecoveryNativeStateOnOwner(const RecoveryNativeStateRequest& r,const RecoverySessionSourceBudget& b,
    RecoveryNativeStateOwner* o,RecoveryNativeStateProof* p){return ReadStateOnOwner(r,b,o,p,false);}
esp_err_t ReadRecoveryContentStateOnOwner(const RecoveryNativeStateRequest& r,const RecoverySessionSourceBudget& b,
    RecoveryNativeStateOwner* o,RecoveryNativeStateProof* p){return ReadStateOnOwner(r,b,o,p,true);}
esp_err_t ReadRecoveryLocalWordStateOnOwner(const RecoveryNativeStateRequest& r,const RecoveryDescriptorPin& d,
    const RecoverySessionSourceBudget& b,RecoveryNativeStateOwner* o,RecoveryNativeStateProof* p){return ReadStateOnOwner(r,b,o,p,true,&d);}
esp_err_t ReadRecoveryWordTraversalStateOnOwner(const RecoveryNativeStateRequest& r,const RecoveryDescriptorPin& d,
    const RecoveryWordTraversalOptions& t,const RecoverySessionSourceBudget& b,RecoveryNativeStateOwner* o,RecoveryNativeStateProof* p){return ReadStateOnOwner(r,b,o,p,true,&d,&t);}

esp_err_t RecheckRecoverySourcesOnOwner(const RecoveryNativeState& state,const RecoveryNativeStateProof& previous,
    const RecoverySessionSourceBudget& input,RecoverySourceRecheckProof* proof)
{
    if(!proof)return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire)){
        return ESP_ERR_INVALID_STATE;
    }
    Release release;
    const auto budget=input;
    const auto original=previous;
    *proof={};
    const auto fail=[&](esp_err_t error){return proof->error=error;};
    const bool word=state.domain==RecoveryJournalDomain::kWord;
    const auto& content=state.content_binding;
    const auto& traversal=state.word_traversal;
    if(budget.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG);
    if((!word&&state.domain!=RecoveryJournalDomain::kNote)||
        !original.native_state_complete||!original.contexts_rechecked||!original.content_source_complete||
        original.error!=ESP_OK||!content.content_complete||!state.journal.complete()||
        !state.session_source.source_bytes_decoded||!state.journal_source.source_bytes_decoded||
        content.pack_count>content.packs.size()||traversal.pack_count>traversal.packs.size()||
        original.local_descriptor_complete!=state.descriptor_binding.descriptor_bound||
        original.word_traversal_complete!=traversal.traversal_complete||
        (original.local_descriptor_complete&&(!word||!state.descriptor_source.source_bytes_decoded))||
        (original.word_traversal_complete&&(!original.local_descriptor_complete||
            (traversal.eligibility_bound&&!state.eligibility_source.source_bytes_decoded))))
        return fail(ESP_ERR_INVALID_STATE);
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    auto error=Check(budget);if(error!=ESP_OK)return fail(error);
    StorageEvidenceBootContext boot;
    if(ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||boot.preservation_only||
        boot.observed_generation!=kStorageSchemaGeneration||!esp_spiffs_mounted("storage")||
        HasActiveStorageTempFileLease()||HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    std::array<uint8_t,32> fingerprint{};
    error=Fingerprint(state,state.context,state.word_context,&fingerprint);if(error!=ESP_OK)return fail(error);
    if(fingerprint!=original.fingerprint)return fail(ESP_ERR_INVALID_STATE);

    uint16_t files=0,packs=0;
    const auto recheck=[&](const RecoverySessionSourceObservation& observed){
        const auto status=RecheckOriginal(observed,budget);
        if(status==ESP_OK)++files;
        return status;
    };
    const auto recheck_pair=[&](const auto& source){
        if(source.backup){
            const auto status=recheck(source.primary);
            if(status!=ESP_OK)return status;
        }
        return recheck(source.selected);
    };
    const auto& journal=state.journal_source;
    if(!IsPublishedRecoveryJournalCopy(journal.role))return fail(ESP_ERR_INVALID_STATE);
    if((error=recheck_pair(state.session_source))!=ESP_OK)return fail(error);
    if(journal.role!=RecoveryJournalCopyRole::kPrimary && (error=recheck(journal.primary))!=ESP_OK)
        return fail(error);
    if(journal.role==RecoveryJournalCopyRole::kBackup && (error=recheck(journal.interrupted))!=ESP_OK)
        return fail(error);
    if((error=recheck(journal.selected))!=ESP_OK)return fail(error);
    if(original.local_descriptor_complete&&(error=recheck_pair(state.descriptor_source))!=ESP_OK)return fail(error);
    if(traversal.eligibility_bound&&(error=recheck_pair(state.eligibility_source))!=ESP_OK)return fail(error);
    const auto recheck_packs=[&](const auto& binding){
        for(size_t i=0;i<binding.pack_count;++i){
            const auto& pack=binding.packs[i];
            const auto status=RecheckRecoveryPackOnOwner(pack.requested_content,pack.source,budget);
            if(status!=ESP_OK)return status;
            ++packs;
        }
        return ESP_OK;
    };
    if((error=recheck_packs(content))!=ESP_OK)return fail(error);
    if(original.word_traversal_complete&&(error=recheck_packs(traversal))!=ESP_OK)return fail(error);

    error=Check(budget);if(error!=ESP_OK)return fail(error);
    StorageRecoveryDomainContext context;
    RecoveryWordContext word_context;
    error=Context(word,&context);if(error!=ESP_OK)return fail(error);
    if(word){
        const RecoveryWordContextBudget word_budget{budget.deadline_us,budget.cancelled,budget.context};
        error=InspectRecoveryWordContextOnOwner(state.word_binding,word_budget,&word_context);
        if(error!=ESP_OK)return fail(error);
        if(!word_context.pause_and_generation_complete)return fail(ESP_ERR_INVALID_STATE);
    }
    error=Fingerprint(state,context,word_context,&fingerprint);if(error!=ESP_OK)return fail(error);
    if(fingerprint!=original.fingerprint)return fail(ESP_ERR_INVALID_STATE);
    error=Check(budget);if(error!=ESP_OK)return fail(error);
    proof->fingerprint=fingerprint;
    proof->source_files=files;proof->pack_rechecks=packs;
    proof->originals_rechecked=true;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
