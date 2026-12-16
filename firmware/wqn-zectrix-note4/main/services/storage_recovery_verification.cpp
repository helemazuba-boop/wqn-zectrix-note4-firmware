#include "services/storage_recovery_verification.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include "device_protocol/receipt_values.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "runtime/recovery_native_state.h"
#include "runtime/recovery_candidate_journal.h"
#include "runtime/recovery_install_plan.h"
#include "runtime/recovery_install_evidence.h"
#include "services/storage_recovery_history.h"
#include "services/storage_service.h"

namespace wqn::services {
namespace {
using namespace runtime;
using namespace protocol::outbox;
namespace word = protocol::word_study_v1;
namespace note = protocol::note_study_v1;
using namespace std::literals::string_view_literals;

constexpr int64_t kRoundBudgetUs = 90LL * 1000000;
std::atomic_flag g_verifying = ATOMIC_FLAG_INIT;
struct Release {
    ~Release() { g_verifying.clear(std::memory_order_release); }
};

template <class Text>
std::string_view View(const Text& text) {
    return {text.data(),strnlen(text.data(),text.size())};
}
template <size_t N>
std::string_view View(const char (&text)[N]) {
    return {text,strnlen(text,N)};
}
template <class Bytes>
bool Present(const Bytes& bytes) {
    return std::any_of(bytes.begin(),bytes.end(),[](uint8_t b){return b!=0;});
}
bool HexMatches(std::string_view text,const std::array<uint8_t,32>& bytes) {
    constexpr char digits[]="0123456789abcdef";
    if(text.size()!=2*bytes.size())return false;
    for(size_t i=0;i<bytes.size();++i)
        if(text[2*i]!=digits[bytes[i]>>4]||text[2*i+1]!=digits[bytes[i]&15])return false;
    return true;
}

class Digest {
public:
    explicit Digest(std::string_view tag) {
        mbedtls_sha256_init(&context_);
        error_ = mbedtls_sha256_starts(&context_, 0);
        Add(tag.data(), tag.size());
    }
    ~Digest() { mbedtls_sha256_free(&context_); }
    Digest(const Digest&) = delete;
    Digest& operator=(const Digest&) = delete;

    void Add(const void* bytes, size_t size) {
        if (error_ == 0) error_ = mbedtls_sha256_update(
            &context_, static_cast<const uint8_t*>(bytes), size);
    }
    template<class T, size_t N>
    void Add(const std::array<T,N>& bytes) {
        static_assert(sizeof(T)==1);
        Add(bytes.data(), bytes.size());
    }
    void Byte(uint8_t value) { Add(&value, 1); }
    bool Finish(std::array<uint8_t,32>* value) {
        return error_ == 0 && mbedtls_sha256_finish(&context_, value->data()) == 0;
    }
private:
    mbedtls_sha256_context context_;
    int error_;
};

struct InstallTarget {
    const char* name = nullptr;  // Fixed by the native storage codec.
    StorageEvidenceFilePin before;
    RecoveryCandidateFile after;
};

struct InstallSessionPins {
    InstallTarget journal, checkpoint;
};

class PlanWriter {
public:
    void Add(const void* bytes, size_t count) {
        if (count > plan.wire.size()-plan.bytes) {
            overflow = true;
            return;
        }
        std::memcpy(plan.wire.data()+plan.bytes,bytes,count);
        plan.bytes += count;
    }
    template<class T, size_t N>
    void Add(const std::array<T,N>& bytes) {
        static_assert(sizeof(T)==1);
        Add(bytes.data(),bytes.size());
    }
    void Byte(uint8_t value) { Add(&value,1); }
    void Size(uint32_t value) {
        for (unsigned byte=0; byte<4; ++byte) Byte(static_cast<uint8_t>(value >> (byte*8)));
    }
    bool Finish() {
        return !overflow && mbedtls_sha256(plan.wire.data(),plan.bytes,plan.sha256.data(),0)==0;
    }
    RecoveryInstallPlan plan;
private:
    bool overflow = false;
};

bool PinInstallTarget(const char* path, const RecoverySessionSourceObservation& prior,
    const RecoveryCandidateFile& candidate, RecoveryCandidateRole role, uint8_t slot,
    InstallTarget* target)
{
    constexpr std::string_view prefix = "/storage/";
    if (!path || std::string_view(path).substr(0,prefix.size()) != prefix ||
        View(prior.basename) != path+prefix.size() || !prior.checked ||
        candidate.role != role || candidate.checkpoint != slot ||
        candidate.bytes == 0 || candidate.bytes > kRecoveryCandidateMaxFileBytes ||
        !Present(candidate.sha256)) return false;
    if (prior.absent) {
        if (prior.read_error != ESP_ERR_NOT_FOUND || prior.bytes_read || prior.size != 0 ||
            Present(prior.sha256)) return false;
    } else if (prior.read_error != ESP_OK || !prior.bytes_read ||
        prior.size > kRecoveryCandidateMaxFileBytes || !Present(prior.sha256)) {
        return false;
    }
    *target = {path+prefix.size(),
        {prior.sha256, prior.size, prior.absent ? StorageEvidenceFilePresence::kAbsent :
                                                 StorageEvidenceFilePresence::kPresent}, candidate};
    return true;
}

bool SameJournalTarget(const InstallTarget& first, const InstallTarget& next)
{
    return std::string_view(first.name) == next.name &&
        first.before.presence == next.before.presence && first.before.bytes == next.before.bytes &&
        first.before.sha256 == next.before.sha256 &&
        first.after.bytes == next.after.bytes && first.after.sha256 == next.after.sha256;
}

void HashTarget(PlanWriter& hash, const InstallTarget& target)
{
    const auto name_bytes = std::strlen(target.name);
    hash.Byte(static_cast<uint8_t>(name_bytes));
    hash.Add(target.name, name_bytes);
    hash.Byte(static_cast<uint8_t>(target.after.role));
    hash.Byte(static_cast<uint8_t>(target.after.checkpoint));
    // Rollback restores the exact primary bytes or its proven absence.
    hash.Byte(target.before.presence == StorageEvidenceFilePresence::kPresent);
    hash.Size(target.before.bytes);
    hash.Add(target.before.sha256);
    hash.Size(static_cast<uint32_t>(target.after.bytes));
    hash.Add(target.after.sha256);
}

esp_err_t MakeInstallPlan(const StorageRecoveryExportResult& exported,
    const RecoveryCandidateStage& stage, const InstallSessionPins* pins,
    uint8_t sessions, StorageRecoveryVerificationResult* result, RecoveryInstallPlan* material)
{
    if (sessions==0 || !Present(stage.candidate.manifest_sha256) || !Present(stage.wire_sha256) ||
        !Present(exported.transcript_sha256) || stage.wire_bytes < kRecoveryCandidateMinWireBytes ||
        stage.wire_bytes > kRecoveryCandidateMaxWireBytes) return ESP_ERR_INVALID_STATE;
    for (uint8_t i=1; i<sessions; ++i) {
        if (!SameJournalTarget(pins[0].journal, pins[i].journal)) return ESP_ERR_INVALID_STATE;
    }
    PlanWriter hash;
    const char* tag=stage.transfer.reconstructed?kRecoveryReconstructedInstallPlanTag:kRecoveryInstallPlanTag;
    hash.Add(tag,sizeof(kRecoveryInstallPlanTag)-1);
    hash.Byte(static_cast<uint8_t>(stage.candidate.domain));
    hash.Add(exported.capture_id);
    hash.Add(exported.mac);
    hash.Add(exported.firmware_elf_sha256);
    hash.Add(exported.manifest_sha256);
    hash.Add(exported.transcript_sha256);
    hash.Add(stage.candidate.manifest_sha256);
    hash.Size(stage.wire_bytes);
    hash.Add(stage.wire_sha256);
    hash.Add(result->originals_fingerprint);
    hash.Add(result->context_sha256.data(), 64);
    hash.Add(result->dispositions_sha256);
    hash.Byte(sessions+1);
    // Publish the shared ACK journal before its derived checkpoints.
    HashTarget(hash, pins[0].journal);
    for (uint8_t i=0; i<sessions; ++i) HashTarget(hash, pins[i].checkpoint);
    if (!hash.Finish()) return ESP_FAIL;
    result->install_plan_sha256 = hash.plan.sha256;
    result->install_targets = sessions+1;
    if (material) *material = hash.plan;
    return ESP_OK;
}

// Postgres renders accepted timestamps with a UTC offset and may normalize
// fractional digits. Compare the instant without reading or changing TZ.
int64_t Seconds(std::string_view t,size_t* fraction_end) {
    const auto two=[&](size_t at){return (t[at]-'0')*10+t[at+1]-'0';};
    const int month=two(5),day=two(8);
    const int year=two(0)*100+two(2)-(month<=2);
    const int era=(year<0?year-399:year)/400;
    const int in_era=year-era*400;
    const int days=era*146097+in_era*365+in_era/4-in_era/100+
        (153*(month+(month>2?-3:9))+2)/5+day-1;
    const size_t zone=t.find_first_of("Z+-",19);
    *fraction_end=zone;
    const int offset=t[zone]=='Z'?0:(t[zone]=='+'?1:-1)*(two(zone+1)*3600+two(zone+4)*60);
    return int64_t(days)*86400+two(11)*3600+two(14)*60+two(17)-offset;
}
bool SameInstant(std::string_view a,std::string_view b) {
    if(!values::Timestamp(a)||!values::Timestamp(b))return false;
    size_t end_a=0,end_b=0;
    if(Seconds(a,&end_a)!=Seconds(b,&end_b))return false;
    while(end_a>20&&a[end_a-1]=='0')--end_a;
    while(end_b>20&&b[end_b-1]=='0')--end_b;
    const auto fraction=[](std::string_view s,size_t end){return end>20?s.substr(20,end-20):""sv;};
    return fraction(a,end_a)==fraction(b,end_b);
}

struct Round {
    const StorageRecoveryVerificationRequest& request;
    const StorageRecoveryExportResult& exported;
    RecoverySessionSourceBudget budget;
    RecoveryNativeStateOwner native;
    RecoveryNativeStateProof admitted;
    RecoverySourceRecheckProof rechecked;
    RecoveryHistoryQuery query;
    StorageRecoveryVerificationResult staged;
    std::array<const RecoveryJournalRecord*,kRecoveryContextReceiptPage> receipt_batch{};
    size_t journal_next=0,issued=0,pending=0;
    size_t candidates_seen=0,retained_seen=0,viewport_candidates=0;
    uint64_t last_ordinal=0;
    bool session_seen=false;
    const RecoveryCandidateStage* candidate=nullptr;
    RecoveryCandidateReviewSlot slot{};
    RecoveryCandidateJournalReview candidate_journal{};
    uint16_t matched_candidate_acks=0;
    bool recheck_export=true;
    Digest dispositions{"WQN-R08-DISPOSITIONS-1"};
    RecoveryInstallEvidence* install_evidence=nullptr;
    esp_err_t install_evidence_error=ESP_OK;

    RecoveryCandidateBudget CandidateBudget() const { return {budget.deadline_us,budget.cancelled,budget.context}; }

    bool Reconstructed() const { return candidate && candidate->transfer.reconstructed; }
    bool Local() const { return request.kind==RecoveryVerificationKind::kLocalWord; }
    bool Word() const { return request.kind!=RecoveryVerificationKind::kNote; }
    const BoundedWordSessionData& WordSession() const {
        return Local()?native->descriptor->remote:native->word->remote;
    }
    esp_err_t Check() const {
        if(budget.cancelled&&budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
        return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
    }
};

esp_err_t CollectInstallPins(const Round& round, InstallSessionPins* pins)
{
    const auto& native = *round.native;
    const auto& review = round.candidate_journal;
    const auto journal_path = RecoveryJournalCopyPath(native.domain, RecoveryJournalCopyRole::kPrimary);
    const auto session_path = round.Word() ?
        RetainedWordSessionPath(static_cast<word::Mode>(round.request.mode), false) :
        RetainedNoteSessionPath(false);
    if (!PinInstallTarget(journal_path, native.journal_source.primary, review.journal_file,
                          RecoveryCandidateRole::kJournal, 0, &pins->journal) ||
        !PinInstallTarget(session_path, native.session_source.primary, review.checkpoint_file,
                          RecoveryCandidateRole::kCheckpoint, round.slot.index, &pins->checkpoint))
        return ESP_ERR_INVALID_STATE;
    return ESP_OK;
}

esp_err_t ReadOriginals(void* context)
{
    auto& round=*static_cast<Round*>(context);
    const auto& request=round.request;
    auto error=round.Check();
    if(error!=ESP_OK)return error;
    if(round.recheck_export){
        error=RecheckStorageRecoveryExportOnOwner(round.exported,round.budget.cancelled,
            round.budget.context,round.budget.deadline_us);
        if(error!=ESP_OK)return error;
    }
    round.staged.phase=RecoveryVerificationPhase::kOriginals;
    const auto domain=round.Word()?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote;
    const RecoveryNativeStateRequest source{domain,
        {request.mode,request.session.backup,request.session.bytes,request.session.sha256},
        {domain,request.journal.role,request.journal.bytes,request.journal.sha256},
        round.candidate!=nullptr,request.damaged,request.expected_session_id,
        round.Reconstructed()?round.candidate:nullptr,round.slot.index};
    if(round.Local()){
        const RecoveryDescriptorPin descriptor{request.descriptor.backup,request.descriptor.bytes,request.descriptor.sha256};
        const RecoveryWordTraversalOptions options{request.mode==static_cast<uint8_t>(word::Mode::kShuffle),
            request.eligibility.backup,request.eligibility.bytes,request.eligibility.sha256};
        error=ReadRecoveryWordTraversalStateOnOwner(source,descriptor,options,round.budget,&round.native,&round.admitted);
    }else{
        error=ReadRecoveryContentStateOnOwner(source,round.budget,&round.native,&round.admitted);
    }
    if(error!=ESP_OK)return error;
    if(!round.native||round.native->domain!=domain||!round.native->journal.complete()||
        round.native->damaged_selection!=(request.damaged!=nullptr)||
        (round.Word()?!round.native->word:!round.native->note)||
        !round.admitted.native_state_complete||!round.admitted.contexts_rechecked||
        !round.admitted.content_source_complete||!round.native->context.pairing_binding_found||
        !round.native->material_policy.observation_policy_complete||
        (round.Local()&&(!round.native->descriptor||!round.admitted.local_descriptor_complete||
            !round.admitted.word_traversal_complete)))return ESP_ERR_INVALID_STATE;
    if(round.Reconstructed()){
        auto& review=round.candidate_journal;
        review.journal_file=round.native->reconstructed_journal;
        review.checkpoint_file=round.native->reconstructed_checkpoint;
        review.total_acknowledgements=round.native->journal.summary().acknowledged;
        review.checkpoint_error=round.native->reconstructed_checkpoint_error;
        // WQC2 dispositions come from the native journal and authenticated
        // history; the host's manifest and proof are never an authority.
        review.metadata_error=ESP_OK;
        round.staged.candidate_reviewed=true;
        round.staged.candidate_journal_error=ESP_OK;
    }else if(round.candidate){
        round.staged.candidate_reviewed=true;
        round.staged.candidate_journal_error=ReviewRecoveryCandidateJournalOnOwner(*round.candidate,
            *round.native,round.admitted,round.CandidateBudget(),&round.candidate_journal,round.slot);
    }
    return round.Check();
}

esp_err_t RecheckOriginals(void* context)
{
    auto& round=*static_cast<Round*>(context);
    if(round.request.damaged){
        const auto fingerprint=round.admitted.fingerprint;
        round.native.reset();
        const auto error=ReadOriginals(&round);
        if(error!=ESP_OK)return error;
        round.rechecked.originals_rechecked=true;
        round.rechecked.fingerprint=round.admitted.fingerprint;
        round.admitted.fingerprint=fingerprint;
        return ESP_OK;
    }
    const auto error=RecheckRecoverySourcesOnOwner(*round.native,round.admitted,round.budget,&round.rechecked);
    if(error!=ESP_OK)return error;
    if(round.candidate&&round.staged.candidate_journal_error==ESP_OK){
        if(round.matched_candidate_acks!=round.candidate_journal.acknowledgements){
            round.staged.candidate_journal_error=ESP_ERR_INVALID_RESPONSE;
        }else{
            round.staged.candidate_journal_error=RecheckRecoveryCandidateStageOnOwner(*round.candidate,
                round.CandidateBudget());
            if(round.staged.candidate_journal_error==ESP_OK){
                round.staged.candidate_acknowledgements=round.matched_candidate_acks;
                round.staged.candidate_manifest_sha256=round.candidate->candidate.manifest_sha256;
                round.staged.candidate_wire_sha256=round.candidate->wire_sha256;
                round.staged.candidate_checkpoint_error=round.candidate_journal.checkpoint_error;
                round.staged.candidate_metadata_error=round.candidate_journal.metadata_error;
                if (round.slot.count==1 && round.staged.candidate_checkpoint_error==ESP_OK &&
                    round.staged.candidate_metadata_error==ESP_OK) {
                    // The selected-source recheck does not cover every other
                    // archived copy. Bind the plan to the whole retained export.
                    round.staged.install_plan_error=RecheckStorageRecoveryExportOnOwner(
                        round.exported, round.budget.cancelled, round.budget.context, round.budget.deadline_us);
                }
            }
        }
    }
    return ESP_OK;
}

std::string_view WordOrderingName(word::Ordering ordering)
{
    // The SQL history returns the wire ordering. These two values differ
    // from the corresponding candidate policy version.
    if(ordering==word::Ordering::kSequential)return "sequential";
    if(ordering==word::Ordering::kLexicographic)return "lexicographic";
    return word::CandidatePolicyVersionName(ordering);
}

bool SessionMatches(const Round& round,const ContextSession& session)
{
    if(session.local_session!=round.Local()||session.snapshot_count!=round.native->content_binding.pack_count)
        return false;
    if(round.Word()){
        const auto& material=round.WordSession();
        const auto purpose=material.purpose==word::Purpose::kStudy?"study"sv:"lookup"sv;
        if(View(session.mode)!=word::ModeName(material.mode)||View(session.ordering)!=WordOrderingName(material.ordering)||
            View(session.purpose)!=purpose||View(session.seed)!=View(material.seed)||session.scope_option!=material.include_mastered||
            session.scope_count!=material.deck_ids.size()||session.progress_revision!=material.progress_revision)
            return false;
        for(size_t i=0;i<session.scope_count;++i)
            if(!values::SameUuid(View(session.scope[i]),View(material.deck_ids[i].value)))return false;
        if(round.Local())
            return session.local_start_index==round.native->descriptor->start_index&&
                session.candidate_count==material.items.size()&&session.optional_count==material.items.size();
        return session.optional_count==material.optional_count&&session.candidate_count>=material.items.size();
    }
    const auto& material=round.native->note->remote;
    return View(session.mode)==note::ModeName(material.mode)&&View(session.ordering)==note::CandidatePolicyVersionName(material.ordering)&&
        View(session.purpose)=="browse"&&View(session.seed)==View(material.seed)&&session.scope_option==material.include_archived&&
        session.scope_count==1&&values::SameUuid(View(session.scope[0]),View(material.notebook_id))&&
        session.progress_revision==material.progress_revision&&session.optional_count==material.optional_count&&
        session.candidate_count>=material.items.size();
}

bool PinMatches(bool word_domain,const RecoveryBoundPack& pack,const ContextPin& pin)
{
    const auto& original=pack.requested_content;
    return values::SameUuid(View(pin.scope_id),View(original.scope_id))&&
        HexMatches(View(pin.sha256),original.sha256)&&pin.content_revision==original.content_revision&&
        pin.pack_revision==pack.session_pack_revision&&pin.registry_bytes==pack.source.bytes&&
        pin.registry_revision==pin.pack_revision&&
        (word_domain?(pin.state==RegistryState::kReady&&pin.registry_entries==pack.entry_count):pin.state==RegistryState::kArtifact);
}

// The enrolled session may retain a window. Compare every retained ordinal,
// without treating unretained cloud candidates as reconstructed originals.
template <class Items,class Scope>
bool CandidateMatches(Round& round,const ContextCandidate& candidate,const Items& items,Scope scope)
{
    if(round.retained_seen==items.size())return true;
    const auto& local=items[round.retained_seen];
    if(candidate.ordinal<local.ordinal)return true;
    if(candidate.ordinal!=local.ordinal||!values::SameUuid(View(candidate.item_id),View(local.item_id))||
        !values::SameUuid(View(candidate.scope_id),View(scope(local))))return false;
    ++round.retained_seen;
    return true;
}

esp_err_t SelectReceipt(size_t at,ContextText<64>* output,void* context)
{
    auto& round=*static_cast<Round*>(context);
    if(at!=round.issued||round.pending==round.receipt_batch.size())return ESP_ERR_INVALID_STATE;
    const auto& journal=round.native->journal;
    const auto domain=journal.domain();
    while(round.journal_next<journal.source_observation_count()){
        const auto error=round.Check();if(error!=ESP_OK)return error;
        const size_t source_index=round.journal_next++;
        if(round.native->material_policy.duplicate_observations[source_index])continue;
        const auto* row=journal.source_observation(source_index);
        if(!values::SameUuid(View(round.query.session_id),std::string_view(row->session_id(domain),36)))continue;
        const std::string_view id(row->request_id(domain),strnlen(row->request_id(domain),65));
        if(!values::RequestId(id))return ESP_ERR_INVALID_RESPONSE;
        *output={};
        std::memcpy(output->data(),id.data(),id.size());
        round.receipt_batch[round.pending++]=row;
        ++round.issued;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_STATE;
}

void RecordDisposition(Round& round, const RecoveryJournalRecord& row, ReceiptState state,
    bool append_ack, std::string_view observation_id = {})
{
    if (round.install_evidence && round.install_evidence_error==ESP_OK) {
        static_assert(kRecoveryJournalMaxRecords<=UINT16_MAX);
        const auto index=&row-round.native->journal.source_observation(0);
        round.install_evidence_error=round.install_evidence->Append(index,static_cast<uint8_t>(state),
            append_ack,observation_id);
    }
    round.dispositions.Byte(static_cast<uint8_t>(state));
    round.dispositions.Byte(append_ack);
    round.dispositions.Add(row.raw.data(), round.native->journal.record_bytes());
    if (state==ReceiptState::kFound) {
        std::array<char,36> lower;
        std::transform(observation_id.begin(), observation_id.end(), lower.begin(),
            [](char ch) { return ch>='A' && ch<='F' ? static_cast<char>(ch-'A'+'a') : ch; });
        round.dispositions.Add(lower);
    }
}

bool ReceiptMatches(Round& round,const RecoveryJournalRecord& row,const ContextReceipt& receipt)
{
    const auto domain=round.native->journal.domain();
    if(View(receipt.request_id)!=row.request_id(domain))return false;
    bool reconstructed_ack=false;
    if(round.Reconstructed()){
        const auto index=&row-round.native->journal.source_observation(0);
        reconstructed_ack=round.native->reconstructed_acked.test(index);
        if((reconstructed_ack&&receipt.state!=ReceiptState::kFound)||
            (round.native->reconstructed_pending.test(index) &&
                (receipt.state!=ReceiptState::kMissing ||
                    row.sequence(domain)<round.staged.server_next_sequence)))
            return false;
    }
    switch(receipt.state){
    case ReceiptState::kMissing:
        ++round.staged.missing_receipts;
        RecordDisposition(round,row,receipt.state,false);
        return true;
    case ReceiptState::kConflict:
        ++round.staged.conflicting_receipts;
        RecordDisposition(round,row,receipt.state,false);
        return true;
    case ReceiptState::kFound: break;
    default: return false;
    }
    const auto* action=round.Word()?word::ObservationActionName(static_cast<word::ObservationAction>(row.action())):
        note::ObservationActionName(static_cast<note::ObservationAction>(row.action()));
    if(!action||!*action||View(receipt.action)!=action||receipt.sequence!=row.sequence(domain)||
        receipt.sequence>=round.staged.server_next_sequence||
        !values::Uuid(View(receipt.observation_id))||
        !values::SameUuid(View(receipt.item_id),row.item_id(domain))||
        !SameInstant(View(receipt.occurred_at),row.occurred_at(domain)))return false;
    if(round.request.damaged){
        const auto& selection=*round.request.damaged;
        const auto end=selection.pins.begin()+selection.count;
        const auto pin=std::find_if(selection.pins.begin(),end,[&](const auto& candidate){
            return View(candidate.request_id)==row.request_id(domain);
        });
        if(pin==end||!values::SameUuid(View(receipt.observation_id),View(pin->receipt_id)))return false;
    }
    ++round.staged.found_receipts;
    const bool append_ack=round.Reconstructed()?reconstructed_ack:
        round.candidate_journal.Contains(row.request_id(domain),domain);
    if(append_ack)++round.matched_candidate_acks;
    RecordDisposition(round,row,receipt.state,append_ack,View(receipt.observation_id));
    return true;
}

esp_err_t ComparePage(const RecoveryContextPage& page,void* context)
{
    auto& round=*static_cast<Round*>(context);
    auto& staged=round.staged;
    constexpr auto mismatch=ESP_ERR_INVALID_RESPONSE;
    if(!page.complete||page.next_offset<page.offset||page.next_offset>page.total)return mismatch;
    const size_t count=page.next_offset-page.offset;
    if(page.part==ContextPart::kSession){
        if(round.session_seen||page.offset!=0||count!=1||!SessionMatches(round,page.session))return mismatch;
        staged.context_sha256=page.context_sha256;
        staged.historical_candidates=page.session.candidate_count;
        staged.server_next_sequence=page.session.next_sequence;
        round.session_seen=true;
        return ESP_OK;
    }
    if(!round.session_seen||staged.context_sha256!=page.context_sha256||count==0)return mismatch;
    if(page.part==ContextPart::kPins){
        const auto& packs=round.native->content_binding;
        if(page.offset!=staged.pins||page.total!=packs.pack_count||count>page.pins.size())return mismatch;
        for(size_t i=0;i<count;++i)
            if(!PinMatches(round.Word(),packs.packs[page.offset+i],page.pins[i]))return mismatch;
        staged.pins=page.next_offset;
        return ESP_OK;
    }
    if(page.part==ContextPart::kCandidates){
        if(staged.pins!=round.native->content_binding.pack_count||page.offset!=round.candidates_seen||
            page.total!=staged.historical_candidates||count>page.candidates.size())return mismatch;
        for(size_t i=0;i<count;++i){
            const auto& row=page.candidates[i];
            if(round.candidates_seen&&row.ordinal<=round.last_ordinal)return mismatch;
            const bool same=round.Word()
                ? CandidateMatches(round,row,round.WordSession().items,[](const auto& item)->const auto&{return item.deck_id;})
                : CandidateMatches(round,row,round.native->note->remote.items,[](const auto& item)->const auto&{return item.notebook_id;});
            if(!same)return mismatch;
            round.last_ordinal=row.ordinal;
            ++round.candidates_seen;
        }
        return ESP_OK;
    }
    if(page.part!=ContextPart::kReceipts||page.offset!=0||page.total!=count||
        round.candidates_seen!=staged.historical_candidates||count!=round.pending||
        count>page.receipts.size())return mismatch;
    for(size_t i=0;i<count;++i)
        if(!ReceiptMatches(round,*round.receipt_batch[i],page.receipts[i]))return mismatch;
    round.pending=0;
    return ESP_OK;
}
esp_err_t VerifySession(const StorageRecoveryVerificationRequest& input,
    const StorageRecoveryExportResult& evidence,bool (*cancelled)(void*),void* context,int64_t deadline,
    StorageRecoveryVerificationResult* result,const RecoveryCandidateStage* candidate,
    RecoveryCandidateReviewSlot slot,uint16_t* candidate_total,InstallSessionPins* batch_pins,
    RecoveryInstallPlan* material,RecoveryInstallEvidence* install_evidence)
{
    auto request=input;
    const auto exported=evidence;
    *result={};
    const auto fail=[&](esp_err_t error){return result->error=error;};
    const bool reconstructed=candidate && candidate->transfer.reconstructed;
    if(reconstructed && !batch_pins)return fail(ESP_ERR_INVALID_ARG);
    if(IsStorageServiceTask()||!IsStorageEvidenceBootModeActive())return fail(ESP_ERR_INVALID_STATE);
    if((request.kind!=RecoveryVerificationKind::kLocalWord&&request.kind!=RecoveryVerificationKind::kServerWord&&
        request.kind!=RecoveryVerificationKind::kNote)||!values::Uuid(View(request.user_id))||!values::Uuid(View(request.device_id))||
        !values::Uuid(View(request.expected_session_id))||
        !Present(request.capture_id)||!Present(request.manifest_sha256)||!Present(request.session.sha256)||
        (!request.damaged&&!reconstructed&&(!Present(request.journal.sha256)||!IsPublishedRecoveryJournalCopy(request.journal.role)))||
        (request.damaged&&(candidate||!request.damaged->count||request.damaged->count>kRecoveryDamagedSelectionMax)))
        return fail(ESP_ERR_INVALID_ARG);
    const bool local=request.kind==RecoveryVerificationKind::kLocalWord;
    const bool shuffle=request.mode==static_cast<uint8_t>(word::Mode::kShuffle);
    const bool has_descriptor=Present(request.descriptor.sha256);
    const bool has_eligibility=Present(request.eligibility.sha256);
    if(local!=has_descriptor||(local&&shuffle)!=has_eligibility||
        (local&&request.mode!=static_cast<uint8_t>(word::Mode::kSequential)&&!shuffle))return fail(ESP_ERR_INVALID_ARG);
    if(!exported.logical_manifest_verified||!exported.source_complete||!exported.commit_acknowledged||
        request.capture_id!=exported.capture_id||request.manifest_sha256!=exported.manifest_sha256)
        return fail(ESP_ERR_INVALID_STATE);
    if(request.damaged&&(exported.outbox_inspection_error!=ESP_OK||
        !exported.outbox[request.kind==RecoveryVerificationKind::kNote?1:0].damaged_frames_scanned))
        return fail(ESP_ERR_INVALID_STATE);
    const int64_t now=esp_timer_get_time();
    if(deadline<=now)return fail(ESP_ERR_TIMEOUT);
    if(deadline-now>kRoundBudgetUs)return fail(ESP_ERR_INVALID_ARG);

    std::unique_ptr<RecoveryDamagedJournalSelection,decltype(&heap_caps_free)> pins(nullptr,heap_caps_free);
    if(request.damaged){
        auto* memory=heap_caps_malloc(sizeof(RecoveryDamagedJournalSelection),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!memory)return fail(ESP_ERR_NO_MEM);
        pins.reset(new(memory) RecoveryDamagedJournalSelection(*request.damaged));
        request.damaged=pins.get();
    }
    Round round{request,exported,{deadline,cancelled,context},{},{},{},{},{}};
    round.slot=slot;
    round.recheck_export=!reconstructed || slot.index==0;
    const RecoveryCandidateStage staged_candidate=candidate?*candidate:RecoveryCandidateStage{};
    if(candidate){
        if(!staged_candidate.staged||staged_candidate.source.capture_id!=exported.capture_id||
            staged_candidate.source.mac!=exported.mac||
            staged_candidate.source.firmware_elf_sha256!=exported.firmware_elf_sha256||
            staged_candidate.source_manifest_sha256!=exported.manifest_sha256)return fail(ESP_ERR_INVALID_STATE);
        round.candidate=&staged_candidate;
    }
    auto error=round.Check();
    if(error!=ESP_OK)return fail(error);
    error=ExecuteStorageTransactionNamed(ReadOriginals,&round,"recovery-admit-originals");
    result->phase=round.staged.phase;
    if(error!=ESP_OK)return fail(error);
    if((error=round.Check())!=ESP_OK)return fail(error);

    auto& query=round.query;
    round.dispositions.Byte(static_cast<uint8_t>(round.native->domain));
    query.domain=round.Word()?RecoveryHistoryDomain::kWord:RecoveryHistoryDomain::kNote;
    query.user_id=request.user_id;
    query.device_id=request.device_id;
    query.source_mac=exported.mac;
    query.manifest_sha256=exported.manifest_sha256;
    query.elf_sha256=exported.firmware_elf_sha256;
    query.pairing_binding=round.native->context.pairing_binding;
    const auto sid=round.Word()?View(round.WordSession().session_id):View(round.native->note->remote.session_id);
    if(!values::SameUuid(sid,View(request.expected_session_id)))return fail(ESP_ERR_INVALID_STATE);
    std::memcpy(query.session_id.data(),sid.data(),sid.size());
    round.viewport_candidates=round.Word()?round.WordSession().items.size():round.native->note->remote.items.size();
    const auto& journal=round.native->journal;
    if (install_evidence && round.candidate && round.staged.candidate_journal_error==ESP_OK) {
        round.install_evidence=install_evidence;
        round.install_evidence_error=install_evidence->BeginSession(slot.index,journal.summary().records);
    }
    for(size_t i=0;i<journal.source_observation_count();++i){
        if((error=round.Check())!=ESP_OK)return fail(error);
        const auto* entry=journal.source_observation(i);
        if(!values::SameUuid(sid,entry->session_id(journal.domain())))++round.staged.other_session_observations;
        else if(round.native->material_policy.duplicate_observations[i])++round.staged.duplicate_observations;
        else ++query.receipt_count;
    }
    if(reconstructed && !query.receipt_count)return fail(ESP_ERR_INVALID_RESPONSE);
    if(request.damaged){
        if(query.receipt_count!=request.damaged->count)return fail(ESP_ERR_INVALID_RESPONSE);
        round.staged.damaged_observations=request.damaged->count;
    }
    result->phase=RecoveryVerificationPhase::kHistory;
    RecoveryHistoryProof history;
    error=FetchStorageRecoveryHistory(query,{deadline,cancelled,context},{SelectReceipt,ComparePage,&round},&history);
    result->http_status=history.http_status;
    if(error!=ESP_OK)return fail(error);
    if(!history.complete||!round.session_seen||history.context_sha256!=round.staged.context_sha256||
        history.pins!=round.staged.pins||history.pins!=round.native->content_binding.pack_count||
        history.candidates!=round.staged.historical_candidates||history.candidates!=round.candidates_seen||
        round.retained_seen!=round.viewport_candidates||history.receipts!=query.receipt_count||
        round.issued!=query.receipt_count||round.pending||
        size_t(round.staged.found_receipts)+round.staged.missing_receipts+round.staged.conflicting_receipts!=query.receipt_count)
        return fail(ESP_ERR_INVALID_RESPONSE);

    result->phase=RecoveryVerificationPhase::kRecheck;
    if((error=round.Check())!=ESP_OK)return fail(error);
    if(reconstructed){
        // This result stays internal to the batch until every scope and the
        // complete export have been rechecked after the last network call.
        round.staged.candidate_acknowledgements=round.matched_candidate_acks;
        round.staged.candidate_manifest_sha256=round.candidate->candidate.manifest_sha256;
        round.staged.candidate_wire_sha256=round.candidate->wire_sha256;
        round.staged.candidate_checkpoint_error=round.candidate_journal.checkpoint_error;
        round.staged.candidate_metadata_error=round.candidate_journal.metadata_error;
    }else{
        error=ExecuteStorageTransactionNamed(RecheckOriginals,&round,"recovery-recheck-originals");
        if(error!=ESP_OK)return fail(error);
        if(!round.rechecked.originals_rechecked||round.rechecked.fingerprint!=round.admitted.fingerprint)
            return fail(ESP_ERR_INVALID_STATE);
    }
    if(!round.dispositions.Finish(&round.staged.dispositions_sha256))return fail(ESP_FAIL);
    if((error=round.Check())!=ESP_OK)return fail(error);
    round.staged.phase=RecoveryVerificationPhase::kComplete;
    round.staged.http_status=result->http_status;
    round.staged.manifest_sha256=query.manifest_sha256;
    round.staged.originals_fingerprint=round.admitted.fingerprint;
    round.staged.retained_candidates=static_cast<uint16_t>(round.retained_seen);
    round.staged.error=ESP_OK;
    round.staged.complete=true;
    round.staged.verified_sessions=1;
    if(candidate_total)*candidate_total=round.candidate_journal.total_acknowledgements;
    if(round.install_evidence_error!=ESP_OK) {
        round.staged.install_plan_error=round.install_evidence_error;
    } else if(batch_pins && round.staged.candidate_journal_error==ESP_OK &&
        round.staged.candidate_checkpoint_error==ESP_OK && round.staged.candidate_metadata_error==ESP_OK) {
        round.staged.install_plan_error=CollectInstallPins(round,batch_pins);
    } else if(round.staged.install_plan_error==ESP_OK) {
        InstallSessionPins pins;
        round.staged.install_plan_error=CollectInstallPins(round,&pins);
        if(round.staged.install_plan_error==ESP_OK)
            round.staged.install_plan_error=MakeInstallPlan(exported,staged_candidate,&pins,1,&round.staged,material);
    }
    if((error=round.Check())!=ESP_OK)return fail(error);
    *result=round.staged;
    return ESP_OK;
}

struct BatchRecheck {
    const StorageRecoveryVerificationPlan& plan;
    const StorageRecoveryExportResult& exported;
    const RecoveryCandidateStage& stage;
    const RecoverySessionSourceBudget budget;
    std::array<std::array<uint8_t,32>,kRecoveryCandidateReviewSessions> fingerprints{};
};

struct BatchWorkspace {
    const StorageRecoveryVerificationPlan plan;
    const StorageRecoveryExportResult exported;
    const RecoveryCandidateStage stage;
    BatchRecheck recheck;
    StorageRecoveryVerificationResult combined, session;
    std::array<std::array<char,64>,kRecoveryCandidateReviewSessions> contexts{};
    std::array<InstallSessionPins,kRecoveryCandidateReviewSessions> install;

    BatchWorkspace(const StorageRecoveryVerificationPlan& input,
        const StorageRecoveryExportResult& evidence,const RecoveryCandidateStage& candidate,
        const RecoverySessionSourceBudget& budget)
        : plan(input),exported(evidence),stage(candidate),recheck{plan,exported,stage,budget} {}
};

esp_err_t RecheckBatch(void* context)
{
    const auto& batch=*static_cast<const BatchRecheck*>(context);
    for(uint8_t i=0;i<batch.plan.sessions;++i){
        const auto request=batch.plan.Request(i);
        // The admitted model owns one journal. Release it before the next
        // iteration. Reobserve every fallback, content and NVS fingerprint
        // after the last session's network I/O.
        Round round{request,batch.exported,batch.budget,{},{},{},{},{}};
        if(batch.plan.reconstructed){
            round.candidate=&batch.stage;
            round.slot={batch.plan.sessions,i};
            round.recheck_export=false;
        }
        const auto error=ReadOriginals(&round);
        if(error!=ESP_OK)return error;
        if(round.admitted.fingerprint!=batch.fingerprints[i])return ESP_ERR_INVALID_STATE;
    }
    if(batch.plan.reconstructed)
        return RecheckStorageRecoveryExportOnOwner(batch.exported,batch.budget.cancelled,
            batch.budget.context,batch.budget.deadline_us);
    return RecheckRecoveryCandidateStageOnOwner(batch.stage,
        {batch.budget.deadline_us,batch.budget.cancelled,batch.budget.context});
}
} // namespace

esp_err_t RunStorageRecoveryVerification(const StorageRecoveryVerificationRequest& input,
    const StorageRecoveryExportResult& evidence,bool (*cancelled)(void*),void* context,int64_t deadline,
    StorageRecoveryVerificationResult* result,const RecoveryCandidateStage* candidate,RecoveryInstallPlan* material,
    RecoveryInstallEvidence* install_evidence)
{
    if(!result)return ESP_ERR_INVALID_ARG;
    if(g_verifying.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;
    if(material)material->bytes=0;
    if(install_evidence)*install_evidence={};
    const auto error=VerifySession(input,evidence,cancelled,context,deadline,result,candidate,
        {},nullptr,nullptr,material,install_evidence);
    if(error!=ESP_OK && material)material->bytes=0;
    if(install_evidence && (error!=ESP_OK || result->install_plan_error!=ESP_OK)) *install_evidence={};
    return error;
}

esp_err_t RunStorageRecoveryVerificationBatch(const StorageRecoveryVerificationPlan& input,
    const StorageRecoveryExportResult& evidence,bool (*cancelled)(void*),void* context,int64_t deadline,
    StorageRecoveryVerificationResult* result,const RecoveryCandidateStage& candidate,RecoveryInstallPlan* material,
    RecoveryInstallEvidence* install_evidence)
{
    if(!result)return ESP_ERR_INVALID_ARG;
    if(g_verifying.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;
    if(material)material->bytes=0;
    if(install_evidence)*install_evidence={};
    *result={};
    const auto fail=[&](esp_err_t error){
        if(install_evidence)*install_evidence={};
        return result->error=error;
    };
    if(input.damaged.count||input.first.damaged)return fail(ESP_ERR_INVALID_ARG);
    // Keep the selection, stage and aggregate scratch off the coordinator
    // stack, which also carries the HTTPS and TLS call chain.
    static_assert(std::is_trivially_destructible_v<BatchWorkspace>);
    auto* memory=heap_caps_malloc(sizeof(BatchWorkspace),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!memory)return fail(ESP_ERR_NO_MEM);
    std::unique_ptr<BatchWorkspace,decltype(&heap_caps_free)> scratch(
        new(memory) BatchWorkspace(input,evidence,candidate,{deadline,cancelled,context}),heap_caps_free);
    const auto& plan=scratch->plan;
    const auto& exported=scratch->exported;
    const auto& stage=scratch->stage;
    if(plan.sessions<(plan.reconstructed?1:2) || plan.sessions>kRecoveryCandidateReviewSessions ||
        !Present(plan.candidate_manifest_sha256))return fail(ESP_ERR_INVALID_ARG);
    if(cancelled&&cancelled(context))return fail(ESP_ERR_INVALID_STATE);
    const auto now=esp_timer_get_time();
    if(deadline<=now)return fail(ESP_ERR_TIMEOUT);
    if(deadline-now>kRoundBudgetUs)return fail(ESP_ERR_INVALID_ARG);
    const auto domain=plan.first.kind==RecoveryVerificationKind::kNote?
        RecoveryCandidateDomain::kNote:RecoveryCandidateDomain::kWord;
    if(!stage.staged || stage.candidate.domain!=domain || stage.transfer.reconstructed!=plan.reconstructed ||
        stage.candidate.manifest_sha256!=plan.candidate_manifest_sha256 ||
        stage.transfer.files!=plan.sessions+(plan.reconstructed?4:3))return fail(ESP_ERR_INVALID_STATE);
    uint8_t modes=0;
    for(uint8_t i=0;i<plan.sessions;++i){
        const auto& row=plan.Session(i);
        if((row.kind==RecoveryVerificationKind::kNote && (!plan.reconstructed||plan.sessions!=1)) ||
            row.mode>=kRecoveryCandidateReviewSessions ||
            (modes&(1U<<row.mode)))return fail(ESP_ERR_INVALID_ARG);
        modes|=1U<<row.mode;
        for(uint8_t j=0;j<i;++j)
            if(values::SameUuid(View(row.expected_session_id),View(plan.Session(j).expected_session_id)))
                return fail(ESP_ERR_INVALID_ARG);
    }

    auto& recheck=scratch->recheck;
    auto& combined=scratch->combined;
    auto& session=scratch->session;
    auto& contexts=scratch->contexts;
    Digest dispositions("WQN-R08-DISPOSITIONS-BATCH-1");
    dispositions.Byte(plan.sessions);
    combined.install_plan_error=ESP_OK;
    uint16_t total_acks=0;
    size_t source_observations=0, seen=0;
    const auto add=[](uint16_t& destination,uint16_t value) {
        if(value>UINT16_MAX-destination)return false;
        destination+=value;
        return true;
    };
    for(uint8_t i=0;i<plan.sessions;++i){
        const auto row=plan.Request(i);
        uint16_t journal_total=0;
        const auto error=VerifySession(row,exported,cancelled,context,deadline,&session,&stage,
            {plan.sessions,i},&journal_total,&scratch->install[i],nullptr,install_evidence);
        result->phase=session.phase;
        result->http_status=session.http_status;
        if(error!=ESP_OK)return fail(error);
        if(!session.complete || !session.candidate_reviewed || (!plan.reconstructed&&session.candidate_acknowledgements==0) ||
            session.candidate_journal_error!=ESP_OK || session.candidate_checkpoint_error!=ESP_OK ||
            session.candidate_metadata_error!=ESP_OK)return fail(ESP_ERR_INVALID_RESPONSE);
        const size_t covered=size_t(session.found_receipts)+session.missing_receipts+
            session.conflicting_receipts+session.duplicate_observations;
        if(i==0){
            total_acks=journal_total;
            source_observations=covered+session.other_session_observations;
        }else if(total_acks!=journal_total || source_observations!=covered+session.other_session_observations){
            return fail(ESP_ERR_INVALID_STATE);
        }
        seen+=covered;
        recheck.fingerprints[i]=session.originals_fingerprint;
        std::copy_n(session.context_sha256.begin(),contexts[i].size(),contexts[i].begin());
        dispositions.Add(session.dispositions_sha256);
        if(combined.install_plan_error==ESP_OK)combined.install_plan_error=session.install_plan_error;
        if(!add(combined.candidate_acknowledgements,session.candidate_acknowledgements) ||
            !add(combined.pins,session.pins) || !add(combined.retained_candidates,session.retained_candidates) ||
            !add(combined.historical_candidates,session.historical_candidates) ||
            !add(combined.found_receipts,session.found_receipts) ||
            !add(combined.missing_receipts,session.missing_receipts) ||
            !add(combined.conflicting_receipts,session.conflicting_receipts) ||
            !add(combined.duplicate_observations,session.duplicate_observations))return fail(ESP_ERR_INVALID_SIZE);
    }
    if(combined.candidate_acknowledgements!=total_acks ||
        (plan.reconstructed ? seen!=source_observations || seen!=stage.source_observations : seen>source_observations))
        return fail(ESP_ERR_INVALID_RESPONSE);
    result->phase=RecoveryVerificationPhase::kRecheck;
    auto error=ExecuteStorageTransactionNamed(RecheckBatch,&recheck,"recovery-recheck-batch");
    if(error!=ESP_OK)return fail(error);
    if(cancelled&&cancelled(context))return fail(ESP_ERR_INVALID_STATE);
    if(esp_timer_get_time()>=deadline)return fail(ESP_ERR_TIMEOUT);
    const auto* fingerprints=reinterpret_cast<const uint8_t*>(recheck.fingerprints.data());
    std::array<uint8_t,32> history_digest;
    if(mbedtls_sha256(fingerprints,plan.sessions*sizeof(recheck.fingerprints[0]),
        combined.originals_fingerprint.data(),0)!=0 ||
        mbedtls_sha256(reinterpret_cast<const uint8_t*>(contexts.data()),plan.sessions*sizeof(contexts[0]),
            history_digest.data(),0)!=0 ||
        !dispositions.Finish(&combined.dispositions_sha256))return fail(ESP_FAIL);
    if(plan.sessions==1)combined.dispositions_sha256=session.dispositions_sha256;
    constexpr char hex[]="0123456789abcdef";
    for(size_t i=0;i<history_digest.size();++i){
        combined.context_sha256[i*2]=hex[history_digest[i]>>4];
        combined.context_sha256[i*2+1]=hex[history_digest[i]&15];
    }
    if(cancelled&&cancelled(context))return fail(ESP_ERR_INVALID_STATE);
    if(esp_timer_get_time()>=deadline)return fail(ESP_ERR_TIMEOUT);
    combined.complete=combined.candidate_reviewed=true;
    combined.reconstructed=plan.reconstructed;
    combined.error=combined.candidate_journal_error=combined.candidate_checkpoint_error=combined.candidate_metadata_error=ESP_OK;
    combined.phase=RecoveryVerificationPhase::kComplete;
    combined.http_status=result->http_status;
    combined.manifest_sha256=exported.manifest_sha256;
    combined.candidate_manifest_sha256=stage.candidate.manifest_sha256;
    combined.candidate_wire_sha256=stage.wire_sha256;
    combined.other_session_observations=source_observations-seen;
    combined.verified_sessions=plan.sessions;
    if(combined.install_plan_error==ESP_OK)
        combined.install_plan_error=MakeInstallPlan(exported,stage,scratch->install.data(),plan.sessions,&combined,material);
    if((cancelled&&cancelled(context)) || esp_timer_get_time()>=deadline) {
        if(material)material->bytes=0;
        return fail(esp_timer_get_time()>=deadline?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE);
    }
    if(install_evidence && combined.install_plan_error!=ESP_OK)*install_evidence={};
    *result=combined;
    return ESP_OK;
}
} // namespace wqn::services
