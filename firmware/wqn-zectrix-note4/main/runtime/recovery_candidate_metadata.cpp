#include "runtime/recovery_candidate_metadata.h"

#include <algorithm>
#include <charconv>
#include <initializer_list>

#include "device_protocol/json_depth_guard.h"
#include "device_protocol/json_syntax_probe.h"
#include "device_protocol/json_wire_lexemes.h"
#include "device_protocol/receipt_values.h"
#include "esp_timer.h"

namespace wqn::runtime {
namespace {
using std::string_view;
using protocol::outbox::values::RequestId;

bool ValidJson(string_view text)
{
    return std::all_of(text.begin(),text.end(),[](unsigned char c) {
        return c=='\t' || c=='\r' || c=='\n' || (c>=32 && c<127);
    }) && protocol::JsonInputWithinLimits(text.data(),text.size(),8) &&
        protocol::StrictJsonLexemes(text) && protocol::JsonSyntaxProbe(text).Complete();
}

void Trim(string_view& text)
{
    const auto first=text.find_first_not_of(" \t\n\r");
    if (first==string_view::npos) text={};
    else text.remove_prefix(first);
}

// Value boundaries are only read after the complete document passed the
// existing syntax guard. Slice values in place, including large ID arrays.
string_view Take(string_view& text)
{
    Trim(text);
    if (text.empty()) return {};
    size_t end=0, depth=0;
    bool quoted=false;
    for (;end<text.size();++end) {
        const char c=text[end];
        if (quoted) {
            if (c=='\\') ++end;
            else if (c=='"') quoted=false;
        } else {
            if (c=='"') quoted=true;
            else if (c=='{' || c=='[') ++depth;
            else if (c=='}' || c==']') {
                if (depth==0) break;
                --depth;
            } else if (depth==0 && (c==',' || c==':' || c==' ' || c=='\t' || c=='\r' || c=='\n')) break;
        }
    }
    const auto value=text.substr(0,end);
    text.remove_prefix(end);
    Trim(text);
    return value;
}

string_view Plain(string_view value)
{
    if (value.size()<2 || value.front()!='"' || value.back()!='"') return {};
    value.remove_prefix(1);
    value.remove_suffix(1);
    return value.find('\\')==string_view::npos ? value : string_view{};
}

struct Field {
    string_view key;
    string_view* value;
    bool optional=false;
};

bool Object(string_view raw,std::initializer_list<Field> fields)
{
    Trim(raw);
    if (raw.empty() || raw.front()!='{') return false;
    raw.remove_prefix(1);
    uint32_t found=0;
    while (true) {
        Trim(raw);
        if (raw.front()=='}') break;
        const auto key=Plain(Take(raw));
        const auto* field=std::find_if(fields.begin(),fields.end(),[&](const auto& candidate) {
            return candidate.key==key;
        });
        if (field==fields.end()) return false;
        const uint32_t mask=uint32_t{1}<<(field-fields.begin());
        if ((found&mask)!=0) return false;
        found|=mask;
        raw.remove_prefix(1); // colon checked by syntax guard
        const auto value=Take(raw);
        if (field->value) *field->value=value;
        if (raw.front()=='}') break;
        raw.remove_prefix(1); // comma
    }
    for (auto* field=fields.begin();field!=fields.end();++field)
        if (!field->optional && (found&(uint32_t{1}<<(field-fields.begin())))==0) return false;
    return true;
}

bool Unsigned(string_view raw,uint64_t* value)
{
    if (raw.empty()) return false;
    const auto stop=raw.data()+raw.size();
    const auto result=std::from_chars(raw.data(),stop,*value);
    return result.ec==std::errc{} && result.ptr==stop;
}

bool Pin(string_view raw,std::array<uint8_t,32>* pin)
{
    const auto value=Plain(raw);
    if (value.size()!=pin->size()*2) return false;
    const auto nibble=[](char c) { return c>='0' && c<='9' ? c-'0' : c>='a' && c<='f' ? c-'a'+10 : -1; };
    for (size_t i=0;i<pin->size();++i) {
        const auto high=nibble(value[i*2]),low=nibble(value[i*2+1]);
        if (high<0 || low<0) return false;
        (*pin)[i]=static_cast<uint8_t>(16*high+low);
    }
    return std::any_of(pin->begin(),pin->end(),[](uint8_t b){return b!=0;});
}

bool PinEquals(string_view raw,const std::array<uint8_t,32>& pin)
{
    std::array<uint8_t,32> claimed;
    return Pin(raw,&claimed) && claimed==pin;
}

bool BindsSource(string_view name,string_view sha,const RecoverySessionSourceProof& source)
{
    const auto& file=source.selected;
    return source.source_bytes_decoded && file.bytes_read && file.read_error==ESP_OK &&
        file.decode_error==ESP_OK && Plain(name)==file.basename.data() && PinEquals(sha,file.sha256);
}

bool IsObject(string_view raw) { return !raw.empty() && raw.front()=='{'; }

bool File(string_view raw,RecoveryCandidateRole role,uint8_t slot,RecoveryCandidateFile* file)
{
    string_view bytes,sha;
    file->role=role;
    file->checkpoint=slot;
    return Object(raw,{{"bytes",&bytes},{"sha256",&sha}}) &&
        Unsigned(bytes,&file->bytes) && file->bytes!=0 && Pin(sha,&file->sha256);
}

constexpr std::array<string_view,kRecoveryCandidateReviewSessions> kCheckpointNames{
    "checkpoint-00.v1","checkpoint-01.v1","checkpoint-02.v1","checkpoint-03.v1",
    "checkpoint-04.v1","checkpoint-05.v1","checkpoint-06.v1",
};

bool Counts(string_view raw,size_t pending,size_t acknowledged,size_t suspended,size_t records)
{
    string_view p,a,s,r;
    uint64_t actual=0;
    return Object(raw,{{"pending",&p},{"acknowledged",&a},{"suspended",&s},{"records",&r}}) &&
        Unsigned(p,&actual) && actual==pending && Unsigned(a,&actual) && actual==acknowledged &&
        Unsigned(s,&actual) && actual==suspended && Unsigned(r,&actual) && actual==records;
}

bool Nvs(string_view raw,const RecoveryNativeState& original,string_view session)
{
    string_view usable,mode,sid,generation,overlay,paused;
    uint64_t value=0;
    if (!original.checkpoint_word_source || !original.word_context.pause_and_generation_complete ||
        !Object(raw,{{"usable",&usable},{"mode",&mode},{"session_id",&sid},
            {"committed_scope_generation_decimal",&generation},{"overlay_present",&overlay},{"paused",&paused},
            {"source_binding",nullptr},{"nvs_key",nullptr},{"pause_source",nullptr},
            {"observed_cursor_session_id",nullptr,true},{"legacy_source",nullptr,true}})) return false;
    const bool has_overlay=original.word_context.overlay_present;
    return usable=="true" && Plain(sid)==session && Unsigned(mode,&value) && value==original.session_mode &&
        Unsigned(Plain(generation),&value) && value==original.checkpoint_word_source->deck_scope_generation &&
        overlay==(has_overlay ? "true" : "false") &&
        paused==(has_overlay ? (original.word_context.paused ? "true" : "false") : "null");
}

esp_err_t Check(const RecoveryCandidateBudget& budget)
{
    if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()<budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t Ids(string_view raw,size_t count,const RecoveryCandidateBudget& budget,std::array<uint8_t,32>* digest)
{
    if (raw.empty() || raw.front()!='[') return ESP_ERR_INVALID_RESPONSE;
    raw.remove_prefix(1);
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    auto error=mbedtls_sha256_starts(&hash,0)==0 ? Check(budget) : ESP_FAIL;
    constexpr uint8_t separator='\n';
    for (size_t i=0;error==ESP_OK && i<count;++i) {
        const auto id=Plain(Take(raw));
        if (!RequestId(id) || raw.empty() || raw.front()!=(i+1==count ? ']' : ',')) {
            error=ESP_ERR_INVALID_RESPONSE;
        } else if (mbedtls_sha256_update(&hash,reinterpret_cast<const uint8_t*>(id.data()),id.size())!=0 ||
            mbedtls_sha256_update(&hash,&separator,1)!=0) {
            error=ESP_FAIL;
        } else if ((i&63)==0) {
            error=Check(budget);
        }
        if (error==ESP_OK) raw.remove_prefix(1);
    }
    if (error==ESP_OK && mbedtls_sha256_finish(&hash,digest->data())!=0) error=ESP_FAIL;
    mbedtls_sha256_free(&hash);
    return error;
}
} // namespace

esp_err_t RecoveryCandidateMetadata::ReadManifest(string_view raw,RecoveryJournalDomain domain,
    RecoveryCandidateReviewSlot slot)
{
    if (!slot.Valid() || (slot.count>1 && domain!=RecoveryJournalDomain::kWord)) return ESP_ERR_INVALID_ARG;
    slot_=slot;
    // Bundle-level host attestations are informational. The original binds
    // below through its independently observed paths, hashes and size.
    string_view format,kind,files,proposals,ready,authority,retained,nvs,source,evidence,plan,build,blockers,scope;
    if (!ValidJson(raw) ||
        !Object(raw,{{"format",&format},{"domain",&kind},{"files",&files},{"proposed_operations",&proposals},
            {"installation_ready",&ready},{"repair_authorized",&authority},{"source_bytes_retained",&retained},
            {"source_manifest_sha256",&source},{"evidence_manifest_sha256",&evidence},{"plan_sha256",&plan},
            {"native_build",&build},{"blocking_preconditions",&blockers},{"scope",&scope},{"nvs_context",&nvs,true}}))
        return ESP_ERR_INVALID_RESPONSE;
    const bool word=domain==RecoveryJournalDomain::kWord;
    with_nvs_=Plain(format)=="wqn-outbox-native-candidate-v2";
    uint64_t count=0;
    std::array<uint8_t,32> pin;
    if ((!with_nvs_ && Plain(format)!="wqn-outbox-native-candidate-v1") ||
        (with_nvs_ ? (!word || !IsObject(nvs)) : !nvs.empty()) ||
        Plain(kind)!=(word ? "word" : "note") || ready!="false" || authority!="false" || retained!="true" ||
        !Pin(source,&pin) || !Pin(evidence,&pin) || !Pin(plan,&pin) || !IsObject(build) ||
        blockers.front()!='[' || Plain(scope).empty() || !Unsigned(proposals,&count) || count==0 ||
        count>(word ? kWordObservationOutboxCapacity : kNoteObservationOutboxCapacity))
        return ESP_ERR_INVALID_RESPONSE;
    string_view proof,journal;
    std::array<string_view,kRecoveryCandidateReviewSessions> checkpoints{};
    if (!Object(files,{{"proof.json",&proof},{"journal.v1",&journal},
            {kCheckpointNames[0],&checkpoints[0]}, {kCheckpointNames[1],&checkpoints[1],true},
            {kCheckpointNames[2],&checkpoints[2],true}, {kCheckpointNames[3],&checkpoints[3],true},
            {kCheckpointNames[4],&checkpoints[4],true}, {kCheckpointNames[5],&checkpoints[5],true},
            {kCheckpointNames[6],&checkpoints[6],true}}) ||
        !File(proof,RecoveryCandidateRole::kProof,0,&files_[0]) ||
        !File(journal,RecoveryCandidateRole::kJournal,0,&files_[1])) return ESP_ERR_INVALID_RESPONSE;
    for (uint8_t i=0;i<checkpoints.size();++i) {
        if (i<slot.count ? !File(checkpoints[i],RecoveryCandidateRole::kCheckpoint,i,&files_[i+2]) :
            !checkpoints[i].empty()) return ESP_ERR_INVALID_RESPONSE;
    }
    proposals_=static_cast<size_t>(count);
    return ESP_OK;
}

esp_err_t RecoveryCandidateMetadata::ReadProof(string_view raw,const RecoveryNativeState& original,
    string_view session,const RecoveryCandidateBudget& budget)
{
    string_view sessions,source,sha,build;
    const auto& journal=original.journal_source.selected;
    const auto& saved=original.session_source.selected;
    if (!ValidJson(raw) || !Object(raw,{{"sessions",&sessions},{"source_journal",&source},
            {"source_journal_sha256",&sha},{"native_build",&build}}) || !IsObject(build) ||
        Plain(source)!=journal.basename.data() || !PinEquals(sha,journal.sha256) ||
        sessions.front()!='[' || proposals_>original.journal.summary().pending)
        return ESP_ERR_INVALID_RESPONSE;
    sessions.remove_prefix(1);
    string_view entry;
    for (uint8_t i=0;i<slot_.count;++i) {
        const auto row=Take(sessions);
        if (!IsObject(row) || sessions.empty() || sessions.front()!=(i+1==slot_.count ? ']' : ','))
            return ESP_ERR_INVALID_RESPONSE;
        sessions.remove_prefix(1);
        if (i==slot_.index) entry=row;
    }
    string_view source_session,session_sha,checkpoint,ids,native,nvs;
    string_view descriptor,descriptor_sha,eligibility,eligibility_sha;
    if (!Object(entry,{{"source_session",&source_session},{"source_session_sha256",&session_sha},
            {"candidate_session",&checkpoint},{"request_ids",&ids},{"native",&native},{"nvs_session_context",&nvs,true},
            {"source_descriptor",&descriptor,true},{"source_descriptor_sha256",&descriptor_sha,true},
            {"source_eligibility",&eligibility,true},{"source_eligibility_sha256",&eligibility_sha,true}}) ||
        Plain(source_session)!=saved.basename.data() || !PinEquals(session_sha,saved.sha256) ||
        Plain(checkpoint)!=kCheckpointNames[slot_.index] || (with_nvs_ ? !Nvs(nvs,original,session) : !nvs.empty()))
        return ESP_ERR_INVALID_RESPONSE;
    if (!descriptor.empty() || !descriptor_sha.empty()) {
        if (!original.descriptor_binding.descriptor_bound || !original.word_traversal.traversal_complete ||
            !BindsSource(descriptor,descriptor_sha,original.descriptor_source)) return ESP_ERR_INVALID_RESPONSE;
        descriptor_bound_=true;
    }
    if (!eligibility.empty() || !eligibility_sha.empty()) {
        if (!descriptor_bound_ || !original.word_traversal.eligibility_bound ||
            !BindsSource(eligibility,eligibility_sha,original.eligibility_source)) return ESP_ERR_INVALID_RESPONSE;
        eligibility_bound_=true;
    }
    string_view id,mode,total,matching,prefix,position,next,reload,invariant,before,after,pause,checkpoint_pause;
    uint64_t found=0, selected=0;
    const auto& rows=original.journal.summary();
    if (!Object(native,{{"session_id",&id},{"mode",&mode},{"proposals",&total},{"matching_proposals",&matching},
            {"prefix_bytes",&prefix},{"position",&position},{"checkpoint_next_sequence",&next},
            {"native_reload_verified",&reload},{"replay_partition_invariant",&invariant},{"source",&before},
            {"candidate",&after},{"pause_overlay_applied",&pause,true},{"checkpoint_paused",&checkpoint_pause,true}}) ||
        Plain(id)!=session || reload!="true" || invariant!="true" ||
        !Unsigned(mode,&found) || found!=original.session_mode ||
        !Unsigned(total,&found) || found!=proposals_ || !Unsigned(matching,&selected) || selected==0 || selected>proposals_ ||
        !Unsigned(prefix,&found) || found!=journal.size ||
        !Unsigned(next,&next_sequence_) || !Unsigned(position,&position_) ||
        !Counts(before,rows.pending,rows.acknowledged,rows.suspended,rows.records) ||
        !Counts(after,rows.pending-proposals_,rows.acknowledged+proposals_,rows.suspended,rows.records+proposals_))
        return ESP_ERR_INVALID_RESPONSE;
    const bool has_overlay=with_nvs_ && original.word_context.overlay_present;
    if (has_overlay ? (pause!="true" || checkpoint_pause!=(original.word_context.paused ? "true" : "false"))
        : (!pause.empty() || !checkpoint_pause.empty())) return ESP_ERR_INVALID_RESPONSE;
    matching_=static_cast<size_t>(selected);
    return Ids(ids,matching_,budget,&ordered_ids_);
}

bool RecoveryCandidateMetadata::MatchesFile(const RecoveryCandidateFile& actual) const
{
    const auto index=actual.role==RecoveryCandidateRole::kCheckpoint ?
        size_t{2}+actual.checkpoint : static_cast<size_t>(actual.role)-2;
    return index<2U+slot_.count && files_[index].checkpoint==actual.checkpoint && files_[index].role==actual.role &&
        files_[index].bytes==actual.bytes && files_[index].sha256==actual.sha256;
}

bool RecoveryCandidateMetadata::MatchesJournal(const std::array<uint8_t,32>& ordered_ids,size_t selected,size_t total) const
{
    return total==proposals_ && selected==matching_ && ordered_ids==ordered_ids_;
}

bool RecoveryCandidateMetadata::MatchesCheckpoint(const RecoveryNativeState& original,
    const RecoveryCandidateCheckpointProof& native) const
{
    const bool shuffle=original.domain==RecoveryJournalDomain::kWord &&
        original.session_mode==static_cast<uint8_t>(protocol::word_study_v1::Mode::kShuffle);
    if (native.relocated && (!descriptor_bound_ || (shuffle && !eligibility_bound_))) return false;
    return native.next_sequence==next_sequence_ && native.position==position_;
}
} // namespace wqn::runtime
