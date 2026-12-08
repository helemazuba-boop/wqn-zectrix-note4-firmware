#include "runtime/recovery_material_policy.h"
#include <atomic>
#include <cstring>
#include <memory>
#include <string_view>
#include "device_protocol/receipt_values.h"
#include "esp_timer.h"

namespace wqn::runtime {
namespace {
namespace value=protocol::outbox::values;
using Failure=RecoveryMaterialFailure;
constexpr uint64_t kSafe=protocol::v3::kMaxSafeJsonInteger;
std::atomic_flag g_validating=ATOMIC_FLAG_INIT;
struct Release {~Release(){g_validating.clear(std::memory_order_release);}};
struct Free {void operator()(uint16_t* p) const {heap_caps_free(p);}};
struct Budget {
    RecoveryJournalReplayBudget value;
    size_t steps=0;
    esp_err_t Check(){
        if(value.cancelled && value.cancelled(value.context))return ESP_ERR_INVALID_STATE;
        return esp_timer_get_time()>=value.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
    }
    esp_err_t Step(){return (steps++&63U)==0?Check():ESP_OK;}
};
template<class T> std::string_view View(const T& t){return storage_codec::View(t);}
std::string_view Field(const char* text,size_t capacity){
    const auto* end=static_cast<const char*>(std::memchr(text,0,capacity));
    return {text,end?static_cast<size_t>(end-text):capacity};
}
bool Seed(std::string_view s){
    if(s.empty() || s.size()>64)return false;
    for(char c:s)if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
    return true;
}
bool Sha(std::string_view s){
    if(s.size()!=64)return false;
    for(char c:s)if(!((c>='a'&&c<='f')||(c>='0'&&c<='9')))return false;
    return true;
}
bool Equal(std::string_view a,std::string_view b){return a==b;}
template<class Remote>
bool Common(const Remote& r,size_t position){
    return value::Uuid(View(r.session_id)) && Seed(View(r.seed)) && r.optional_count>=0 && r.optional_count<=500 &&
        r.next_sequence<=kSafe && r.progress_revision<=kSafe && r.items.complete() && r.snapshot.complete() &&
        !r.snapshot.empty() && position<=r.items.size();
}
esp_err_t Session(const BoundedWordSession& s,Budget& budget){
    const auto& r=s.remote;const auto mode=static_cast<unsigned>(r.mode);
    if(!Common(r,s.position) || !r.deck_ids.complete() || r.deck_ids.empty() ||
       r.snapshot.size()!=r.deck_ids.size() || mode>=7 || static_cast<unsigned>(s.phase)>1 ||
       static_cast<unsigned>(r.ordering)!=mode ||
       r.purpose!=(r.mode==protocol::word_study_v1::Mode::kDictionary?protocol::word_study_v1::Purpose::kLookup:protocol::word_study_v1::Purpose::kStudy) ||
       ((mode!=0 && mode!=5) && s.start_index!=0))return ESP_ERR_INVALID_RESPONSE;
    for(size_t i=0;i<r.deck_ids.size();++i){
        auto e=budget.Step();if(e!=ESP_OK)return e;
        if(!value::Uuid(View(r.deck_ids[i].value)))return ESP_ERR_INVALID_RESPONSE;
        for(size_t j=0;j<i;++j){e=budget.Step();if(e!=ESP_OK)return e;
            if(value::SameUuid(View(r.deck_ids[i].value),View(r.deck_ids[j].value)))return ESP_ERR_INVALID_RESPONSE;}
    }
    for(size_t i=0;i<r.snapshot.size();++i){
        auto e=budget.Step();if(e!=ESP_OK)return e;
        const auto& pin=r.snapshot[i];bool scope=false;
        for(const auto& deck:r.deck_ids){e=budget.Step();if(e!=ESP_OK)return e;
            if(Equal(View(pin.deck_id),View(deck.value)))scope=true;}
        if(!scope || !Sha(View(pin.sha256)) || pin.pack_revision==0 || pin.pack_revision>kSafe || pin.content_revision>kSafe)return ESP_ERR_INVALID_RESPONSE;
        for(size_t j=0;j<i;++j){e=budget.Step();if(e!=ESP_OK)return e;
            if(value::SameUuid(View(pin.deck_id),View(r.snapshot[j].deck_id)))return ESP_ERR_INVALID_RESPONSE;}
    }
    for(size_t i=0;i<r.items.size();++i){
        const auto& item=r.items[i];bool scope=false;
        for(const auto& deck:r.deck_ids){auto e=budget.Step();if(e!=ESP_OK)return e;
            if(Equal(View(item.deck_id),View(deck.value)))scope=true;}
        if(!value::Uuid(View(item.item_id)) || !scope || item.ordinal>UINT32_MAX || (i && item.ordinal<=r.items[i-1].ordinal))return ESP_ERR_INVALID_RESPONSE;
        for(size_t j=0;j<i;++j){auto e=budget.Step();if(e!=ESP_OK)return e;
            if(value::SameUuid(View(item.item_id),View(r.items[j].item_id)))return ESP_ERR_INVALID_RESPONSE;}
    }
    return ESP_OK;
}
esp_err_t Session(const BoundedNoteSession& s,Budget& budget){
    const auto& r=s.remote;const auto mode=static_cast<unsigned>(r.mode);
    if(!Common(r,s.position) || mode>=2 || static_cast<unsigned>(r.ordering)!=mode ||
        !value::Uuid(View(r.notebook_id)) || r.snapshot.size()!=1)return ESP_ERR_INVALID_RESPONSE;
    const auto& pin=r.snapshot[0];
    if(!Equal(View(pin.notebook_id),View(r.notebook_id)) || !Sha(View(pin.sha256)) ||
       pin.pack_revision==0 || pin.pack_revision>kSafe || pin.content_revision>kSafe)return ESP_ERR_INVALID_RESPONSE;
    for(size_t i=0;i<r.items.size();++i){
        const auto& item=r.items[i];
        if(!value::Uuid(View(item.item_id)) || !Equal(View(item.notebook_id),View(r.notebook_id)) ||
            item.ordinal>UINT32_MAX || (i && item.ordinal<=r.items[i-1].ordinal) ||
            (!View(item.last_opened_at).empty() && !value::Timestamp(View(item.last_opened_at))))return ESP_ERR_INVALID_RESPONSE;
        for(size_t j=0;j<i;++j){auto e=budget.Step();if(e!=ESP_OK)return e;
            if(value::SameUuid(View(item.item_id),View(r.items[j].item_id)))return ESP_ERR_INVALID_RESPONSE;}
    }
    return ESP_OK;
}
uint32_t Hash(std::string_view text,bool fold=false){
    uint32_t h=2166136261U;for(unsigned char c:text){if(fold&&c>='A'&&c<='F')c+='a'-'A';h=(h^c)*16777619U;}return h;
}
uint32_t SequenceHash(const RecoveryJournalRecord& row,RecoveryJournalDomain domain){
    uint32_t h=Hash(Field(row.session_id(domain),37),true);const auto seq=row.sequence(domain);
    for(unsigned i=0;i<8;++i)h=(h^static_cast<uint8_t>(seq>>(8*i)))*16777619U;
    return h;
}
template<class Source>
esp_err_t Validate(const Source& source,const RecoveryJournal& journal,const RecoveryJournalReplayBudget& input,
    RecoveryMaterialPolicyProof* proof,RecoveryJournalDomain domain,bool full_segment=false){
    if(!proof)return ESP_ERR_INVALID_ARG;
    if(g_validating.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;Budget budget{input};*proof={};
    const auto fail=[&](esp_err_t e,Failure why){proof->observation_policy_complete=false;proof->failure=why;return proof->error=e;};
    if(budget.value.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG,Failure::kArgument);
    auto error=budget.Check();if(error!=ESP_OK)return fail(error,Failure::kBudget);
    if(!journal.complete() || journal.domain()!=domain)return fail(ESP_ERR_INVALID_STATE,Failure::kArgument);
    error=Session(source,budget);if(error!=ESP_OK)return fail(error,error==ESP_ERR_INVALID_RESPONSE?Failure::kSession:Failure::kBudget);
    proof->session_policy_complete=true;
    const auto& summary=journal.summary();
    proof->partition_observations=summary.pending+summary.acknowledged+summary.suspended;
    const size_t total=journal.source_observation_count();
    if(total>kRecoveryJournalMaxRecords)return fail(ESP_ERR_INVALID_SIZE,Failure::kArgument);
    static_assert(kRecoveryJournalMaxRecords<UINT16_MAX,"One-based journal indexes must fit without truncation");
    size_t capacity=1;while(capacity<total*2)capacity*=2;
    std::unique_ptr<uint16_t,Free> table;
    if(total){
        table.reset(static_cast<uint16_t*>(heap_caps_malloc(2*capacity*sizeof(uint16_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if(!table)return fail(ESP_ERR_NO_MEM,Failure::kMemory);
        std::memset(table.get(),0,2*capacity*sizeof(uint16_t));
    }
    for(size_t flat=0;flat<total;++flat){
        proof->failed_observation=flat;
        error=budget.Step();if(error!=ESP_OK)return fail(error,Failure::kBudget);
        const auto& row=*journal.source_observation(flat);const auto seq=row.sequence(domain);
        const auto sid=Field(row.session_id(domain),37);
        if(!value::RequestId(Field(row.request_id(domain),65)) || !value::Uuid(sid) ||
            !value::Uuid(Field(row.item_id(domain),37)) || !value::Timestamp(Field(row.occurred_at(domain),33)) || seq>kSafe ||
            (domain==RecoveryJournalDomain::kNote && (seq==kSafe || row.next_sequence(domain)!=seq+1)))
            return fail(ESP_ERR_INVALID_RESPONSE,Failure::kObservation);
        for(unsigned kind=0;kind<2;++kind){
            size_t slot=(kind?SequenceHash(row,domain):Hash(Field(row.request_id(domain),65)))&(capacity-1);
            auto* index=table.get()+kind*capacity;
            for(size_t probes=0;probes<capacity;++probes){
                error=budget.Step();if(error!=ESP_OK)return fail(error,Failure::kBudget);
                if(index[slot]==0){index[slot]=flat+1;break;}
                const auto& old=*journal.source_observation(index[slot]-1);
                const bool same=kind?(old.sequence(domain)==seq && value::SameUuid(Field(old.session_id(domain),37),sid)):
                    Equal(Field(old.request_id(domain),65),Field(row.request_id(domain),65));
                if(same){
                    if(std::memcmp(old.raw.data(),row.raw.data(),journal.record_bytes())!=0)
                        return fail(ESP_ERR_INVALID_STATE,kind?Failure::kConflictingSequence:Failure::kConflictingRequest);
                    if(kind==0){
                        ++proof->identical_duplicates;
                        proof->duplicate_observations[flat]=true;
                    }
                    break;
                }
                slot=(slot+1)&(capacity-1);
            }
        }
        ++proof->observations;
        const auto& r=source.remote;
        if(value::SameUuid(sid,View(r.session_id)) && !Equal(sid,View(r.session_id)))return fail(ESP_ERR_INVALID_STATE,Failure::kIdentityAlias);
        if(!Equal(sid,View(r.session_id))){++proof->other_sessions;continue;}
        if(row.mode()!=static_cast<unsigned>(r.mode))return fail(ESP_ERR_INVALID_STATE,Failure::kModeMismatch);
        ++proof->matching;
        if(seq<r.next_sequence){++proof->covered_older;if(!full_segment)continue;}
        if(seq==kSafe)return fail(ESP_ERR_INVALID_STATE,Failure::kCheckpoint);
        bool member=false;
        for(const auto& item:r.items){
            error=budget.Step();if(error!=ESP_OK)return fail(error,Failure::kBudget);
            if(Equal(View(item.item_id),Field(row.item_id(domain),37)))member=true;
        }
        if(!member)return fail(ESP_ERR_INVALID_STATE,Failure::kWindow);
        const uint64_t next=row.next_position(domain);bool checkpoint=domain==RecoveryJournalDomain::kNote?next<=r.items.size():false;
        if(domain==RecoveryJournalDomain::kWord){
            for(const auto& item:r.items)if(item.ordinal==next)checkpoint=true;
            if(next==(r.items.empty()?0:r.items[r.items.size()-1].ordinal+1))checkpoint=true;
        }
        if(!checkpoint)return fail(ESP_ERR_INVALID_STATE,Failure::kCheckpoint);
    }
    error=budget.Check();if(error!=ESP_OK)return fail(error,Failure::kBudget);
    proof->failed_observation=0;proof->observation_policy_complete=true;return proof->error=ESP_OK;
}
}
esp_err_t ValidateRecoveryWordMaterial(const BoundedWordSession& s,const RecoveryJournal& j,
    const RecoveryJournalReplayBudget& b,RecoveryMaterialPolicyProof* p){return Validate(s,j,b,p,RecoveryJournalDomain::kWord);}
esp_err_t ValidateRecoveryLocalWordMaterial(const BoundedWordSession& s,const RecoveryJournal& j,
    const RecoveryJournalReplayBudget& b,RecoveryMaterialPolicyProof* p){return Validate(s,j,b,p,RecoveryJournalDomain::kWord,true);}
esp_err_t ValidateRecoveryNoteMaterial(const BoundedNoteSession& s,const RecoveryJournal& j,
    const RecoveryJournalReplayBudget& b,RecoveryMaterialPolicyProof* p){return Validate(s,j,b,p,RecoveryJournalDomain::kNote);}
esp_err_t ValidateRecoveryWordSessionPolicy(const BoundedWordSession& s,const RecoveryJournalReplayBudget& input)
{
    if(g_validating.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;Budget budget{input};
    if(budget.value.deadline_us<=0)return ESP_ERR_INVALID_ARG;
    auto error=budget.Check();if(error!=ESP_OK)return error;
    error=Session(s,budget);if(error!=ESP_OK)return error;
    return budget.Check();
}
} // namespace wqn::runtime
