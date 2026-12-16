#include "runtime/recovery_content_binding.h"
#include <atomic>
#include <cstring>
#include <memory>
#include <type_traits>
#include "device_protocol/receipt_values.h"
#include "esp_timer.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_binding=ATOMIC_FLAG_INIT;
struct Release {~Release(){g_binding.clear(std::memory_order_release);}};
struct Free {void operator()(uint8_t* p)const{heap_caps_free(p);}};
namespace values=protocol::outbox::values;
static_assert(protocol::word_study_v1::kMaxSessionItems==protocol::note_study_v1::kMaxSessionItems);
template<class T> std::string_view View(const T& t){return storage_codec::View(t);}
std::string_view Field(const char* text,size_t capacity){
    const auto* end=static_cast<const char*>(std::memchr(text,0,capacity));
    return {text,end?static_cast<size_t>(end-text):capacity};
}
esp_err_t Check(const RecoverySessionSourceBudget& budget){
    if(budget.cancelled&&budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
bool Sha(std::string_view text,std::array<uint8_t,32>* result){
    if(text.size()!=64)return false;
    const auto nibble=[](char c)->int{return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;};
    for(size_t i=0;i<32;++i){const int a=nibble(text[2*i]),b=nibble(text[2*i+1]);if(a<0||b<0)return false;(*result)[i]=(a<<4)|b;}
    return true;
}
template<class Source> constexpr bool Word=std::is_same_v<Source,BoundedWordSession>;
template<class Pin> std::string_view Scope(const Pin& pin){
    if constexpr(std::is_same_v<Pin,StoredWordPackSnapshot>||std::is_same_v<Pin,StoredWordSessionItem>)return View(pin.deck_id);
    else return View(pin.notebook_id);
}
template<class Source>
esp_err_t Bind(const Source& source,const RecoveryJournal& journal,const RecoverySessionSourceBudget& input,
    RecoveryContentBindingProof* proof){
    if(!proof)return ESP_ERR_INVALID_ARG;
    if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto budget=input;*proof={};
    const auto fail=[&](esp_err_t e){proof->content_complete=false;return proof->error=e;};
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    const auto domain=Word<Source>?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote;
    const auto& r=source.remote;
    if(budget.deadline_us<=0||!journal.complete()||journal.domain()!=domain||!r.snapshot.complete()||!r.items.complete()||
       r.snapshot.empty()||r.snapshot.size()>proof->packs.size()||!values::Uuid(View(r.session_id)))return fail(ESP_ERR_INVALID_ARG);
    auto error=Check(budget);if(error!=ESP_OK)return fail(error);
    const size_t candidate_count=r.items.size(),history_count=journal.source_observation_count();
    if(candidate_count>protocol::word_study_v1::kMaxSessionItems||history_count>kRecoveryJournalMaxRecords)return fail(ESP_ERR_INVALID_SIZE);
    const size_t count=candidate_count+history_count;
    std::unique_ptr<uint8_t,Free> matches;
    if(count){
        matches.reset(static_cast<uint8_t*>(heap_caps_malloc(count,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if(!matches)return fail(ESP_ERR_NO_MEM);
        std::memset(matches.get(),0,count);
    }
    proof->candidates=candidate_count;proof->source_observations=history_count;
    for(size_t pack_number=0;pack_number<r.snapshot.size();++pack_number){
        proof->failed_pack=pack_number;error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& pin=r.snapshot[pack_number];auto& bound=proof->packs[pack_number];
        auto& request=bound.requested_content;const auto scope=Scope(pin);
        request.domain=Word<Source>?RecoveryPackDomain::kWord:RecoveryPackDomain::kNote;
        if(!values::Uuid(scope)||pin.pack_revision==0||pin.pack_revision>protocol::v3::kMaxSafeJsonInteger||
           pin.content_revision>protocol::v3::kMaxSafeJsonInteger||!Sha(View(pin.sha256),&request.sha256))return fail(ESP_ERR_INVALID_RESPONSE);
        for(size_t old=0;old<pack_number;++old)if(values::SameUuid(scope,Scope(r.snapshot[old])))return fail(ESP_ERR_INVALID_STATE);
        std::memcpy(request.scope_id.data(),scope.data(),scope.size());request.content_revision=pin.content_revision;
        bound.session_pack_revision=pin.pack_revision;
        RecoveryPackIndexOwner index;
        error=ReadRecoveryPackOnOwner(request,budget,&index,&bound.source);if(error!=ESP_OK)return fail(error);
        if(!bound.source.payload_complete||!bound.source.full_sha_verified||!index)return fail(ESP_ERR_INVALID_STATE);
        bound.entry_count=index->entry_count;
        for(size_t reference=0;reference<count;++reference){
            proof->failed_reference=reference;error=Check(budget);if(error!=ESP_OK)return fail(error);
            std::string_view id;
            if(reference<candidate_count)id=View(r.items[reference].item_id);
            else{
                const auto* row=journal.source_observation(reference-candidate_count);if(!row)return fail(ESP_ERR_INVALID_STATE);
                const auto sid=Field(row->session_id(domain),37);
                if(values::SameUuid(sid,View(r.session_id))&&sid!=View(r.session_id))return fail(ESP_ERR_INVALID_STATE);
                if(sid!=View(r.session_id))continue;
                id=Field(row->item_id(domain),37);
            }
            if(!values::Uuid(id))return fail(ESP_ERR_INVALID_RESPONSE);
            const auto* member=index->FindUuid(id);if(!member)continue;
            if(id!=member->id.data())return fail(ESP_ERR_INVALID_STATE);
            if(reference<candidate_count&&Scope(r.items[reference])!=scope)return fail(ESP_ERR_INVALID_STATE);
            if(++matches.get()[reference]!=1)return fail(ESP_ERR_INVALID_STATE);
        }
        ++proof->pack_count; // index freed before reading the next pack.
    }
    for(size_t reference=0;reference<count;++reference){
        proof->failed_reference=reference;error=Check(budget);if(error!=ESP_OK)return fail(error);
        if(reference>=candidate_count){
            const auto* row=journal.source_observation(reference-candidate_count);
            if(Field(row->session_id(domain),37)!=View(r.session_id)){++proof->other_sessions;continue;}
            ++proof->matching;
        }
        if(matches.get()[reference]==0)return fail(ESP_ERR_INVALID_STATE);
    }
    error=Check(budget);if(error!=ESP_OK)return fail(error);
    proof->failed_pack=proof->failed_reference=0;proof->content_complete=true;return proof->error=ESP_OK;
}
}
esp_err_t BindRecoveryWordContentOnOwner(const BoundedWordSession& s,const RecoveryJournal& j,
    const RecoverySessionSourceBudget& b,RecoveryContentBindingProof* p){return Bind(s,j,b,p);}
esp_err_t BindRecoveryNoteContentOnOwner(const BoundedNoteSession& s,const RecoveryJournal& j,
    const RecoverySessionSourceBudget& b,RecoveryContentBindingProof* p){return Bind(s,j,b,p);}
} // namespace wqn::runtime
