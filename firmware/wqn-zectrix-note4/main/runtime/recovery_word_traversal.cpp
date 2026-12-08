#include "runtime/recovery_word_traversal.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <memory>
#include <new>
#include "device_protocol/receipt_values.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
constexpr size_t kLimit=10000;
constexpr uint8_t kUnselected=255;
std::atomic_flag g_binding=ATOMIC_FLAG_INIT;
struct Release {~Release(){g_binding.clear(std::memory_order_release);}};
struct Free {void operator()(uint8_t* p)const{heap_caps_free(p);}};
struct Entry {
    std::array<char,37> id;
    uint8_t pack,selected;
    bool eligible;
    // No 64-bit aligned member: heap and workspace need only 32-bit alignment.
    union {struct {std::array<char,81> word;int32_t sort_index;} sequence;
           struct {uint32_t hi,lo;} rank;};
};
static_assert(sizeof(Entry)<=128 && alignof(Entry)<=alignof(uint32_t));
static_assert(kLimit<=UINT16_MAX);
template<class T> std::string_view View(const T& t){return storage_codec::View(t);}
esp_err_t Check(const RecoverySessionSourceBudget& b){
    if(b.cancelled&&b.cancelled(b.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=b.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
bool Sha(std::string_view text,std::array<uint8_t,32>* out){
    if(text.size()!=64)return false;
    const auto nibble=[](char c)->int{return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;};
    for(size_t i=0;i<32;++i){const int a=nibble(text[2*i]),b=nibble(text[2*i+1]);if(a<0||b<0)return false;(*out)[i]=(a<<4)|b;}
    return true;
}
bool SamePin(const StoredWordPackSnapshot& a,const StoredWordPackSnapshot& b){
    return View(a.deck_id)==View(b.deck_id)&&View(a.sha256)==View(b.sha256)&&a.content_revision==b.content_revision&&a.pack_revision==b.pack_revision;
}
bool SameSource(const RecoveryPackSourceProof& a,const RecoveryPackSourceProof& b){
    return a.payload_complete&&a.full_sha_verified&&b.payload_complete&&b.full_sha_verified&&
        a.selected_basename==b.selected_basename&&a.bytes==b.bytes&&a.sha256==b.sha256;
}
unsigned char Lower(unsigned char c){return c>='A'&&c<='Z'?c+('a'-'A'):c;}
int LogicalUuid(const char* a,const char* b){
    for(size_t i=0;i<36;++i){const auto x=Lower(a[i]),y=Lower(b[i]);if(x!=y)return x<y?-1:1;}return 0;
}
int Word(const char* a,const char* b){
    for(size_t i=0;i<=80;++i){
        const unsigned char x=a[i],y=b[i];if(!x||!y)return x==y?0:(!x?-1:1);
        const auto u=std::tolower(x),v=std::tolower(y);if(u!=v)return u<v?-1:1;
    }return 0;
}
uint64_t Rank(std::string_view seed,const char* id){
    uint64_t h=UINT64_C(0xcbf29ce484222325);
    for(unsigned char c:seed){h^=c;h*=UINT64_C(0x100000001b3);}
    h^=0;h*=UINT64_C(0x100000001b3);
    for(size_t i=0;i<36;++i){h^=static_cast<unsigned char>(id[i]);h*=UINT64_C(0x100000001b3);}return h;
}
uint64_t Rank(const Entry& row){return (uint64_t(row.rank.hi)<<32)|row.rank.lo;}
}
esp_err_t BindRecoveryWordTraversalOnOwner(const BoundedWordDescriptor& descriptor,
    const BoundedWordEligibility* eligibility,const std::array<uint8_t,32>& current_pairing,
    const RecoveryContentBindingProof& content,const RecoverySessionSourceBudget& input,RecoveryWordTraversalProof* proof)
{
    if(!proof)return ESP_ERR_INVALID_ARG;
    if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto budget=input;const auto pairing=current_pairing;*proof={};
    const auto fail=[&](esp_err_t e){proof->traversal_complete=proof->eligibility_bound=false;return proof->error=e;};
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    if(budget.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG);
    auto error=Check(budget);if(error!=ESP_OK)return fail(error);
    error=ValidateBoundedWordDescriptor(descriptor);if(error!=ESP_OK)return fail(error);
    const auto& d=descriptor.remote;const bool shuffle=d.mode==protocol::word_study_v1::Mode::kShuffle;
    if((!shuffle&&d.mode!=protocol::word_study_v1::Mode::kSequential)||shuffle!=(eligibility!=nullptr)||
       !content.content_complete||content.pack_count!=d.snapshot.size())return fail(ESP_ERR_INVALID_STATE);
    const auto& pins=eligibility?eligibility->snapshot:d.snapshot;
    if(!pins.complete()||pins.empty()||pins.size()>proof->packs.size())return fail(ESP_ERR_INVALID_STATE);
    std::array<uint8_t,32> selected{};selected.fill(kUnselected);
    if(shuffle){
        std::array<uint8_t,32> actor;
        if(!protocol::outbox::values::Uuid(View(eligibility->round_id))||View(eligibility->round_id)!=View(d.seed)||
           eligibility->deck_scope_generation!=descriptor.deck_scope_generation||eligibility->progress_revision!=d.progress_revision||
           !Sha(View(eligibility->actor_binding),&actor)||actor!=pairing||eligibility->mastered_bitmap.empty()||
           (!eligibility->scope_deck_id.empty()&&(d.deck_ids.size()!=1||View(d.deck_ids[0].value)!=View(eligibility->scope_deck_id))))return fail(ESP_ERR_INVALID_STATE);
    }
    size_t total=0,selected_packs=0;
    for(size_t i=0;i<pins.size();++i){
        proof->failed_pack=i;error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& pin=pins[i];auto& bound=proof->packs[i];auto& request=bound.requested_content;
        if(!protocol::outbox::values::Uuid(View(pin.deck_id))||!Sha(View(pin.sha256),&request.sha256)||
           pin.pack_revision==0||pin.pack_revision>protocol::v3::kMaxSafeJsonInteger||pin.content_revision>protocol::v3::kMaxSafeJsonInteger)return fail(ESP_ERR_INVALID_STATE);
        for(size_t j=0;j<i;++j)if(protocol::outbox::values::SameUuid(View(pin.deck_id),View(pins[j].deck_id)))return fail(ESP_ERR_INVALID_STATE);
        request.domain=RecoveryPackDomain::kWord;request.content_revision=pin.content_revision;
        std::memcpy(request.scope_id.data(),pin.deck_id,36);bound.session_pack_revision=pin.pack_revision;
        for(size_t j=0;j<d.snapshot.size();++j){
            if(!protocol::outbox::values::SameUuid(View(pin.deck_id),View(d.snapshot[j].deck_id)))continue;
            if(!SamePin(pin,d.snapshot[j]))return fail(ESP_ERR_INVALID_STATE);
            selected[i]=j;++selected_packs;const auto& previous=content.packs[j];
            if(previous.requested_content.domain!=request.domain||previous.requested_content.scope_id!=request.scope_id||
               previous.requested_content.content_revision!=request.content_revision||previous.requested_content.sha256!=request.sha256||
               previous.session_pack_revision!=pin.pack_revision||!previous.source.payload_complete||!previous.source.full_sha_verified)return fail(ESP_ERR_INVALID_STATE);
            bound.source=previous.source;bound.entry_count=previous.entry_count;
            if(bound.entry_count==0)return fail(ESP_ERR_INVALID_STATE); // Native traversal excludes empty selected decks.
        }
        if(selected[i]==kUnselected){
            RecoveryPackIndexOwner index;
            error=ReadRecoveryPackOnOwner(request,budget,&index,&bound.source);if(error!=ESP_OK)return fail(error);
            if(!index||!bound.source.payload_complete||!bound.source.full_sha_verified)return fail(ESP_ERR_INVALID_STATE);
            bound.entry_count=index->entry_count;
            // More than one selected deck means the native all-decks scope.
            if(d.snapshot.size()>1&&bound.entry_count!=0)return fail(ESP_ERR_INVALID_STATE);
        }
        if(bound.entry_count>kLimit-total)return fail(ESP_ERR_INVALID_SIZE);
        total+=bound.entry_count;++proof->pack_count;
    }
    if(total==0||selected_packs!=d.snapshot.size())return fail(ESP_ERR_INVALID_STATE);
    const size_t workspace_bytes=total*(sizeof(Entry)+sizeof(uint16_t));
    std::unique_ptr<uint8_t,Free> workspace(static_cast<uint8_t*>(heap_caps_malloc(workspace_bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
    if(!workspace)return fail(ESP_ERR_NO_MEM);
    proof->workspace_bytes=workspace_bytes;auto* rows=reinterpret_cast<Entry*>(workspace.get());
    auto* order=reinterpret_cast<uint16_t*>(workspace.get()+total*sizeof(Entry));size_t at=0;
    for(size_t i=0;i<pins.size();++i){
        proof->failed_pack=i;error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& bound=proof->packs[i];RecoveryPackIndexOwner index;RecoveryPackSourceProof actual;
        error=ReadRecoveryPackOnOwner(bound.requested_content,budget,&index,&actual);if(error!=ESP_OK)return fail(error);
        if(!index||index->entry_count!=bound.entry_count||!SameSource(actual,bound.source))return fail(ESP_ERR_INVALID_STATE);
        for(size_t n=0;n<index->entry_count;++n){
            error=Check(budget);if(error!=ESP_OK)return fail(error);
            auto& row=*new(rows+at) Entry{};const auto& native=index->entries[n];
            row.id=native.id;row.pack=i;row.selected=selected[i];row.eligible=!shuffle;order[at]=at;++at;
            if(shuffle){const auto rank=Rank(View(d.seed),row.id.data());row.rank.hi=rank>>32;row.rank.lo=rank;}
            else{row.sequence.word=native.word;row.sequence.sort_index=native.sort_index;}
            if(row.selected!=kUnselected)++proof->selected_items;
        }
    }
    if(at!=total)return fail(ESP_ERR_INVALID_STATE);
    proof->universe_items=total;
    std::sort(order,order+total,[&](uint16_t a,uint16_t b){return LogicalUuid(rows[a].id.data(),rows[b].id.data())<0;});
    for(size_t i=1;i<total;++i){
        error=Check(budget);if(error!=ESP_OK)return fail(error);
        if(LogicalUuid(rows[order[i-1]].id.data(),rows[order[i]].id.data())==0)return fail(ESP_ERR_INVALID_STATE);
    }
    std::sort(order,order+total,[&](uint16_t a,uint16_t b){return std::strcmp(rows[a].id.data(),rows[b].id.data())<0;});
    mbedtls_sha256_context hash;mbedtls_sha256_init(&hash);int status=mbedtls_sha256_starts(&hash,0);size_t bit=0;
    for(size_t i=0;i<total&&status==0;++i){
        error=Check(budget);if(error!=ESP_OK)break;
        auto& row=rows[order[i]];
        if(shuffle&&!eligibility->scope_deck_id.empty()&&View(pins[row.pack].deck_id)!=View(eligibility->scope_deck_id))continue;
        char id[37];std::memcpy(id,row.id.data(),37);
        if(bit!=0)status=mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>("\n"),1);
        if(status==0)status=mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>(id),36);
        if(shuffle){
            if(bit>=eligibility->mastered_bitmap.size()||(eligibility->mastered_bitmap.data()[bit]!='0'&&eligibility->mastered_bitmap.data()[bit]!='1')){error=ESP_ERR_INVALID_STATE;break;}
            row.eligible=eligibility->mastered_bitmap.data()[bit]=='0';
        }
        ++bit;
    }
    uint8_t digest[32];if(status==0&&error==ESP_OK)status=mbedtls_sha256_finish(&hash,digest);
    mbedtls_sha256_free(&hash);if(error!=ESP_OK)return fail(error);if(status!=0)return fail(ESP_FAIL);
    std::memcpy(proof->item_set_sha256.data(),digest,32);proof->eligibility_items=bit;
    if(shuffle){
        std::array<uint8_t,32> expected;
        if(bit!=eligibility->mastered_bitmap.size()||!Sha(View(eligibility->item_ids_sha256),&expected)||expected!=proof->item_set_sha256)return fail(ESP_ERR_INVALID_STATE);
    }
    size_t kept=0;for(size_t i=0;i<total;++i)if(rows[i].selected!=kUnselected&&rows[i].eligible)order[kept++]=i;
    proof->eligible_selected=kept;
    std::sort(order,order+kept,[&](uint16_t a,uint16_t b){
        const auto& x=rows[a];const auto& y=rows[b];
        if(shuffle){const auto u=Rank(x),v=Rank(y);if(u!=v)return u<v;}
        else{if(x.selected!=y.selected)return x.selected<y.selected;
            if(x.sequence.sort_index!=y.sequence.sort_index)return x.sequence.sort_index<y.sequence.sort_index;
            const int cmp=Word(x.sequence.word.data(),y.sequence.word.data());if(cmp)return cmp<0;}
        return std::strcmp(x.id.data(),y.id.data())<0;
    });
    error=Check(budget);if(error!=ESP_OK)return fail(error);
    if(kept!=descriptor.total_count||descriptor.start_index>=kept||
       d.items.size()!=std::min<size_t>(protocol::word_study_v1::kMaxSessionItems,kept-descriptor.start_index))return fail(ESP_ERR_INVALID_STATE);
    for(size_t i=0;i<d.items.size();++i){
        proof->failed_item=i;error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& row=rows[order[descriptor.start_index+i]];const auto& item=d.items[i];
        if(item.ordinal!=i||View(item.item_id)!=row.id.data()||View(item.deck_id)!=View(pins[row.pack].deck_id))return fail(ESP_ERR_INVALID_STATE);
    }
    error=Check(budget);if(error!=ESP_OK)return fail(error);
    proof->segment_start=descriptor.start_index;proof->segment_items=d.items.size();proof->failed_pack=proof->failed_item=0;
    proof->traversal_complete=true;proof->eligibility_bound=shuffle;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
