#include "runtime/recovery_descriptor_binding.h"
#include <atomic>
#include <cstring>
#include <new>
#include "esp_timer.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_binding=ATOMIC_FLAG_INIT;
struct Release {~Release(){g_binding.clear(std::memory_order_release);}};
template<class T> std::string_view View(const T& v){return storage_codec::View(v);}
esp_err_t Check(const RecoveryJournalReplayBudget& b){
    if(b.cancelled&&b.cancelled(b.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=b.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
bool Cursor(std::string_view text,uint32_t expected){
    if(text.empty()||text.size()>3||(text.size()>1&&text[0]=='0'))return false;
    uint32_t value=0;for(char c:text){if(c<'0'||c>'9')return false;value=value*10+c-'0';}
    return value==expected;
}
}
esp_err_t BindRecoveryWordDescriptor(const BoundedWordSession& source,const BoundedWordDescriptor& descriptor,
    const RecoveryJournalReplayBudget& input,BoundedWordSessionOwner* output,RecoveryDescriptorBindingProof* proof)
{
    if(!output||!proof)return ESP_ERR_INVALID_ARG;
    if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto budget=input;*proof={};
    const auto fail=[&](esp_err_t error){proof->descriptor_bound=false;return proof->error=error;};
    if(budget.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG);
    auto error=Check(budget);if(error!=ESP_OK)return fail(error);
    // Validate BEFORE replacing the window so descriptor material cannot hide
    // an invalid source shape, counter, scope or duplicate/UUID alias.
    error=ValidateRecoveryWordSessionPolicy(source,budget);if(error!=ESP_OK)return fail(error);
    error=ValidateBoundedWordDescriptor(descriptor);if(error!=ESP_OK)return fail(error);
    error=ValidateRecoveryWordSessionPolicy(descriptor,budget);if(error!=ESP_OK)return fail(error);
    const auto& r=source.remote;const auto& d=descriptor.remote;
    if(source.deck_scope_generation!=descriptor.deck_scope_generation||source.start_index!=descriptor.start_index||
       View(r.session_id)!=View(d.session_id)||r.mode!=d.mode||r.purpose!=d.purpose||r.ordering!=d.ordering||
       View(r.seed)!=View(d.seed)||r.include_mastered!=d.include_mastered||r.optional_count!=d.optional_count||
       r.progress_revision!=d.progress_revision||r.deck_ids.size()!=d.deck_ids.size()||r.snapshot.size()!=d.snapshot.size())
        return fail(ESP_ERR_INVALID_STATE);
    for(size_t i=0;i<d.deck_ids.size();++i){
        error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& a=r.snapshot[i];const auto& b=d.snapshot[i];
        if(View(r.deck_ids[i].value)!=View(d.deck_ids[i].value)||View(a.deck_id)!=View(b.deck_id)||
           a.content_revision!=b.content_revision||a.pack_revision!=b.pack_revision||View(a.sha256)!=View(b.sha256))
            return fail(ESP_ERR_INVALID_STATE);
    }
    if(r.items.empty()||r.items.size()>protocol::word_study_v1::kCandidateWindowSize)return fail(ESP_ERR_INVALID_STATE);
    const uint64_t first=r.items[0].ordinal,end=first+r.items.size();
    if(first>=d.items.size()||end>d.items.size()||!Cursor(View(r.cursor),end)||r.has_more!=(end<d.items.size()))
        return fail(ESP_ERR_INVALID_STATE);
    for(size_t i=0;i<r.items.size();++i){
        error=Check(budget);if(error!=ESP_OK)return fail(error);
        const auto& a=r.items[i];const auto& b=d.items[first+i];
        if(a.ordinal!=b.ordinal||View(a.item_id)!=View(b.item_id)||View(a.deck_id)!=View(b.deck_id))
            return fail(ESP_ERR_INVALID_STATE);
    }
    auto* raw=static_cast<BoundedWordSession*>(heap_caps_malloc(sizeof(BoundedWordSession),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!raw)return fail(ESP_ERR_NO_MEM);
    BoundedWordSessionOwner candidate(new(raw) BoundedWordSession(source));
    candidate->remote.items=d.items;
    candidate->position=first+source.position;
    candidate->remote.cursor.assign("",0);candidate->remote.has_more=false;
    error=Check(budget);if(error!=ESP_OK)return fail(error);
    proof->window_first=first;proof->window_items=r.items.size();proof->segment_items=d.items.size();
    proof->segment_position=candidate->position;proof->start_index=source.start_index;proof->total_count=descriptor.total_count;
    *output=std::move(candidate);proof->descriptor_bound=true;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
