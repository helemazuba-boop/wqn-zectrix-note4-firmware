#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <tuple>

#include "esp_rom_crc.h"
#include "runtime/recovery_native_state.h"
#include "runtime/recovery_candidate_journal.h"
#include "runtime/recovery_install_plan.h"
#include "runtime/recovery_install_evidence.h"
#include "services/storage_recovery_history.h"
#include "services/storage_recovery_verification.h"
#include "services/storage_service.h"

using namespace wqn;
using namespace wqn::runtime;
using namespace wqn::services;
using namespace wqn::protocol::outbox;
namespace word = wqn::protocol::word_study_v1;
namespace note = wqn::protocol::note_study_v1;

namespace {
constexpr char kSid[] = "11111111-1111-1111-1111-111111111111";
constexpr char kOtherSid[] = "22222222-2222-2222-2222-222222222222";
constexpr char kScope[] = "33333333-3333-3333-3333-333333333333";
constexpr char kItem[] = "44444444-4444-4444-4444-444444444444";
constexpr char kUser[] = "55555555-5555-5555-5555-555555555555";
constexpr char kDevice[] = "66666666-6666-6666-6666-666666666666";
constexpr char kSecondItem[] = "77777777-7777-7777-7777-777777777777";
constexpr char kNow[] = "2026-11-20T00:15:00.010Z";
constexpr char kSameInstant[] = "2026-11-19T23:15:00.01-01:00";
constexpr int64_t kDeadline = 91000000;
constexpr unsigned kObservations = 18;
constexpr unsigned kReconstructedPending = kObservations-1;
constexpr unsigned kRemoteTotal = 35;
constexpr unsigned kBytes = 9400;

enum class Fault {
    kNone, kWrongBoot, kOnOwner, kWrongCapture, kWrongSession, kUnverifiedExport, kBudget, kMissingEligibility,
    kExportDrift, kReadFailure, kNoNativeProof, kScope, kOrigin, kOrdering,
    kRegistry, kCandidate, kOmittedLastPage, kWrongReceiptId, kWrongReceiptItem,
    kReceiptTime, kReceiptSequence, kReceiptAction, kIncomplete, kCancelled, kTimeout,
    kRecheckDrift, kRecheckUnproven, kFingerprint, kLateCancel,
    kCandidatePrefix, kCandidateSpoolDrift, kCandidateOtherExport, kCandidateCheckpoint, kCandidateMetadata,
    kBatchUnknownAck, kBatchSecondReceiptMissing, kBatchOriginalDrift, kBatchStageDrift, kBatchCancel, kBatchNoMemory,
    kDamagedFingerprint, kDamagedExportDrift, kDamagedUnheld, kDamagedReceiptIdentity,
    kInstallArchiveDrift, kInstallWrongTarget, kInstallRollbackDigest, kInstallMissingPrimary,
    kInstallDifferentReceipt, kInstallBatchJournalMismatch,
    kReconstructedPendingFound, kReconstructedPendingConflict, kReconstructedPendingConsumed, kReconstructedWrongCheckpoint,
};

unsigned checks=0, failures=0, cases=0;
std::string_view label;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; \
    std::printf("FAIL verification [%.*s]:%d: %s\n", int(label.size()), label.data(), __LINE__, #x); } } while (false)

Fault fault;
RecoveryVerificationKind kind;
word::Mode word_mode;
RecoveryJournalCopyRole journal_role;
bool owner, cancelled;
int64_t now;
std::vector<std::string_view> steps;
const RecoveryNativeState* admitted_state;
int candidate_id = -1;
unsigned candidate_rechecks = 0;
bool batch_active=false,batch_rechecking=false;
unsigned history_reads=0, live_originals=0;
bool damaged_active=false, reconstructed_active=false;
unsigned receipt_pages=0;
constexpr unsigned kDamagedObservations=3;
bool Second() { return batch_active && word_mode==word::Mode::kDictionary; }
const char* ActiveSid() { return Second() ? kOtherSid : kSid; }

bool Local() { return kind == RecoveryVerificationKind::kLocalWord; }
bool Word() { return kind != RecoveryVerificationKind::kNote; }
uint16_t CandidateTotal() { return Local() ? 2 : kRemoteTotal; }
unsigned FirstOrdinal() { return Local() ? 0 : 3; }
unsigned LastOrdinal() { return Local() ? 1 : 32; }
uint8_t ModeByte() { return Word() ? static_cast<uint8_t>(word_mode) : 0; }
uint8_t ActionByte() { return Word() && word_mode == word::Mode::kDictionary ? 5 : 0; }
const char* Action() {
    return Word() ? word::ObservationActionName(static_cast<word::ObservationAction>(ActionByte())) :
        note::ObservationActionName(static_cast<note::ObservationAction>(0));
}
std::string RequestId(unsigned index) { return "round-observation-" + std::to_string(index); }
std::string Hex(char byte) { return std::string(64, byte); }

template<class Buffer>
void Set(Buffer& buffer, std::string_view value) {
    CHECK(value.size() < std::size(buffer));
    std::memcpy(std::data(buffer), value.data(), value.size());
    std::data(buffer)[value.size()] = 0;
}
void SetNumber(uint8_t* dest, size_t bytes, uint32_t number) {
    for (size_t i = 0; i < bytes; ++i) {
        dest[i] = static_cast<uint8_t>(number);
        number >>= 8;
    }
}
esp_err_t Feed(RecoveryJournal& journal, unsigned index, bool other=false, bool ack=false, bool suspend=false) {
    std::array<uint8_t,kRecoveryNoteRecordBytes> row{};
    const size_t bytes = journal.record_bytes();
    SetNumber(row.data(), 4, Word() ? 0x424f5157 : 0x424f4e51);
    row[4] = 1;
    row[6] = suspend ? 3 : ack ? 2 : 1;
    const size_t request_offset = Word() ? 24 : 30;
    const auto request_id = RequestId(index);
    std::memcpy(row.data()+request_offset, request_id.data(), request_id.size());
    if (suspend) {
        SetNumber(row.data()+(Word()?10:9),Word()?2:1,1);
    } else if (!ack) {
        row[7] = batch_active ? (other?5:0) : ActionByte();
        row[8] = batch_active ? (other?2:0) : ModeByte();
        SetNumber(row.data()+(Word() ? 12 : 10), 8, index);
        if (!Word()) SetNumber(row.data()+18, 8, index+1);
        SetNumber(row.data()+(Word() ? 20 : 26), 4, Word() ? LastOrdinal()+1 : 2);
        std::memcpy(row.data()+request_offset+65, other ? kOtherSid : kSid, 36);
        std::memcpy(row.data()+request_offset+102, kItem, 36);
        std::memcpy(row.data()+request_offset+139, kNow, sizeof(kNow));
    }
    const uint32_t crc = esp_rom_crc32_le(UINT32_MAX, row.data(), bytes-4) ^ UINT32_MAX;
    SetNumber(row.data()+bytes-4, 4, crc);
    return journal.Feed(row.data(), bytes);
}
template<class Session>
void InitSession(Session& remote) {
    CHECK(remote.session_id.assign(ActiveSid(), 36));
    CHECK(remote.seed.assign("seed-1", 6));
    remote.progress_revision = 4;
}
void WordSession(BoundedWordSessionData& remote) {
    InitSession(remote);
    remote.mode = word_mode;
    remote.ordering = static_cast<word::Ordering>(word_mode);
    remote.purpose = word_mode == word::Mode::kDictionary ? word::Purpose::kLookup : word::Purpose::kStudy;
    StoredWordDeckId deck;
    Set(deck.value, kScope);
    remote.deck_ids.push_back(deck);
    StoredWordPackSnapshot pack;
    Set(pack.deck_id, kScope);
    Set(pack.sha256, Hex('a'));
    pack.content_revision = 5;
    pack.pack_revision = 7;
    remote.snapshot.push_back(pack);
    StoredWordSessionItem item;
    Set(item.deck_id, kScope);
    Set(item.item_id, kItem);
    item.ordinal = FirstOrdinal();
    remote.items.push_back(item);
    Set(item.item_id, kSecondItem);
    item.ordinal = LastOrdinal();
    remote.items.push_back(item);
}
void NoteSession(BoundedNoteSessionData& remote) {
    InitSession(remote);
    CHECK(remote.notebook_id.assign(kScope, 36));
    StoredNotePackSnapshot pack;
    Set(pack.notebook_id, kScope);
    Set(pack.sha256, Hex('a'));
    pack.content_revision = 5;
    pack.pack_revision = 7;
    remote.snapshot.push_back(pack);
    StoredNoteSessionItem item;
    Set(item.notebook_id, kScope);
    Set(item.item_id, kItem);
    item.ordinal = FirstOrdinal();
    remote.items.push_back(item);
    Set(item.item_id, kSecondItem);
    item.ordinal = LastOrdinal();
    remote.items.push_back(item);
}
esp_err_t Originals(const RecoveryNativeStateRequest& request, const RecoverySessionSourceBudget& budget,
    RecoveryNativeStateOwner* output, RecoveryNativeStateProof* proof) {
    CHECK(owner && budget.deadline_us == kDeadline);
    if (batch_active) word_mode=static_cast<word::Mode>(request.session.mode);
    CHECK(request.domain == (Word() ? RecoveryJournalDomain::kWord : RecoveryJournalDomain::kNote));
    CHECK(request.session.mode == ModeByte() && request.journal.role == journal_role);
    CHECK(request.retain_checkpoint_source == (reconstructed_active || (candidate_id>=0 && !batch_rechecking)));
    CHECK(bool(request.reconstructed)==reconstructed_active);
    steps.push_back("native");
    if (fault == Fault::kReadFailure || (reconstructed_active && fault==Fault::kReconstructedWrongCheckpoint))
        return ESP_ERR_INVALID_CRC;
    RecoveryNativeStateOwner state(new RecoveryNativeState{});
    CHECK(++live_originals==1);
    state->domain = request.domain;
    const auto record_primary = [&](RecoverySessionSourceObservation& value, const char* path, uint8_t digest) {
        CHECK(value.RecordPath(path));
        value.checked = value.bytes_read = true;
        value.size = 200;
        value.sha256.fill(digest);
        value.read_error = value.decode_error = ESP_OK;
    };
    record_primary(state->session_source.primary, Word()?RetainedWordSessionPath(word_mode,false):
        RetainedNoteSessionPath(false), fault==Fault::kInstallRollbackDigest?4:3);
    record_primary(state->journal_source.primary, RecoveryJournalCopyPath(request.domain,
        RecoveryJournalCopyRole::kPrimary), 4);
    if (fault==Fault::kInstallWrongTarget)
        CHECK(state->session_source.primary.RecordPath("/storage/other.v1"));
    if (fault==Fault::kInstallMissingPrimary) {
        auto& primary = state->journal_source.primary;
        primary.absent = true;
        primary.bytes_read = false;
        primary.size = 0;
        primary.sha256 = {};
        primary.read_error = ESP_ERR_NOT_FOUND;
    }
    state->context.pairing_binding_found = true;
    state->context.pairing_binding[0] = 19;
    CHECK((request.damaged!=nullptr)==damaged_active);
    state->damaged_selection=damaged_active;
    if(reconstructed_active){
        const size_t count=kObservations+(batch_active?1:0);
        CHECK(request.checkpoint_slot==unsigned(Second()));
        CHECK(state->journal.Begin(request.domain,2*count-1)==ESP_OK);
        for(unsigned i=0;i<kObservations;++i) {
            CHECK(Feed(state->journal,i)==ESP_OK);
            if(i==16) CHECK(Feed(state->journal,i,false,false,true)==ESP_OK);
        }
        if(batch_active) CHECK(Feed(state->journal,98,true)==ESP_OK);
        for(unsigned i=0;i<kObservations;++i)
            if(i!=kReconstructedPending && i!=16) CHECK(Feed(state->journal,i,false,true)==ESP_OK);
        if(batch_active) CHECK(Feed(state->journal,98,false,true)==ESP_OK);
        state->reconstructed_journal={RecoveryCandidateRole::kJournal,0,400,{}};
        state->reconstructed_journal.sha256.fill(1);
        state->reconstructed_checkpoint={RecoveryCandidateRole::kCheckpoint,request.checkpoint_slot,120,{}};
        state->reconstructed_checkpoint.sha256.fill(2);
        state->reconstructed_checkpoint_error=ESP_OK;
        state->reconstructed_pending.set(kReconstructedPending);
        for(size_t i=0;i<count;++i) if(i!=kReconstructedPending && i!=16)state->reconstructed_acked.set(i);
    }else if(damaged_active){
        CHECK(request.damaged->count==kDamagedObservations&&
              std::string_view(request.damaged_session_id.data())==kSid);
        CHECK(state->journal.Begin(request.domain,kDamagedObservations)==ESP_OK);
        for(unsigned i=0;i<kDamagedObservations;++i)CHECK(Feed(state->journal,i)==ESP_OK);
    }else{
        CHECK(state->journal.Begin(request.domain, kObservations+3) == ESP_OK);
        CHECK(Feed(state->journal, 0) == ESP_OK && Feed(state->journal, 0, false, true) == ESP_OK);
        CHECK(Feed(state->journal, 0) == ESP_OK);
        CHECK(Feed(state->journal, 98, true) == ESP_OK);
        for (unsigned i=1; i<kObservations; ++i) CHECK(Feed(state->journal, i) == ESP_OK);
    }
    CHECK(state->journal.Finish() == ESP_OK);
    const RecoveryJournalReplayBudget replay{budget.deadline_us, budget.cancelled, budget.context};
    esp_err_t status;
    if (Word()) {
        state->word.reset(new BoundedWordSession{});
        WordSession(state->word->remote);
        if (Local()) {
            state->descriptor.reset(new BoundedWordDescriptor{});
            state->descriptor->start_index = 17;
            WordSession(state->descriptor->remote);
            status = ValidateRecoveryLocalWordMaterial(*state->word, state->journal, replay, &state->material_policy);
        } else {
            status = ValidateRecoveryWordMaterial(*state->word, state->journal, replay, &state->material_policy);
        }
    } else {
        state->note.reset(new BoundedNoteSession{});
        NoteSession(state->note->remote);
        status = ValidateRecoveryNoteMaterial(*state->note, state->journal, replay, &state->material_policy);
    }
    CHECK(status == ESP_OK && state->material_policy.identical_duplicates == unsigned(!damaged_active&&!reconstructed_active) &&
        !state->material_policy.duplicate_observations[0] &&
        state->material_policy.duplicate_observations[1]==(!damaged_active&&!reconstructed_active));
    if (status != ESP_OK) return status;
    auto& pack = state->content_binding.packs[0];
    state->content_binding.pack_count = 1;
    Set(pack.requested_content.scope_id, kScope);
    pack.requested_content.content_revision = 5;
    pack.requested_content.sha256.fill(0xaa);
    pack.session_pack_revision = 7;
    pack.source.bytes = kBytes;
    pack.entry_count = 70;
    proof->content_source_complete = fault != Fault::kNoNativeProof;
    proof->native_state_complete = proof->contexts_rechecked = true;
    proof->local_descriptor_complete = proof->word_traversal_complete = Local();
    proof->fingerprint[0] = 9;
    if(damaged_active&&history_reads&&fault==Fault::kDamagedFingerprint)++proof->fingerprint[0];
    if (batch_active) {
        proof->fingerprint[1] = request.session.mode+1;
        if (batch_rechecking && !Second() && fault==Fault::kBatchOriginalDrift) proof->fingerprint[3]=1;
    }
    admitted_state = state.get();
    *output = std::move(state);
    return ESP_OK;
}
} // namespace

int64_t esp_timer_get_time() { return now; }
bool HashFault() { return false; }
void* heap_caps_malloc(size_t bytes, unsigned caps) {
    CHECK(caps == 3);
    if (fault==Fault::kBatchNoMemory) return nullptr;
    return std::malloc(bytes);
}
void heap_caps_free(void* value) { std::free(value); }

namespace wqn::runtime {
bool IsStorageEvidenceBootModeActive() { return fault != Fault::kWrongBoot; }
void RecoveryNativeStateDeleter::operator()(RecoveryNativeState* p) const {
    // Bounded owners normally use heap_caps_malloc. Release test-created ones
    // before the aggregate destructor releases its actual journal workspace.
    CHECK(live_originals==1);
    --live_originals;
    delete p->word.release();
    delete p->note.release();
    delete p->descriptor.release();
    delete p;
}
esp_err_t ReadRecoveryContentStateOnOwner(const RecoveryNativeStateRequest& request,
    const RecoverySessionSourceBudget& budget, RecoveryNativeStateOwner* output, RecoveryNativeStateProof* proof) {
    CHECK(!Local());
    return Originals(request, budget, output, proof);
}
esp_err_t ReadRecoveryWordTraversalStateOnOwner(const RecoveryNativeStateRequest& request,
    const RecoveryDescriptorPin& descriptor, const RecoveryWordTraversalOptions& options,
    const RecoverySessionSourceBudget& budget, RecoveryNativeStateOwner* output, RecoveryNativeStateProof* proof) {
    const bool shuffle = word_mode == word::Mode::kShuffle;
    CHECK(Local() && descriptor.expected_sha256[0] == 12 && options.has_eligibility_pin == shuffle &&
        options.eligibility_sha256[0] == (shuffle ? 13 : 0));
    return Originals(request, budget, output, proof);
}
esp_err_t RecheckRecoverySourcesOnOwner(const RecoveryNativeState& state, const RecoveryNativeStateProof& proof,
    const RecoverySessionSourceBudget& budget, RecoverySourceRecheckProof* rechecked) {
    CHECK(owner && budget.deadline_us == kDeadline && &state == admitted_state && proof.fingerprint[0] == 9);
    steps.push_back("recheck");
    if (fault == Fault::kRecheckDrift) return ESP_ERR_INVALID_STATE;
    rechecked->originals_rechecked = fault != Fault::kRecheckUnproven;
    rechecked->fingerprint = proof.fingerprint;
    if (fault == Fault::kFingerprint) rechecked->fingerprint[0]++;
    if (fault == Fault::kLateCancel) cancelled = true;
    return ESP_OK;
}
} // namespace wqn::runtime

namespace wqn::runtime {
void RecoveryCandidateAckDeleter::operator()(const RecoveryJournalRecord** records) const { delete[] records; }
bool RecoveryCandidateJournalReview::Contains(const char* id,RecoveryJournalDomain domain) const {
    return proposed && acknowledgements==1 && std::strcmp(proposed[0]->request_id(domain),id)==0;
}
esp_err_t ReviewRecoveryCandidateJournalOnOwner(const RecoveryCandidateStage&,const RecoveryNativeState& source,
    const RecoveryNativeStateProof&,const RecoveryCandidateBudget&,RecoveryCandidateJournalReview* review,RecoveryCandidateReviewSlot slot) {
    CHECK(owner && candidate_id>=0);
    if (fault==Fault::kCandidatePrefix) return ESP_ERR_INVALID_CRC;
    CHECK(batch_active ? (slot.count==2 && slot.index==unsigned(Second())) : (slot.count==1 && slot.index==0));
    const auto id=batch_active && Second() ? 98 : candidate_id;
    for (size_t i=0; i<source.journal.summary().pending; ++i) {
        const auto* pending=source.journal.record(RecoveryJournalGroup::kPending,i);
        if (pending->request_id(source.domain)==RequestId(id)) {
            review->proposed.reset(new const RecoveryJournalRecord*[1]{pending});
            review->acknowledgements=1;
            review->total_acknowledgements=batch_active ? (fault==Fault::kBatchUnknownAck ? 3:2) : 1;
            review->checkpoint_error=fault==Fault::kCandidateCheckpoint ? ESP_ERR_INVALID_CRC : ESP_OK;
            review->metadata_error=fault==Fault::kCandidateCheckpoint || fault==Fault::kCandidateMetadata ?
                ESP_ERR_INVALID_RESPONSE : ESP_OK;
            review->journal_file = {RecoveryCandidateRole::kJournal,0,400,{}};
            review->journal_file.sha256.fill(fault==Fault::kInstallBatchJournalMismatch && Second()?12:11);
            review->checkpoint_file = {RecoveryCandidateRole::kCheckpoint,slot.index,210,{}};
            review->checkpoint_file.sha256.fill(10+slot.index);
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
esp_err_t RecheckRecoveryCandidateStageOnOwner(const RecoveryCandidateStage&,const RecoveryCandidateBudget&,
    const RecoveryCandidateSink* sink) {
    CHECK(owner && !sink && candidate_id>=0);
    ++candidate_rechecks;
    if (batch_rechecking) CHECK(candidate_rechecks==3 && history_reads==2 && live_originals==0);
    return fault==Fault::kCandidateSpoolDrift || (batch_rechecking && fault==Fault::kBatchStageDrift) ?
        ESP_ERR_INVALID_CRC : ESP_OK;
}
} // namespace wqn::runtime

namespace wqn::services {
bool IsStorageServiceTask() { return owner; }
esp_err_t ExecuteStorageTransactionNamed(StorageTransaction fn, void* context, const char* name) {
    CHECK(!owner);
    steps.emplace_back(name);
    owner = true;
    batch_rechecking=std::string_view(name)=="recovery-recheck-batch";
    if (batch_rechecking) CHECK(history_reads==(batch_active?2:1));
    const auto status = fn(context);
    batch_rechecking=false;
    owner = false;
    return status;
}
esp_err_t RecheckStorageRecoveryExportOnOwner(const StorageRecoveryExportResult& exported,
    bool(*cancel)(void*), void* context, int64_t deadline) {
    CHECK(owner && deadline == kDeadline && cancel && !cancel(context));
    CHECK(exported.capture_id[0] == 5 && exported.manifest_sha256[0] == 6);
    steps.push_back("export");
    return fault == Fault::kExportDrift ||
        ((fault==Fault::kDamagedExportDrift||fault==Fault::kInstallArchiveDrift)&&history_reads)
        ? ESP_ERR_INVALID_STATE : ESP_OK;
}
esp_err_t FetchStorageRecoveryHistory(const RecoveryHistoryQuery& query, const RecoveryReceiptBudget& budget,
    const RecoveryHistorySink& sink, RecoveryHistoryProof* proof) {
    CHECK(!owner && budget.deadline_us == kDeadline);
    CHECK(query.domain == (Word() ? RecoveryHistoryDomain::kWord : RecoveryHistoryDomain::kNote));
    CHECK(std::string_view(query.session_id.data()) == ActiveSid() && std::string_view(query.user_id.data()) == kUser &&
        std::string_view(query.device_id.data()) == kDevice);
    CHECK(query.pairing_binding[0] == 19 && query.source_mac[0] == 2 &&
        query.elf_sha256[0] == 4 && query.manifest_sha256[0] == 6 &&
        query.receipt_count == (damaged_active?kDamagedObservations:Second()?1:kObservations));
    steps.push_back("history");
    ++history_reads;
    proof->http_status = 200;
    RecoveryContextPage page;
    Set(page.context_sha256, Hex('c'));
    page.complete = true;
    page.total = page.next_offset = 1;
    page.session.local_session = fault == Fault::kOrigin ? !Local() : Local();
    page.session.local_start_index = Local() ? 17 : 0;
    page.session.candidate_count = CandidateTotal();
    page.session.optional_count = Local() ? 2 : 500;
    page.session.snapshot_count = page.session.scope_count = 1;
    page.session.progress_revision = 4;
    page.session.next_sequence = Second()?99:19;
    if (reconstructed_active && !Second() && fault!=Fault::kReconstructedPendingConsumed)
        page.session.next_sequence=kReconstructedPending;
    // Actual SQL/wire values, independent of the native mapping.
    const bool dictionary = Word() && word_mode == word::Mode::kDictionary;
    const bool shuffle = Word() && word_mode == word::Mode::kShuffle;
    const char* ordering = !Word() ? "sequential_note_v1" :
        shuffle ? "pure_random_v1" : dictionary ? "lexicographic" : "sequential";
    Set(page.session.mode, shuffle ? "shuffle" : dictionary ? "dictionary" : "sequential");
    Set(page.session.ordering, fault == Fault::kOrdering ? "another" : ordering);
    Set(page.session.purpose, !Word() ? "browse" : dictionary ? "lookup" : "study");
    Set(page.session.seed, "seed-1");
    Set(page.session.scope[0], fault == Fault::kScope ? kOtherSid : kScope);
    auto status = sink.stage(page, sink.context);
    if (status != ESP_OK) return status;

    page.part = ContextPart::kPins;
    auto& pin = page.pins[0];
    Set(pin.scope_id, kScope);
    Set(pin.sha256, Hex('a'));
    pin.content_revision = 5;
    pin.pack_revision = 7;
    pin.registry_revision = fault == Fault::kRegistry ? 8 : 7;
    pin.registry_bytes = kBytes;
    pin.registry_entries = 70;
    pin.state = Word() ? RegistryState::kReady : RegistryState::kArtifact;
    status = sink.stage(page, sink.context);
    if (status != ESP_OK) return status;

    page.part = ContextPart::kCandidates;
    page.total = CandidateTotal();
    for (size_t at = 0; at < page.total; at += page.candidates.size()) {
        if (at && fault == Fault::kOmittedLastPage) break;
        page.offset = at;
        page.next_offset = std::min<size_t>(at + page.candidates.size(), page.total);
        for (size_t i = at; i < page.next_offset; ++i) {
            auto& row = page.candidates[i-at];
            row.ordinal = i;
            Set(row.scope_id, kScope);
            const char* item = i == FirstOrdinal() ? kItem : kSecondItem;
            if (fault == Fault::kCandidate && i == LastOrdinal()) item = kOtherSid;
            Set(row.item_id, item);
        }
        status = sink.stage(page, sink.context);
        if (status != ESP_OK) return status;
    }
    if (fault == Fault::kOmittedLastPage) {
        proof->candidates = CandidateTotal();
        proof->complete = true;
        return ESP_OK;
    }
    page.part = ContextPart::kReceipts;
    page.offset = 0;
    for (size_t at = 0; at < query.receipt_count; at += page.receipts.size()) {
        ++receipt_pages;
        page.total = page.next_offset = std::min(page.receipts.size(), query.receipt_count-at);
        for (size_t i = 0; i < page.total; ++i) {
            auto& row = page.receipts[i];
            row = {};
            status = sink.receipt_id(at+i, &row.request_id, sink.context);
            if (status != ESP_OK) return status;
            const auto index = Second()?98:at+i;
            const bool expected_id = std::string_view(row.request_id.data()) == RequestId(index);
            if (fault == Fault::kWrongReceiptId && index == 0) Set(row.request_id, RequestId(90));
            const unsigned pending_index=reconstructed_active?kReconstructedPending:2;
            row.state = index==pending_index || (Second() && fault==Fault::kBatchSecondReceiptMissing) ? ReceiptState::kMissing :
                index == 16 ? ReceiptState::kConflict : ReceiptState::kFound;
            if (index==pending_index && fault==Fault::kReconstructedPendingFound) row.state=ReceiptState::kFound;
            if (index==pending_index && fault==Fault::kReconstructedPendingConflict) row.state=ReceiptState::kConflict;
            row.sequence = fault == Fault::kReceiptSequence && index == 0 ? 19 : index;
            Set(row.item_id, fault == Fault::kWrongReceiptItem && index == 0 ? kSecondItem : kItem);
            Set(row.observation_id,fault==Fault::kDamagedReceiptIdentity ||
                (fault==Fault::kInstallDifferentReceipt && index==0)?kSecondItem:kItem);
            Set(row.action, fault == Fault::kReceiptAction && index == 0 ? "unknown" : Action());
            Set(row.occurred_at, fault == Fault::kReceiptTime && index == 0 ?
                "2026-11-20T00:15:00.011Z" : kSameInstant);
            if (!expected_id) return ESP_ERR_INVALID_ARG; // Real wire rejects duplicate IDs.
        }
        status = sink.stage(page, sink.context);
        if (status != ESP_OK) return status;
    }
    proof->context_sha256 = page.context_sha256;
    proof->pins = 1;
    proof->candidates = CandidateTotal();
    proof->receipts = query.receipt_count;
    proof->complete = fault != Fault::kIncomplete;
    if (fault == Fault::kCancelled || (Second() && fault==Fault::kBatchCancel)) cancelled = true;
    if (fault == Fault::kTimeout) now = budget.deadline_us;
    return ESP_OK;
}
} // namespace wqn::services

namespace {
StorageRecoveryVerificationResult Test(std::string_view name, Fault injection, RecoveryVerificationKind domain, esp_err_t expected,
    RecoveryVerificationPhase phase, bool history=false, bool recheck=false,
    word::Mode mode=word::Mode::kSequential, RecoveryJournalCopyRole role=RecoveryJournalCopyRole::kPrimary,
    int proposed_id=-1, esp_err_t candidate_status=ESP_ERR_NOT_FOUND,bool damaged=false) {
    ++cases;
    label = name;
    fault = injection;
    kind = domain;
    word_mode = mode;
    journal_role = role;
    candidate_id = proposed_id;
    damaged_active=damaged;
    history_reads=0;
    candidate_rechecks = 0;
    now = 1000000;
    owner = fault == Fault::kOnOwner;
    cancelled = false;
    steps.clear();
    admitted_state = nullptr;
    StorageRecoveryExportResult exported;
    exported.source_complete = exported.commit_acknowledged = exported.identity_available = true;
    exported.logical_manifest_verified = fault != Fault::kUnverifiedExport;
    exported.capture_id[0] = 5;
    exported.manifest_sha256[0] = 6;
    exported.transcript_sha256[0] = 7;
    exported.mac[0] = 2;
    exported.firmware_elf_sha256[0] = 4;
    StorageRecoveryVerificationRequest request;
    request.kind = domain;
    request.mode = ModeByte();
    Set(request.user_id, kUser);
    Set(request.device_id, kDevice);
    Set(request.expected_session_id, fault == Fault::kWrongSession ? kOtherSid : kSid);
    request.capture_id = exported.capture_id;
    if (fault == Fault::kWrongCapture) request.capture_id[1] = 1;
    request.manifest_sha256 = exported.manifest_sha256;
    request.session.sha256[0] = 10;
    request.journal.role = role;
    request.journal.sha256[0] = 11;
    RecoveryDamagedJournalSelection selection;
    if(damaged){
        selection.count=kDamagedObservations;
        for(unsigned i=0;i<selection.count;++i){
            Set(selection.pins[i].request_id,RequestId(i));
            Set(selection.pins[i].receipt_id,kItem);
        }
        request.damaged=&selection;
        exported.outbox_inspection_error=ESP_OK;
        exported.outbox[Word()?0:1].damaged_frames_scanned=fault!=Fault::kDamagedUnheld;
    }
    if (Local()) request.descriptor.sha256[0] = 12;
    if (Local() && word_mode == word::Mode::kShuffle && fault != Fault::kMissingEligibility)
        request.eligibility.sha256[0] = 13;
    const auto poll = [](void* context) { return *static_cast<bool*>(context); };
    StorageRecoveryVerificationResult result;
    result.complete = true;
    result.found_receipts = 500;
    RecoveryCandidateStage staged;
    staged.staged = true;
    staged.source = {exported.capture_id,exported.mac,exported.firmware_elf_sha256};
    staged.source_manifest_sha256 = exported.manifest_sha256;
    staged.wire_bytes = 1024;
    staged.wire_sha256.fill(7);
    staged.candidate.manifest_sha256.fill(8);
    staged.candidate.domain = Word()?RecoveryCandidateDomain::kWord:RecoveryCandidateDomain::kNote;
    if (fault == Fault::kCandidateOtherExport) staged.source_manifest_sha256[0] ^= 1;
    RecoveryInstallPlan material;
    RecoveryInstallEvidence install_evidence;
    material.bytes=10;
    const auto status = RunStorageRecoveryVerification(request, exported, poll, &cancelled,
        fault == Fault::kBudget ? kDeadline+1 : kDeadline, &result,proposed_id<0 ? nullptr : &staged,&material,&install_evidence);
    CHECK(status == expected && result.error == expected && result.phase == phase);
    CHECK((std::find(steps.begin(), steps.end(), "history") != steps.end()) == history);
    CHECK((std::find(steps.begin(), steps.end(), damaged?"recovery-recheck-originals":"recheck") != steps.end()) == recheck);
    if (expected == ESP_OK) {
        const bool recheck_archive=proposed_id>=0 && candidate_status==ESP_OK &&
            fault!=Fault::kCandidateCheckpoint && fault!=Fault::kCandidateMetadata;
        if(damaged) CHECK((steps==std::vector<std::string_view>{"recovery-admit-originals","export","native",
            "history","recovery-recheck-originals","export","native"}));
        else if(recheck_archive) CHECK((steps == std::vector<std::string_view>{"recovery-admit-originals", "export",
            "native", "history", "recovery-recheck-originals", "recheck", "export"}));
        else CHECK((steps == std::vector<std::string_view>{"recovery-admit-originals", "export", "native",
            "history", "recovery-recheck-originals", "recheck"}));
        CHECK(result.complete && result.http_status == 200 && result.manifest_sha256 == exported.manifest_sha256 &&
            result.originals_fingerprint[0] == 9 && result.context_sha256[0] == 'c');
        CHECK(result.pins == 1 && result.retained_candidates == 2 && result.historical_candidates == CandidateTotal() &&
            result.server_next_sequence == 19);
        CHECK(result.candidate_reviewed == (proposed_id>=0) && result.candidate_journal_error == candidate_status);
        CHECK(result.candidate_acknowledgements == (candidate_status==ESP_OK ? 1 : 0));
        const auto checkpoint_status = fault==Fault::kCandidateCheckpoint ? ESP_ERR_INVALID_CRC : ESP_OK;
        CHECK(result.candidate_checkpoint_error == (candidate_status==ESP_OK ? checkpoint_status : ESP_ERR_NOT_FOUND));
        const auto metadata_status=fault==Fault::kCandidateCheckpoint || fault==Fault::kCandidateMetadata ?
            ESP_ERR_INVALID_RESPONSE : ESP_OK;
        CHECK(result.candidate_metadata_error == (candidate_status==ESP_OK ? metadata_status : ESP_ERR_NOT_FOUND));
        const bool plan_ready=recheck_archive && fault!=Fault::kInstallArchiveDrift && fault!=Fault::kInstallWrongTarget;
        const std::array<uint8_t,32> empty{};
        CHECK(result.dispositions_sha256!=empty);
        CHECK(result.install_targets==(plan_ready?2:0) && (result.install_plan_sha256!=empty)==plan_ready);
        CHECK(result.install_plan_error==(plan_ready?ESP_OK:recheck_archive?ESP_ERR_INVALID_STATE:ESP_ERR_NOT_FOUND));
        CHECK(plan_ready ? (material.bytes>0 && material.sha256==result.install_plan_sha256) : material.bytes==0);
        CHECK(plan_ready ? (install_evidence.Complete(1) && install_evidence.count(0)==kObservations) :
                           install_evidence.size()==0);
        CHECK(candidate_rechecks == unsigned(candidate_status==ESP_OK || fault==Fault::kCandidateSpoolDrift));
        CHECK(result.found_receipts == (damaged?kDamagedObservations-1:kObservations-2) &&
            result.missing_receipts == 1 && result.conflicting_receipts == unsigned(!damaged) &&
            result.duplicate_observations == unsigned(!damaged) && result.other_session_observations == unsigned(!damaged) &&
            result.damaged_observations==(damaged?kDamagedObservations:0));
    } else {
        CHECK(!result.complete && result.manifest_sha256[0] == 0 && result.originals_fingerprint[0] == 0 &&
            result.context_sha256[0] == 0 && result.pins == 0 && result.retained_candidates == 0 &&
            result.historical_candidates == 0 && result.server_next_sequence == 0 && result.found_receipts == 0 &&
            result.missing_receipts == 0 && result.conflicting_receipts == 0 && result.duplicate_observations == 0 &&
            result.other_session_observations == 0 && !result.candidate_reviewed &&
            result.candidate_acknowledgements == 0 && result.candidate_checkpoint_error == ESP_ERR_NOT_FOUND &&
            result.candidate_metadata_error == ESP_ERR_NOT_FOUND && result.install_targets == 0 &&
            result.install_plan_error==ESP_ERR_NOT_FOUND);
        const std::array<uint8_t,32> empty{};
        CHECK(result.install_plan_sha256==empty && result.dispositions_sha256==empty);
        CHECK(material.bytes==0 && install_evidence.size()==0);
    }
    damaged_active=false;
    return result;
}
void BatchTest(std::string_view name,Fault which,esp_err_t expected,bool swapped_pin=false,
    bool reconstructed=false,bool note=false)
{
    ++cases;
    label=name;
    fault=which;
    batch_active=!note; batch_rechecking=false;
    reconstructed_active=reconstructed;
    kind=note?RecoveryVerificationKind::kNote:RecoveryVerificationKind::kServerWord;
    word_mode=word::Mode::kSequential;
    journal_role=RecoveryJournalCopyRole::kPrimary;
    candidate_id=1;
    candidate_rechecks=history_reads=receipt_pages=0;
    now=1000000;
    owner=cancelled=false;
    steps.clear();

    StorageRecoveryExportResult exported;
    exported.source_complete=exported.commit_acknowledged=exported.identity_available=exported.logical_manifest_verified=true;
    exported.capture_id[0]=5;
    exported.manifest_sha256[0]=6;
    exported.transcript_sha256[0]=7;
    exported.mac[0]=2;
    exported.firmware_elf_sha256[0]=4;
    StorageRecoveryVerificationRequest request;
    request.kind=kind;
    Set(request.user_id,kUser); Set(request.device_id,kDevice);
    request.capture_id=exported.capture_id; request.manifest_sha256=exported.manifest_sha256;
    request.journal.sha256[0]=11;
    request.session.sha256[0]=10;
    Set(request.expected_session_id,kSid);
    StorageRecoveryVerificationPlan plan;
    plan.candidate_manifest_sha256[0]=0x51;
    plan.reconstructed=reconstructed;
    CHECK(plan.Add(request));
    if (!note) {
        request.mode=2;
        request.session.sha256[0]=12;
        Set(request.expected_session_id,kOtherSid);
        CHECK(plan.Add(request));
    }
    RecoveryCandidateStage stage;
    stage.staged=true;
    stage.source={exported.capture_id,exported.mac,exported.firmware_elf_sha256};
    stage.source_manifest_sha256=exported.manifest_sha256;
    stage.candidate.manifest_sha256=plan.candidate_manifest_sha256;
    stage.candidate.domain=note?RecoveryCandidateDomain::kNote:RecoveryCandidateDomain::kWord;
    stage.transfer.reconstructed=reconstructed;
    stage.transfer.files=plan.sessions+(reconstructed?4:3);
    stage.source_observations=kObservations+(note?0:1);
    stage.wire_bytes=2048;
    stage.wire_sha256.fill(0x52);
    if (swapped_pin) stage.candidate.manifest_sha256[0]^=1;
    const auto poll=[](void*) { return cancelled; };
    StorageRecoveryVerificationResult result;
    result.verified_sessions=80;
    result.complete=true;
    RecoveryInstallPlan material;
    RecoveryInstallEvidence install_evidence;
    material.bytes=10;
    const auto error=RunStorageRecoveryVerificationBatch(plan,exported,poll,nullptr,kDeadline,&result,stage,&material,&install_evidence);
    CHECK(error==expected && result.error==expected && live_originals==0);
    if (expected==ESP_OK && reconstructed) {
        CHECK(result.reconstructed && result.complete && result.verified_sessions==plan.sessions &&
            result.other_session_observations==0 && result.candidate_acknowledgements==stage.source_observations-2 &&
            result.missing_receipts==1 && result.conflicting_receipts==1);
        CHECK(receipt_pages==(note?2:3) && result.install_targets==plan.sessions+1 &&
            material.bytes>0 && install_evidence.Complete(plan.sessions) &&
            install_evidence.size()==stage.source_observations);
    } else if (expected==ESP_OK) {
        CHECK(result.complete && result.verified_sessions==2 && result.candidate_acknowledgements==2 &&
            result.other_session_observations==0 && result.found_receipts==17 && result.duplicate_observations==1 &&
            result.candidate_metadata_error==ESP_OK && candidate_rechecks==3 && result.originals_fingerprint[0]!=0 &&
            result.candidate_manifest_sha256==stage.candidate.manifest_sha256 && result.candidate_wire_sha256==stage.wire_sha256 &&
            std::string_view(result.context_sha256.data()).size()==64 && result.context_sha256[0]!=0);
        const bool plan_ready=which!=Fault::kInstallBatchJournalMismatch;
        const std::array<uint8_t,32> empty{};
        CHECK(result.dispositions_sha256!=empty);
        CHECK(result.install_targets==(plan_ready?3:0) && (result.install_plan_sha256!=empty)==plan_ready);
        CHECK(result.install_plan_error==(plan_ready?ESP_OK:ESP_ERR_INVALID_STATE));
        CHECK(plan_ready ? (material.bytes>0 && material.sha256==result.install_plan_sha256) : material.bytes==0);
        CHECK(plan_ready ? (install_evidence.Complete(2) && install_evidence.count(0)==kObservations &&
            install_evidence.count(1)==1) : install_evidence.size()==0);
    } else {
        CHECK(!result.complete && result.verified_sessions==0 && result.candidate_acknowledgements==0 &&
            result.found_receipts==0 && result.originals_fingerprint[0]==0 &&
            result.candidate_manifest_sha256[0]==0 && result.candidate_wire_sha256[0]==0);
        CHECK(material.bytes==0 && install_evidence.size()==0);
        if (which==Fault::kBatchOriginalDrift) CHECK(candidate_rechecks==(reconstructed?0:2) && history_reads==2);
        if (swapped_pin || which==Fault::kBatchNoMemory) CHECK(steps.empty());
    }
    batch_active=reconstructed_active=false;
}
} // namespace

int main() {
    using K = RecoveryVerificationKind;
    using P = RecoveryVerificationPhase;
    for(const auto& [name,kind,fault,error,phase,history,recheck]:{
        std::tuple{"damaged Note read-only with one missing receipt",K::kNote,Fault::kNone,ESP_OK,P::kComplete,true,true},
        std::tuple{"damaged local shuffle verifies frozen round",K::kLocalWord,Fault::kNone,ESP_OK,P::kComplete,true,true},
        std::tuple{"damaged source fingerprint changes after history",K::kNote,Fault::kDamagedFingerprint,ESP_ERR_INVALID_STATE,P::kRecheck,true,true},
        std::tuple{"damaged export changes after history",K::kNote,Fault::kDamagedExportDrift,ESP_ERR_INVALID_STATE,P::kRecheck,true,true},
        std::tuple{"damaged receipt mismatch with local bytes",K::kServerWord,Fault::kReceiptTime,ESP_ERR_INVALID_RESPONSE,P::kHistory,true,false},
        std::tuple{"damaged receipt canonical identity changes",K::kNote,Fault::kDamagedReceiptIdentity,ESP_ERR_INVALID_RESPONSE,P::kHistory,true,false},
        std::tuple{"damaged request lacks archive hold",K::kNote,Fault::kDamagedUnheld,ESP_ERR_INVALID_STATE,P::kExport,false,false},
    }) Test(name,fault,kind,error,phase,history,recheck,kind==K::kLocalWord?word::Mode::kShuffle:word::Mode::kSequential,
        RecoveryJournalCopyRole::kPrimary,-1,ESP_ERR_NOT_FOUND,true);
    Test("server word and two receipt batches", Fault::kNone, K::kServerWord, ESP_OK, P::kComplete, true, true);
    Test("word local segment", Fault::kNone, K::kLocalWord, ESP_OK, P::kComplete, true, true);
    Test("word local shuffle", Fault::kNone, K::kLocalWord, ESP_OK, P::kComplete, true, true, word::Mode::kShuffle);
    Test("shuffle eligibility required", Fault::kMissingEligibility, K::kLocalWord, ESP_ERR_INVALID_ARG, P::kExport,
        false, false, word::Mode::kShuffle);
    Test("server dictionary", Fault::kNone, K::kServerWord, ESP_OK, P::kComplete, true, true, word::Mode::kDictionary);
    Test("note", Fault::kNone, K::kNote, ESP_OK, P::kComplete, true, true);
    Test("note interrupted journal", Fault::kNone, K::kNote, ESP_OK, P::kComplete, true, true,
        word::Mode::kSequential, RecoveryJournalCopyRole::kInterrupted);
    Test("temporary role rejected", Fault::kNone, K::kNote, ESP_ERR_INVALID_ARG, P::kExport, false, false,
        word::Mode::kSequential, RecoveryJournalCopyRole::kTemporary);
    for (const auto& [name,fault,id,error] : {
        std::tuple{"candidate has authenticated receipt",Fault::kNone,1,ESP_OK},
        std::tuple{"authenticated journal has a wrong checkpoint",Fault::kCandidateCheckpoint,1,ESP_OK},
        std::tuple{"authenticated journal and checkpoint with mismatched metadata",Fault::kCandidateMetadata,1,ESP_OK},
        std::tuple{"candidate receipt missing",Fault::kNone,2,ESP_ERR_INVALID_RESPONSE},
        std::tuple{"candidate receipt conflicting",Fault::kNone,16,ESP_ERR_INVALID_RESPONSE},
        std::tuple{"candidate source prefix invalid",Fault::kCandidatePrefix,1,ESP_ERR_INVALID_CRC},
        std::tuple{"candidate drifts during HTTPS",Fault::kCandidateSpoolDrift,1,ESP_ERR_INVALID_CRC},
    }) Test(name,fault,K::kNote,ESP_OK,P::kComplete,true,true,word::Mode::kSequential,
            RecoveryJournalCopyRole::kPrimary,id,error);
    Test("candidate from different capture manifest",Fault::kCandidateOtherExport,K::kNote,
        ESP_ERR_INVALID_STATE,P::kExport,false,false,word::Mode::kSequential,RecoveryJournalCopyRole::kPrimary,1);
    Test("boot required", Fault::kWrongBoot, K::kNote, ESP_ERR_INVALID_STATE, P::kExport);
    Test("network cannot run on storage owner", Fault::kOnOwner, K::kNote, ESP_ERR_INVALID_STATE, P::kExport);
    Test("capture mismatch", Fault::kWrongCapture, K::kNote, ESP_ERR_INVALID_STATE, P::kExport);
    Test("confirmed session differs from original", Fault::kWrongSession, K::kNote,
        ESP_ERR_INVALID_STATE, P::kOriginals);
    Test("unverified delivery", Fault::kUnverifiedExport, K::kNote, ESP_ERR_INVALID_STATE, P::kExport);
    Test("absolute budget", Fault::kBudget, K::kNote, ESP_ERR_INVALID_ARG, P::kExport);
    Test("export bytes changed", Fault::kExportDrift, K::kNote, ESP_ERR_INVALID_STATE, P::kExport);
    Test("native reads fail", Fault::kReadFailure, K::kNote, ESP_ERR_INVALID_CRC, P::kOriginals);
    Test("native proof required", Fault::kNoNativeProof, K::kNote, ESP_ERR_INVALID_STATE, P::kOriginals);
    for (const auto& [name, failure] : {
        std::pair{"scope mismatch", Fault::kScope}, {"origin mismatch", Fault::kOrigin},
        {"ordering mismatch", Fault::kOrdering}, {"wrong registry revision", Fault::kRegistry},
        {"wrong retained candidate", Fault::kCandidate}, {"omitted last candidate page", Fault::kOmittedLastPage},
        {"wrong receipt id", Fault::kWrongReceiptId}, {"wrong receipt item", Fault::kWrongReceiptItem},
        {"different receipt instant", Fault::kReceiptTime}, {"wrong receipt sequence", Fault::kReceiptSequence},
        {"wrong receipt action", Fault::kReceiptAction}, {"incomplete terminal proof", Fault::kIncomplete},
    }) {
        Test(name, failure, K::kServerWord, ESP_ERR_INVALID_RESPONSE, P::kHistory, true);
    }
    Test("cancel after HTTPS", Fault::kCancelled, K::kNote, ESP_ERR_INVALID_STATE, P::kRecheck, true);
    Test("timeout after HTTPS", Fault::kTimeout, K::kNote, ESP_ERR_TIMEOUT, P::kRecheck, true);
    Test("recheck drift", Fault::kRecheckDrift, K::kNote, ESP_ERR_INVALID_STATE, P::kRecheck, true, true);
    Test("recheck proof required", Fault::kRecheckUnproven, K::kNote, ESP_ERR_INVALID_STATE, P::kRecheck, true, true);
    Test("fingerprint mismatch", Fault::kFingerprint, K::kNote, ESP_ERR_INVALID_STATE, P::kRecheck, true, true);
    Test("late cancel after recheck", Fault::kLateCancel, K::kNote, ESP_ERR_INVALID_STATE, P::kRecheck, true, true);
    BatchTest("batch Word two modes",Fault::kNone,ESP_OK);
    BatchTest("batch plan requires one identical shared journal target",Fault::kInstallBatchJournalMismatch,ESP_OK);
    BatchTest("WQC2 Word reconciles 18 receipts over two pages and one other checkpoint",Fault::kNone,ESP_OK,false,true);
    BatchTest("WQC2 Note reconciles a single checkpoint across receipt pages",Fault::kNone,ESP_OK,false,true,true);
    BatchTest("WQC2 pending fact cannot hold an accepted receipt",Fault::kReconstructedPendingFound,ESP_ERR_INVALID_RESPONSE,false,true);
    BatchTest("WQC2 pending fact cannot hold a conflicting receipt",Fault::kReconstructedPendingConflict,ESP_ERR_INVALID_RESPONSE,false,true);
    BatchTest("WQC2 missing receipt cannot reopen a consumed sequence",Fault::kReconstructedPendingConsumed,ESP_ERR_INVALID_RESPONSE,false,true);
    BatchTest("WQC2 missing ACK in second scope discards evidence",Fault::kBatchSecondReceiptMissing,ESP_ERR_INVALID_RESPONSE,false,true);
    BatchTest("WQC2 checkpoint mismatch avoids network and installation",Fault::kReconstructedWrongCheckpoint,ESP_ERR_INVALID_CRC,false,true);
    BatchTest("WQC2 earlier source changed during online review",Fault::kBatchOriginalDrift,ESP_ERR_INVALID_STATE,false,true);
    BatchTest("no PSRAM for batch snapshots",Fault::kBatchNoMemory,ESP_ERR_NO_MEM);
    BatchTest("batch cannot publish an ACK outside the confirmed sessions",Fault::kBatchUnknownAck,ESP_ERR_INVALID_RESPONSE);
    BatchTest("batch second receipt missing discards the first result",Fault::kBatchSecondReceiptMissing,ESP_ERR_INVALID_RESPONSE);
    BatchTest("batch earlier original changed after second HTTPS round",Fault::kBatchOriginalDrift,ESP_ERR_INVALID_STATE);
    BatchTest("batch spooled candidate changed in final recheck",Fault::kBatchStageDrift,ESP_ERR_INVALID_CRC);
    BatchTest("batch late cancellation clears the durable evidence result",Fault::kBatchCancel,ESP_ERR_INVALID_STATE);
    BatchTest("confirm one candidate and then substitute another",Fault::kNone,ESP_ERR_INVALID_STATE,true);
    const auto install=[&](const char* name,Fault injection,RecoveryJournalCopyRole role=RecoveryJournalCopyRole::kPrimary) {
        return Test(name,injection,K::kNote,ESP_OK,P::kComplete,true,true,word::Mode::kSequential,role,1,ESP_OK);
    };
    const auto base=install("exact two-target plan leaves held facts intact",Fault::kNone);
    // Independent hashlib/struct vectors for the exact Note transcript.
    const auto hex=[](const auto& bytes) {
        constexpr char digits[]="0123456789abcdef";
        std::string result;
        for (uint8_t value:bytes) {
            result+=digits[value>>4];
            result+=digits[value&15];
        }
        return result;
    };
    CHECK(hex(base.dispositions_sha256)=="2b49b28ded92021a77632685ce56357af299624c9b52b23072e9f7b2ef7c4dd1");
    CHECK(hex(base.install_plan_sha256)=="ccddb46791112de899899c8395712c72438d982c57e717766fdd1d369cef42e8");
    const auto replay=install("same plan is deterministic",Fault::kNone);
    CHECK(base.install_plan_sha256==replay.install_plan_sha256 && base.dispositions_sha256==replay.dispositions_sha256);
    install("archive changed outside selected original leaves plan unavailable",Fault::kInstallArchiveDrift);
    install("native path mismatch leaves plan unavailable",Fault::kInstallWrongTarget);
    const auto original=install("plan pins the rollback bytes",Fault::kInstallRollbackDigest);
    CHECK(original.install_plan_sha256!=base.install_plan_sha256 && original.dispositions_sha256==base.dispositions_sha256);
    const auto receipt=install("plan pins the authenticated receipt identity",Fault::kInstallDifferentReceipt);
    CHECK(receipt.install_plan_sha256!=base.install_plan_sha256 && receipt.dispositions_sha256!=base.dispositions_sha256);
    const auto absence=install("plan pins prior absence using verified backup",Fault::kInstallMissingPrimary,
        RecoveryJournalCopyRole::kBackup);
    CHECK(absence.install_plan_sha256!=base.install_plan_sha256);
    std::printf("Recovery verification: %u cases, %u checks, %u failures (host ports; NOT HIL)\n", cases, checks, failures);
    return failures != 0;
}
