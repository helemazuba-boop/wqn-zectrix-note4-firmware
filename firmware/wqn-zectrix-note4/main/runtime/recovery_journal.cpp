#include "runtime/recovery_journal.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>
#include "device_protocol/v3.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_replaying=ATOMIC_FLAG_INIT;
struct ReplayRelease { ~ReplayRelease(){g_replaying.clear(std::memory_order_release);} };
esp_err_t Check(const RecoveryJournalReplayBudget& budget) {
    if(budget.cancelled && budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
uint64_t Number(const uint8_t* p, size_t n) {
    uint64_t result=0; for(size_t i=0;i<n;++i) result|=static_cast<uint64_t>(p[i])<<(i*8); return result;
}
bool Word(RecoveryJournalDomain d) { return d==RecoveryJournalDomain::kWord; }
size_t Size(RecoveryJournalDomain d) { return Word(d)?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes; }
size_t Group(RecoveryJournalGroup g) { return static_cast<size_t>(g); }
size_t RequestOffset(RecoveryJournalDomain d) { return Word(d)?24:30; }
size_t Count(const RecoveryJournalSummary& s,size_t group) { return group==0?s.pending:(group==1?s.acknowledged:s.suspended); }
// Native builders clear the complete record before writing text fields.
bool CanonicalField(const char* text,size_t capacity) {
    const char* end=static_cast<const char*>(std::memchr(text,0,capacity));
    return end && std::all_of(end,text+capacity,[](char c){return c==0;});
}
esp_err_t Validate(RecoveryJournalDomain d,const RecoveryJournalRecord& r) {
    const auto* p=r.raw.data(); const size_t size=Size(d);
    const auto header=CheckRecoveryJournalRecordHeader(d,p,size);
    if(header!=ESP_OK)return header;
    if(r.kind()>3)return ESP_ERR_INVALID_STATE;
    if(r.kind()<1)return ESP_ERR_INVALID_RESPONSE;
    if(r.kind()==1 && (r.session_id(d)[36]!=0 || r.item_id(d)[36]!=0 || r.occurred_at(d)[32]!=0 ||
        r.mode()>(Word(d)?6:1) || r.action()>(Word(d)?5:3) || (Word(d)&&r.next_phase()>1))) return ESP_ERR_INVALID_RESPONSE;
    if(!CanonicalField(r.request_id(d),65)) return ESP_ERR_INVALID_STATE;
    if(r.kind()==1) {
        if(!CanonicalField(r.session_id(d),37) || !CanonicalField(r.item_id(d),37) ||
           !CanonicalField(r.occurred_at(d),33) || r.reason(d)!=0) return ESP_ERR_INVALID_STATE;
    } else {
        const size_t request= RequestOffset(d);
        const bool ack=r.kind()==2;
        // Live stores copy these numeric fields from the paired observation.
        // Native scanning still uses only the request ID to reduce a marker.
        if(ack && (r.reason(d)!=0 || r.action()>(Word(d)?5:3) ||
                   r.mode()>(Word(d)?6:1) || (Word(d)&&r.next_phase()>1) ||
                   r.sequence(d)>protocol::v3::kMaxSafeJsonInteger ||
                   (!Word(d)&&r.next_sequence(d)>protocol::v3::kMaxSafeJsonInteger)))
            return ESP_ERR_INVALID_STATE;
        for(size_t i=7;i<size-4;++i) {
            if(i>=request && i<request+65) continue;
            if(ack && i<request) continue;
            if(!ack && (i==(Word(d)?10:9) || (Word(d)&&i==11))) continue;
            if(p[i]!=0) return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}
constexpr RecoveryJournalGroup kGroups[]={RecoveryJournalGroup::kAcknowledged,RecoveryJournalGroup::kPending,RecoveryJournalGroup::kSuspended};
class ReplayView {
public:
    ReplayView(const RecoveryJournal& journal,const RecoveryJournalAckProjection* projection)
        : journal_(journal), projection_(projection) {}

    bool Valid() const {
        if (!projection_) return true;
        const size_t pending=journal_.summary().pending;
        if (!projection_->appended || projection_->count==0 || pending>projection_->removed_pending.size() ||
            projection_->count>pending || projection_->removed_pending.count()!=projection_->count)
            return false;
        for (size_t slot=pending;slot<projection_->removed_pending.size();++slot)
            if (projection_->removed_pending[slot]) return false;
        return true;
    }

    size_t size(RecoveryJournalGroup group) const {
        const size_t original=Count(journal_.summary(),Group(group));
        return projection_ && group==RecoveryJournalGroup::kAcknowledged ? original+projection_->count : original;
    }

    const RecoveryJournalRecord* at(RecoveryJournalGroup group,size_t index) const {
        if (projection_) {
            if (group==RecoveryJournalGroup::kAcknowledged && index>=journal_.summary().acknowledged)
                return projection_->appended[index-journal_.summary().acknowledged];
            if (group==RecoveryJournalGroup::kPending && projection_->removed_pending[index]) return nullptr;
        }
        return journal_.record(group,index);
    }
private:
    const RecoveryJournal& journal_;
    const RecoveryJournalAckProjection* projection_;
};
bool Sid(const RecoveryJournalRecord& r,RecoveryJournalDomain d,std::string_view sid) {
    return sid==r.session_id(d);
}
template<class Session,class Owner>
esp_err_t Clone(const Session& source,Owner* output) {
    static_assert(std::is_trivially_copyable_v<Session>, "Recovery replay owns fixed native scratch only");
    output->reset(static_cast<Session*>(heap_caps_malloc(sizeof(Session),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
    if(!*output) return ESP_ERR_NO_MEM;
    new(output->get()) Session(source); return ESP_OK;
}
}
esp_err_t CheckRecoveryJournalRecordHeader(RecoveryJournalDomain d,const uint8_t* p,size_t size) {
    if(!p||(d!=RecoveryJournalDomain::kWord&&d!=RecoveryJournalDomain::kNote)||size!=Size(d))
        return ESP_ERR_INVALID_ARG;
    if(Number(p+4,2)>1)return ESP_ERR_INVALID_STATE;
    const uint32_t crc=esp_rom_crc32_le(UINT32_MAX,p,size-4)^UINT32_MAX;
    if(Number(p,4)!=(Word(d)?UINT32_C(0x424f5157):UINT32_C(0x424f4e51)) ||
       Number(p+4,2)!=1 || Number(p+size-4,4)!=crc || p[RequestOffset(d)+64]!=0)
        return ESP_ERR_INVALID_CRC;
    return ESP_OK;
}
esp_err_t ValidateRecoveryCandidateAck(RecoveryJournalDomain d,const RecoveryJournalRecord& row) {
    const auto error=Validate(d,row);
    if(error!=ESP_OK)return error;
    const auto* first=row.raw.data()+7;
    return row.kind()==2 && std::all_of(first,row.raw.data()+RequestOffset(d),[](uint8_t value){return value==0;})
        ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}
esp_err_t CheckRecoveryJournalRecordShape(RecoveryJournalDomain domain,const RecoveryJournalRecord& row) {
    return Validate(domain,row);
}
uint64_t RecoveryJournalRecord::sequence(RecoveryJournalDomain d) const { return Number(raw.data()+(Word(d)?12:10),8); }
uint64_t RecoveryJournalRecord::next_sequence(RecoveryJournalDomain d) const { return Word(d)?sequence(d)+1:Number(raw.data()+18,8); }
uint32_t RecoveryJournalRecord::next_position(RecoveryJournalDomain d) const { return Number(raw.data()+(Word(d)?20:26),4); }
uint16_t RecoveryJournalRecord::reason(RecoveryJournalDomain d) const { return Number(raw.data()+(Word(d)?10:9),Word(d)?2:1); }
const char* RecoveryJournalRecord::request_id(RecoveryJournalDomain d) const { return reinterpret_cast<const char*>(raw.data()+RequestOffset(d)); }
const char* RecoveryJournalRecord::session_id(RecoveryJournalDomain d) const { return request_id(d)+65; }
const char* RecoveryJournalRecord::item_id(RecoveryJournalDomain d) const { return session_id(d)+37; }
const char* RecoveryJournalRecord::occurred_at(RecoveryJournalDomain d) const { return item_id(d)+37; }
RecoveryJournal::~RecoveryJournal() { heap_caps_free(workspace_); }
size_t RecoveryJournal::record_bytes() const { return Size(domain_); }
esp_err_t RecoveryJournal::Fail(esp_err_t e) { complete_=false;return error_=e; }
void RecoveryJournal::Swap(RecoveryJournal& other) noexcept {
    using std::swap;swap(domain_,other.domain_);swap(workspace_,other.workspace_);swap(facts_,other.facts_);
    swap(groups_,other.groups_);swap(reasons_,other.reasons_);swap(capacity_,other.capacity_);swap(facts_size_,other.facts_size_);
    swap(summary_,other.summary_);swap(error_,other.error_);swap(begun_,other.begun_);swap(complete_,other.complete_);
}
esp_err_t RecoveryJournal::Begin(RecoveryJournalDomain d,size_t records) {
    // Explicit new-session boundary; a failed Feed/Finish cannot resume itself.
    RecoveryJournal fresh; fresh.domain_=d;
    if((d!=RecoveryJournalDomain::kWord && d!=RecoveryJournalDomain::kNote) || records>kRecoveryJournalMaxRecords)
        return Fail(ESP_ERR_INVALID_ARG);
    if(records) {
        // Round the fact-area budget to four-byte boundaries for the index
        // tables. The fact objects themselves remain a 206-byte array.
        constexpr size_t stride=(sizeof(RecoveryJournalRecord)+3)&~size_t(3);
        const size_t bytes=records*(stride+3*sizeof(uint32_t)+sizeof(uint16_t));
        fresh.workspace_=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!fresh.workspace_) return Fail(ESP_ERR_NO_MEM);
        // Facts are an array of the actual 206-byte type; indices start at a
        // separately aligned offset. No virtual objects or standard allocator.
        fresh.facts_=static_cast<RecoveryJournalRecord*>(fresh.workspace_);
        auto* at=static_cast<uint8_t*>(fresh.workspace_)+records*stride;
        for(auto& group:fresh.groups_) { group=reinterpret_cast<uint32_t*>(at);at+=records*sizeof(uint32_t); }
        fresh.reasons_=reinterpret_cast<uint16_t*>(at);
    }
    fresh.capacity_=records;fresh.error_=ESP_OK;fresh.begun_=true;Swap(fresh);return ESP_OK;
}
const RecoveryJournalRecord* RecoveryJournal::record(RecoveryJournalGroup g,size_t at) const {
    const size_t group=Group(g);if(group>=groups_.size() || at>=Count(summary_,group)) return nullptr;
    return facts_+groups_[group][at];
}
uint16_t RecoveryJournal::suspend_reason(size_t at) const { return at<summary_.suspended?reasons_[at]:0; }
esp_err_t RecoveryJournal::Feed(const uint8_t* bytes,size_t size) {
    if(error_!=ESP_OK) return error_;
    if(!begun_ || complete_) return Fail(ESP_ERR_INVALID_STATE);
    if(bytes==nullptr || size!=record_bytes() || summary_.records>=capacity_) return Fail(ESP_ERR_INVALID_SIZE);
    RecoveryJournalRecord row{};std::memcpy(row.raw.data(),bytes,size);
    esp_err_t error=Validate(domain_,row);if(error!=ESP_OK) return Fail(error);
    ++summary_.records;
    const auto find=[&](size_t group) {
        size_t i=0;while(i<Count(summary_,group) && std::strcmp(record(static_cast<RecoveryJournalGroup>(group),i)->request_id(domain_),row.request_id(domain_))!=0)++i;return i;
    };
    const size_t pending=find(0);
    if(row.kind()==1) {
        if(pending==summary_.pending) {
            // Each stored observation consumes a distinct source row, hence
            // facts_size cannot exceed declared_records even with duplicates.
            if(facts_size_>=capacity_) return Fail(ESP_ERR_INVALID_SIZE);
            new(facts_+facts_size_) RecoveryJournalRecord(row);
            groups_[0][summary_.pending++]=facts_size_++;
        } else if(std::memcmp(record(RecoveryJournalGroup::kPending,pending)->raw.data(),bytes,size)!=0) return Fail(ESP_ERR_INVALID_STATE);
    } else {
        const bool ack=row.kind()==2;const size_t group=ack?1:2;
        size_t& count=ack?summary_.acknowledged:summary_.suspended;
        if(ack)++summary_.acknowledgements;else ++summary_.suspensions;
        const size_t existing=find(group);
        if(pending<summary_.pending) {
            if(existing==count) {
                groups_[group][count]=groups_[0][pending];
                if(!ack)reasons_[count]=row.reason(domain_);
                ++count;
            }
            for(size_t i=pending+1;i<summary_.pending;++i)groups_[0][i-1]=groups_[0][i];
            --summary_.pending;
        } else if(existing==count) {
            if(ack)++summary_.orphan_acknowledgements;else ++summary_.orphan_suspensions;
        }
    }
    return ESP_OK;
}
esp_err_t RecoveryJournal::Finish() {
    if(error_!=ESP_OK)return error_;
    if(!begun_ || complete_ || summary_.records!=capacity_)return Fail(ESP_ERR_INVALID_STATE);
    if(summary_.pending+summary_.suspended>(Word(domain_)?kWordObservationOutboxCapacity:kNoteObservationOutboxCapacity))return Fail(ESP_ERR_INVALID_SIZE);
    complete_=true;return ESP_OK;
}
esp_err_t ReplayRecoveryWordJournal(const RecoveryJournal& journal,const BoundedWordSession& source,
    const RecoveryJournalReplayBudget& budget,BoundedWordSessionOwner* output,RecoveryJournalReplayProof* proof,
    const RecoveryJournalAckProjection* projection) {
    if(!output || !proof)return ESP_ERR_INVALID_ARG;
    if(g_replaying.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    ReplayRelease release;const auto retained_budget=budget;
    *proof={};const auto fail=[&](esp_err_t e){proof->changed=false;return proof->error=e;};
    if(retained_budget.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG);
    auto stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);
    if(!journal.complete() || journal.domain()!=RecoveryJournalDomain::kWord ||
       !source.remote.items.complete())return fail(ESP_ERR_INVALID_STATE);
    const ReplayView view(journal,projection);
    if(!view.Valid())return fail(ESP_ERR_INVALID_ARG);
    BoundedWordSessionOwner parsed;auto e=Clone(source,&parsed);if(e!=ESP_OK)return fail(e);
    auto& s=*parsed;const auto sid=storage_codec::View(s.remote.session_id);
    for(auto group:kGroups) {
        const size_t count=view.size(group);
        for(size_t i=0;i<count;++i) {
            if((i&63U)==0){stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);}
            const auto* entry=view.at(group,i);if(!entry)continue;
            const auto& row=*entry;
            if(row.mode()!=static_cast<uint8_t>(s.remote.mode) || !Sid(row,journal.domain(),sid) || row.sequence(journal.domain())<s.remote.next_sequence)continue;
            const uint32_t ordinal=row.next_position(journal.domain());
            size_t position=0;while(position<s.remote.items.size() && s.remote.items[position].ordinal!=ordinal)++position;
            if(position==s.remote.items.size() && (s.remote.items.empty()?ordinal!=0:static_cast<uint64_t>(ordinal)!=s.remote.items[s.remote.items.size()-1].ordinal+1))continue;
            if(row.sequence(journal.domain())==UINT64_MAX)return fail(ESP_ERR_INVALID_STATE);
            s.position=position;s.phase=static_cast<WordPresentationPhase>(row.next_phase());
            s.remote.next_sequence=row.sequence(journal.domain())+1;
            if((s.remote.mode==protocol::word_study_v1::Mode::kSequential || s.remote.mode==protocol::word_study_v1::Mode::kShuffle) && s.position==s.remote.items.size() && !s.remote.has_more)s.active=s.paused=false;
            proof->changed=true;
        }
    }
    for(auto group:kGroups)for(size_t i=0;i<view.size(group);++i) {
        if((i&63U)==0){stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);}
        const auto* entry=view.at(group,i);if(!entry)continue;
        const auto& row=*entry;
        if(row.mode()==static_cast<uint8_t>(s.remote.mode) && Sid(row,journal.domain(),sid) && row.sequence(journal.domain())>=s.remote.next_sequence)return fail(ESP_ERR_INVALID_STATE);
    }
    stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);
    *output=std::move(parsed);proof->all_groups_covered=proof->native_replay_complete=true;return proof->error=ESP_OK;
}
esp_err_t ReplayRecoveryNoteJournal(const RecoveryJournal& journal,const BoundedNoteSession& source,
    const RecoveryJournalReplayBudget& budget,BoundedNoteSessionOwner* output,RecoveryJournalReplayProof* proof,
    const RecoveryJournalAckProjection* projection) {
    if(!output || !proof)return ESP_ERR_INVALID_ARG;
    if(g_replaying.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    ReplayRelease release;const auto retained_budget=budget;
    *proof={};const auto fail=[&](esp_err_t e){proof->changed=false;return proof->error=e;};
    if(retained_budget.deadline_us<=0)return fail(ESP_ERR_INVALID_ARG);
    auto stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);
    if(!journal.complete() || journal.domain()!=RecoveryJournalDomain::kNote || !source.remote.items.complete())return fail(ESP_ERR_INVALID_STATE);
    const ReplayView view(journal,projection);
    if(!view.Valid())return fail(ESP_ERR_INVALID_ARG);
    BoundedNoteSessionOwner parsed;auto e=Clone(source,&parsed);if(e!=ESP_OK)return fail(e);
    auto& s=*parsed;const auto sid=storage_codec::View(s.remote.session_id);
    for(auto group:kGroups)for(size_t i=0;i<view.size(group);++i) {
        if((i&63U)==0){stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);}
        const auto* entry=view.at(group,i);if(!entry)continue;
        const auto& row=*entry;
        if(!Sid(row,journal.domain(),sid) || row.sequence(journal.domain())<s.remote.next_sequence)continue;
        if(row.sequence(journal.domain())==UINT64_MAX)return fail(ESP_ERR_INVALID_STATE);
        s.remote.next_sequence=row.sequence(journal.domain())+1;
        if(row.next_position(journal.domain())<=s.remote.items.size())s.position=row.next_position(journal.domain());
        proof->changed=true;
    }
    for(auto& item:s.remote.items) {
        const RecoveryJournalRecord* latest=nullptr;
        for(auto group:kGroups)for(size_t i=0;i<view.size(group);++i) {
            if((i&63U)==0){stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);}
            const auto* entry=view.at(group,i);if(!entry)continue;
            const auto& row=*entry;
            if(row.action()==static_cast<uint8_t>(protocol::note_study_v1::ObservationAction::kOpened) && Sid(row,journal.domain(),sid) &&
               std::strcmp(item.item_id,row.item_id(journal.domain()))==0 && (!latest || row.sequence(journal.domain())>latest->sequence(journal.domain())))latest=&row;
        }
        if(latest && std::strcmp(item.last_opened_at,latest->occurred_at(journal.domain()))!=0) {
            std::memcpy(item.last_opened_at,latest->occurred_at(journal.domain()),sizeof(item.last_opened_at));proof->changed=true;
        }
    }
    stop=Check(retained_budget);if(stop!=ESP_OK)return fail(stop);
    *output=std::move(parsed);proof->all_groups_covered=proof->native_replay_complete=true;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
