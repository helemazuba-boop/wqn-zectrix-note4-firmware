#define main CandidateTransportFixtureMain
#include "recovery_candidate.cpp"
#undef main

#include <cerrno>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_rom_crc.h"

#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_candidate_journal.h"
#include "runtime/storage_repair_intent.h"
#include "runtime/storage_schema.h"
#include "runtime/recovery_install_material.h"
#include "runtime/recovery_reconstructed_sources.h"
#include "services/storage_recovery_candidate.h"
#include "services/storage_recovery_export.h"

using namespace wqn::services;
namespace wqn {
std::vector<uint8_t> EncodeWordForTest(const PersistedWordSession&);
std::vector<uint8_t> EncodeNoteForTest(const PersistedNoteSession&);
}

namespace {
constexpr char kA[] = "/storage/r08cand-a.wqc";
constexpr char kB[] = "/storage/r08cand-b.wqc";
constexpr char kOriginal[] = "/storage/wout.rec";
constexpr char kTarget[] = "/storage/nout.v1";
constexpr char kMissingTarget[] = "/storage/nses.v1";
constexpr char kRepair[] = "/storage/r08repair-v2.txn";
constexpr char kRepairDraft[] = "/storage/r08repair-v2.tmp";
constexpr char kInstallDraft[] = "/storage/r08install.tmp";
constexpr char kPriorFormat[] = "/storage/r08repair.txn";
constexpr char kWordTarget[] = "/storage/wout.v1";
constexpr int64_t kDeadline = 100000000;
enum class Fault { kNone, kCapacity, kCapacityQuery, kWrite, kNoSpace, kZeroWrite, kInterrupt, kFlush,
    kWriterClose, kReaderClose, kVerifyBytes, kReadbackShort, kReadbackStat, kAbortCleanup,
    kOwner, kBoot, kRaw, kLease, kMount, kCancel, kExpired, kInputTruncate, kEnd, kLateCancel, kReenter,
    kArchiveDrift, kUsbAck, kRepairPending, kRepairUnreadable, kRename, kPublishedDamage,
    kRenameCommitted, kInstallTargetDamage };
Fault fault;
StorageRepairIntent durable;
unsigned record_calls = 0, record_interrupt = 0;
bool record_persists_on_interrupt = false;
unsigned lease_depth = 0;

bool cancelled = false, interactive = false;
unsigned export_recheck_count = 0;
unsigned created = 0, reserved = 0, fsyncs = 0, writes = 0;
std::string receiving, sent;
size_t from_usb = 0;
std::map<std::string,Bytes> files;
struct Handle { std::string name; bool writable; size_t offset; };
std::map<int,Handle> handles;
int next_fd = 10;
StorageEvidenceIdentity source;
std::array<uint8_t,32> source_manifest;
RecoveryCandidateStage accepted;
const Bytes originals{3,1,4,1,5,9};

void Check(bool value, const char* name)
{
    ++checks;
    if (!value) {
        ++failures;
        std::printf("FAIL candidate-stage [%u]: %s\n",unsigned(fault),name);
    }
}

bool Cancelled(void*) { return cancelled; }
RecoveryCandidateBudget Budget() { return {kDeadline,Cancelled,nullptr}; }

std::string Encode(const uint8_t* data, size_t size)
{
    const char* digits = "0123456789abcdef";
    std::string text;
    for (size_t i = 0; i < size; ++i) {
        text += digits[data[i] >> 4];
        text += digits[data[i] & 15];
    }
    return text;
}

void Prepare(Fault next = Fault::kNone)
{
    fault = next;
    cancelled = false;
    now_us = 10;
    receiving.clear();
    sent.clear();
    from_usb = 0;
    export_recheck_count=0;
    created = reserved = fsyncs = writes = 0;
    hash_calls = hash_fault = 0;
    record_calls = record_interrupt = 0;
    record_persists_on_interrupt = false;
}

struct InputPort {
    const Input& data;
    size_t offset = 0;
    unsigned reads = 0;
    bool ended = false;
    static esp_err_t Read(uint8_t* out, size_t size, size_t* count, void* pointer) {
        auto& input = *static_cast<InputPort*>(pointer);
        if (fault == Fault::kReenter)
            Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_ERR_INVALID_STATE,
                "same-owner callbacks cannot access pending spool");
        ++input.reads;
        if (fault == Fault::kCancel && input.offset > 120) cancelled = true;
        if (fault == Fault::kExpired && input.offset > 120) now_us = kDeadline;
        const size_t left = input.data.bytes.size()-input.offset;
        *count = fault == Fault::kInputTruncate && left < 200 ? 0 : std::min({size, left, size_t(97)});
        std::copy_n(input.data.bytes.data()+input.offset,*count,out);
        input.offset += *count;
        return ESP_OK;
    }
    static esp_err_t End(void* pointer) {
        auto& input = *static_cast<InputPort*>(pointer);
        input.ended = true;
        if (fault == Fault::kLateCancel) cancelled = true;
        return fault == Fault::kEnd ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
    }
    RecoveryCandidateInput Source(uint32_t bytes) { return {bytes,Read,End,this}; }
};

StorageRecoveryExportResult Export()
{
    StorageRecoveryExportResult exported;
    exported.error = exported.transfer_error = exported.source_error = ESP_OK;
    exported.logical_manifest_verified = exported.commit_acknowledged = exported.source_complete =
        exported.identity_available = true;
    exported.capture_id = source.capture_id;
    exported.mac = source.mac;
    exported.firmware_elf_sha256 = source.firmware_elf_sha256;
    exported.manifest_sha256 = source_manifest;
    return exported;
}

std::string Challenge(uint8_t nonce = 0x11)
{
    std::array<uint8_t,16> raw;
    raw.fill(nonce);
    return Encode(raw.data(),raw.size());
}

std::string Frames(const Input& data, std::string challenge = Challenge())
{
    char number[16];
    std::snprintf(number,sizeof(number),"%08x",unsigned(data.bytes.size()));
    auto line = "WQCS1 P " + challenge + (data.identity.domain == RecoveryCandidateDomain::kNote ? " N " : " W ") +
        number + " " + Encode(data.identity.manifest_sha256.data(),32) + "\r\n";
    for (size_t offset = 0; offset < data.bytes.size();) {
        const auto count = std::min(size_t(192),data.bytes.size()-offset);
        std::snprintf(number,sizeof(number),"%08x",unsigned(offset));
        line += std::string("WQCS1 D ") + number + " " + Encode(data.bytes.data()+offset,count) + "\n";
        offset += count;
    }
    return line + "WQCS1 E " + challenge + "\n";
}

void StageCase(const Input& data, Fault next, esp_err_t expected, int wire_delta = 0)
{
    Prepare(next);
    const auto before = files;
    RecoveryCandidateStage output = accepted;
    InputPort port{data};
    const auto status = StageRecoveryCandidateOnOwner(source,source_manifest,data.identity,
        port.Source(data.bytes.size()+wire_delta),Budget(),&output);
    Check(status == expected,"exact stage result");
    Check(files.at(kOriginal) == originals && handles.empty(),"originals identical and handles closed");
    if (expected == ESP_OK) {
        Check(output.staged && output.transfer.transport_complete && output.transfer.files == data.files.size() &&
            port.ended && output.wire_sha256 == Hash(data.bytes) && output.wire_bytes == data.bytes.size(),
            "only fully accepted, synchronized and read-back spool yields its receipt");
        Check(fsyncs == 1 && created == 1 && files.size() == 2,"one new spool and no leftover draft or older spool");
        Check(files.count(kA) ? files.at(kA) == data.bytes : files.at(kB) == data.bytes,
            "opaque spool byte-compares exactly to the input");
        if (accepted.staged && accepted.wire_sha256 != output.wire_sha256)
            Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_ERR_INVALID_STATE,
                "superseded receipt cannot name new spool");
        accepted = output;
    } else {
        Check(output.staged == accepted.staged && output.wire_sha256 == accepted.wire_sha256,
            "failed stage preserves previous receipt");
        if (next != Fault::kAbortCleanup) Check(files.size() == 2,"failed draft was removed");
        if (next == Fault::kCapacity || next == Fault::kCapacityQuery || next == Fault::kRaw)
            Check(port.reads == 0 && created == 0,"capacity and recovery admission precede reading or opening");
        if (next == Fault::kRepairPending || next == Fault::kRepairUnreadable)
            Check(port.reads == 0 && writes == 0 && files == before,
                "pending or unreadable repair preserves every staged and original byte");
        if (wire_delta) Check(created == 0,"declared frame length checked before creating spool");
    }
    if (accepted.staged) {
        Prepare();
        Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_OK,
            "previously accepted spool independently rechecks");
    }
}
constexpr char kSid[] = "11111111-1111-1111-1111-111111111111";
constexpr char kOtherSid[] = "22222222-2222-2222-2222-222222222222";
constexpr char kItem[] = "33333333-3333-3333-3333-333333333333";
constexpr char kTime[] = "2026-11-21T01:02:03Z";

std::string Id(unsigned slot) { return "staged-journal-"+std::to_string(slot); }

Bytes NativeRow(bool note,unsigned id,unsigned kind,bool other=false,bool native_ack=false)
{
    const size_t offset = note ? 30 : 24;
    Bytes row(note?kRecoveryNoteRecordBytes:kRecoveryWordRecordBytes);
    std::memcpy(row.data(),note?"QNOB":"WQOB",4);
    row[4] = 1;
    row[6] = kind;
    if (kind==1 || native_ack) {
        row[7] = 1;
        row[note?10:12] = id;
        row[note?26:20] = id;
        if (note) row[18] = id+1;
    }
    const auto request = Id(id);
    std::copy(request.begin(),request.end(),row.begin()+offset);
    if (kind==1) {
        std::memcpy(row.data()+offset+65,other?kOtherSid:kSid,36);
        std::memcpy(row.data()+offset+102,kItem,36);
        std::memcpy(row.data()+offset+139,kTime,sizeof(kTime));
    }
    const uint32_t crc = esp_rom_crc32_le(UINT32_MAX,row.data(),row.size()-4)^UINT32_MAX;
    std::memcpy(row.data()+row.size()-4,&crc,4);
    return row;
}

void JournalCases(bool note)
{
    const auto domain = note ? RecoveryJournalDomain::kNote : RecoveryJournalDomain::kWord;
    auto original = std::make_unique<RecoveryNativeState>();
    original->domain = domain;
    if (note) {
        original->note.reset(new(std::malloc(sizeof(wqn::BoundedNoteSession))) wqn::BoundedNoteSession{});
        Check(original->note->remote.session_id.assign(kSid,36),"original Note SID");
    } else {
        original->word.reset(new(std::malloc(sizeof(wqn::BoundedWordSession))) wqn::BoundedWordSession{});
        Check(original->word->remote.session_id.assign(kSid,36),"original Word SID");
    }
    const Bytes rows[] = {NativeRow(note,5,1), NativeRow(note,3,1), NativeRow(note,4,1,true),
                          NativeRow(note,1,1), NativeRow(note,1,2,false,true),
                          NativeRow(note,2,1), NativeRow(note,2,3),
                          NativeRow(note,6,1), NativeRow(note,6,2), NativeRow(note,6,1),
                          NativeRow(note,7,1), NativeRow(note,7,3), NativeRow(note,7,1)};
    const auto count = sizeof(rows)/sizeof(rows[0]);
    Bytes prefix;
    Check(original->journal.Begin(domain,count)==ESP_OK,"original native journal begins");
    for (const auto& row : rows) {
        Check(original->journal.Feed(row.data(),row.size())==ESP_OK,"original observation/ACK/suspend from native bytes decodes");
        prefix.insert(prefix.end(),row.begin(),row.end());
    }
    Check(original->journal.Finish()==ESP_OK && original->journal.summary().pending==5,
        "original native pending, ACK and parked partitions present");
    original->material_policy.observation_policy_complete = true;
    original->journal_source.source_bytes_decoded = true;
    auto& selected = original->journal_source.selected;
    selected.bytes_read = true;
    selected.read_error = selected.decode_error = ESP_OK;
    selected.size = prefix.size();
    selected.sha256 = Hash(prefix);
    RecoveryNativeStateProof proof;
    proof.error = ESP_OK;
    proof.native_state_complete = proof.contexts_rechecked = proof.content_source_complete = true;
    RecoveryCandidateJournalReview reviewed;
    const auto submit = [&](std::initializer_list<Bytes> tail,esp_err_t expected,bool drift=false) {
        auto input = Make(note);
        input.files[2] = prefix;
        if (drift) input.files[2][0] ^= 1;
        for (const auto& row : tail) input.files[2].insert(input.files[2].end(),row.begin(),row.end());
        Assemble(input);
        StageCase(input,Fault::kNone,ESP_OK);
        const auto before = files;
        const auto prior = reviewed.acknowledgements;
        const auto result = ReviewRecoveryCandidateJournalOnOwner(accepted,*original,proof,Budget(),&reviewed);
        if (result != expected) std::printf("DETAIL candidate journal: note=%d expected=%d actual=%d\n",
            int(note),expected,result);
        Check(result == expected,"actual staged append review outcome");
        Check(files == before && handles.empty(),"staged review performs no writes and closes sources");
        if (expected == ESP_OK) {
            Check(reviewed.acknowledgements==2 && reviewed.Contains(Id(3).c_str(),domain) &&
                reviewed.Contains(Id(5).c_str(),domain) && !reviewed.Contains(Id(4).c_str(),domain),
                "candidate proposal IDs enumerate only exact pending selected-session records");
        } else Check(reviewed.acknowledgements==prior && reviewed.Contains(Id(3).c_str(),domain),
            "failed staged review does not replace prior scratch result");
    };
    submit({NativeRow(note,5,2),NativeRow(note,3,2)},ESP_OK);
    submit({NativeRow(note,5,2),NativeRow(note,3,2)},ESP_ERR_INVALID_CRC,true);
    submit({NativeRow(note,5,2),NativeRow(note,5,2)},ESP_ERR_INVALID_RESPONSE);
    submit({NativeRow(note,5,1)},ESP_ERR_INVALID_RESPONSE);
    submit({NativeRow(note,5,3)},ESP_ERR_INVALID_RESPONSE);
    submit({NativeRow(note,5,2,false,true)},ESP_ERR_INVALID_RESPONSE);
    submit({NativeRow(note,4,2)},ESP_ERR_INVALID_STATE);
    submit({NativeRow(note,1,2)},ESP_ERR_NOT_FOUND);
    submit({NativeRow(note,2,2)},ESP_ERR_NOT_FOUND);
    submit({NativeRow(note,6,2)},ESP_ERR_INVALID_STATE);
    submit({NativeRow(note,7,2)},ESP_ERR_INVALID_STATE);
    submit({NativeRow(note,99,2)},ESP_ERR_NOT_FOUND);
    submit({},ESP_ERR_INVALID_SIZE);
    cancelled = true;
    Check(ReviewRecoveryCandidateJournalOnOwner(accepted,*original,proof,Budget(),&reviewed)==ESP_ERR_INVALID_STATE,
        "candidate reread honors cancellation");
    cancelled = false;
}
void Recrc(Bytes& row)
{
    const uint32_t crc=esp_rom_crc32_le(UINT32_MAX,row.data(),row.size()-4)^UINT32_MAX;
    std::memcpy(row.data()+row.size()-4,&crc,4);
}

template<class Model> wqn::BoundedSessionOwner<Model> AllocateModel()
{
    return wqn::BoundedSessionOwner<Model>(new(std::malloc(sizeof(Model))) Model{});
}

constexpr char kDeck[]="44444444-4444-4444-4444-444444444444";
constexpr char kOpened[]="2026-11-21T01:02:04Z";

wqn::PersistedWordSession WordSeed()
{
    wqn::PersistedWordSession original;
    original.active=true;
    original.deck_scope_generation=7;
    auto& remote=original.remote;
    remote.session_id=kSid;
    remote.seed="checkpoint-seed";
    remote.include_mastered=true;
    wqn::StoredWordDeckId deck{};
    std::memcpy(deck.value,kDeck,37);
    remote.deck_ids.push_back(deck);
    wqn::StoredWordPackSnapshot pin{};
    std::memcpy(pin.deck_id,kDeck,37);
    std::memset(pin.sha256,'a',64);
    pin.pack_revision=5;
    remote.snapshot.push_back(pin);
    for (unsigned index=0;index<6;++index) {
        wqn::StoredWordSessionItem item{};
        std::snprintf(item.item_id,37,"33333333-3333-3333-3333-%012x",index);
        std::memcpy(item.deck_id,kDeck,37);
        item.ordinal=index;
        remote.items.push_back(item);
    }
    return original;
}

wqn::PersistedNoteSession NoteSeed()
{
    wqn::PersistedNoteSession original;
    original.active=true;
    auto& remote=original.remote;
    remote.session_id=kSid;
    remote.seed="checkpoint-seed";
    remote.notebook_id=kDeck;
    wqn::StoredNotePackSnapshot pin{};
    std::memcpy(pin.notebook_id,kDeck,37);
    std::memset(pin.sha256,'a',64);
    pin.pack_revision=5;
    remote.snapshot.push_back(pin);
    for (unsigned index=0;index<4;++index) {
        wqn::StoredNoteSessionItem item{};
        if (index==0) std::memcpy(item.item_id,kItem,37);
        else std::snprintf(item.item_id,37,"55555555-5555-5555-5555-%012x",index);
        std::memcpy(item.notebook_id,kDeck,37);
        item.ordinal=index;
        remote.items.push_back(item);
    }
    return original;
}

std::string Quote(std::string_view value)
{
    return "\"" + std::string(value) + "\"";
}

std::string Digest(const Bytes& bytes)
{
    const auto hash=Hash(bytes);
    return Quote(Encode(hash.data(),hash.size()));
}

void StoreText(Bytes& out,const std::string& text)
{
    out.assign(text.begin(),text.end());
}

std::string Manifest(const Input& input,bool note,bool nvs)
{
    const auto pin=Quote(std::string(64,'a'));
    const auto file=[](const Bytes& bytes) {
        return "{\"bytes\":"+std::to_string(bytes.size())+",\"sha256\":"+Digest(bytes)+"}";
    };
    return "{\"format\":\"wqn-outbox-native-candidate-v" + std::string(nvs?"2":"1") + "\",\"domain\":" +
        Quote(note?"note":"word") + ",\"source_manifest_sha256\":" + pin + ",\"evidence_manifest_sha256\":" +
        pin + ",\"plan_sha256\":" + pin + ",\"scope\":\"offline\",\"native_build\":{},"
        "\"proposed_operations\":1,\"blocking_preconditions\":[],\"installation_ready\":false,"
        "\"repair_authorized\":false,\"source_bytes_retained\":true,\"files\":{\"proof.json\":" +
        file(input.files[1]) + ",\"journal.v1\":" + file(input.files[2]) + ",\"checkpoint-00.v1\":" +
        file(input.files[3]) + "}" + (nvs?",\"nvs_context\":{}":"") + "}\n";
}

std::string Proof(const RecoveryNativeState& original,const Bytes& journal,uint64_t position,bool nvs)
{
    const auto& selected=original.session_source.selected;
    return "{\"native_build\":{},\"source_journal\":" + Quote(original.journal_source.selected.basename.data()) +
        ",\"source_journal_sha256\":" + Digest(journal) + ",\"sessions\":[{\"source_session\":" + Quote(selected.basename.data()) +
        ",\"source_session_sha256\":" + Quote(Encode(selected.sha256.data(),selected.sha256.size())) +
        ",\"candidate_session\":\"checkpoint-00.v1\",\"request_ids\":[" + Quote(Id(3)) +
        "],\"native\":{\"session_id\":" + Quote(kSid) + ",\"mode\":0,\"proposals\":1,\"matching_proposals\":1,"
        "\"source\":{\"pending\":2,\"acknowledged\":0,\"suspended\":0,\"records\":2},"
        "\"candidate\":{\"pending\":1,\"acknowledged\":1,\"suspended\":0,\"records\":3},"
        "\"native_reload_verified\":true,\"replay_partition_invariant\":true,\"checkpoint_next_sequence\":4,"
        "\"position\":" + std::to_string(position) + ",\"prefix_bytes\":" + std::to_string(journal.size()) +
        (nvs?",\"pause_overlay_applied\":true,\"checkpoint_paused\":true":"") + "}" +
        (nvs?",\"nvs_session_context\":{\"usable\":true,\"mode\":0,\"session_id\":" + Quote(kSid) +
            ",\"committed_scope_generation_decimal\":\"7\",\"overlay_present\":true,\"paused\":true,"
            "\"source_binding\":\"operator_pinned_unattested\",\"nvs_key\":\"wseq\",\"pause_source\":\"nvs\"}":"") + "}]}\n";
}

std::string Change(std::string text,std::string_view from,std::string_view to)
{
    const auto where=text.find(from);
    if (where==text.npos) std::abort();
    text.replace(where,from.size(),to);
    return text;
}

void CandidateCheckpointCases(bool note,bool local=false,bool partition_drift=false,bool cross_window=false)
{
    auto original=std::make_unique<RecoveryNativeState>();
    original->domain=note?RecoveryJournalDomain::kNote:RecoveryJournalDomain::kWord;
    auto early=NativeRow(note,2,1), late=NativeRow(note,3,1);
    if (note) {
        early[7]=late[7]=0;
        if (partition_drift) late[26]=255; // Forces the native no-position branch after reordering.
        std::memcpy(late.data()+30+139,kOpened,sizeof(kOpened));
    } else {
        late[9]=1;
        if (cross_window) late[20]=5;
    }
    Recrc(early);
    Recrc(late);
    Bytes prefix=early;
    prefix.insert(prefix.end(),late.begin(),late.end());
    Check(original->journal.Begin(original->domain,2)==ESP_OK &&
        original->journal.Feed(early.data(),early.size())==ESP_OK &&
        original->journal.Feed(late.data(),late.size())==ESP_OK &&
        original->journal.Finish()==ESP_OK,"checkpoint source journal admitted");
    original->material_policy.observation_policy_complete=true;
    original->journal_source.source_bytes_decoded=true;
    auto& pin=original->journal_source.selected;
    pin.bytes_read=true;
    pin.read_error=pin.decode_error=ESP_OK;
    pin.size=prefix.size();
    pin.sha256=Hash(prefix);
    const RecoveryJournalReplayBudget replay{Budget().deadline_us,Budget().cancelled,Budget().context};
    Bytes expected, wrong, original_bytes, descriptor;
    if (note) {
        auto session=NoteSeed();
        original_bytes=wqn::EncodeNoteForTest(session);
        original->checkpoint_note_source=AllocateModel<wqn::BoundedNoteSession>();
        Check(wqn::DecodeBoundedRetainedNoteSessionBytes(original_bytes.data(),original_bytes.size(),original->checkpoint_note_source.get())==ESP_OK,
            "original Note session decoded from native encoding");
        Check(ReplayRecoveryNoteJournal(original->journal,*original->checkpoint_note_source,replay,&original->note,
            &original->replay)==ESP_OK,"original Note replay complete");
        session.position=partition_drift?2:3;
        session.remote.next_sequence=4;
        std::memcpy(session.remote.items[0].last_opened_at,kOpened,sizeof(kOpened));
        expected=wqn::EncodeNoteForTest(session);
        std::memcpy(session.remote.items[0].last_opened_at,kTime,sizeof(kTime));
        wrong=wqn::EncodeNoteForTest(session);
    } else {
        auto session=WordSeed();
        const auto final_item=session.remote.items.back();
        wqn::BoundedWordSessionOwner expanded;
        if (local) {
            session.start_index=17;
            original->descriptor=AllocateModel<wqn::BoundedWordDescriptor>();
            descriptor=wqn::EncodeWordForTest(session);
            Check(wqn::DecodeBoundedRetainedWordSessionBytes(descriptor.data(),descriptor.size(),original->descriptor.get())==ESP_OK,
                "independent full segment descriptor decoded");
            original->descriptor->total_count=50;
            session.remote.items.erase(session.remote.items.begin()+4,session.remote.items.end());
            session.remote.items.erase(session.remote.items.begin(),session.remote.items.begin()+2);
            session.remote.cursor="4";
            session.remote.has_more=true;
        }
        original_bytes=wqn::EncodeWordForTest(session);
        original->checkpoint_word_source=AllocateModel<wqn::BoundedWordSession>();
        Check(wqn::DecodeBoundedRetainedWordSessionBytes(original_bytes.data(),original_bytes.size(),original->checkpoint_word_source.get())==ESP_OK,
            "original Word window decoded from native encoding");
        if (local) {
            Check(BindRecoveryWordDescriptor(*original->checkpoint_word_source,*original->descriptor,replay,
                &expanded,&original->descriptor_binding)==ESP_OK,"full local descriptor binds the original window");
            original->word_traversal.traversal_complete=true;
        }
        Check(ReplayRecoveryWordJournal(original->journal,local?*expanded:*original->checkpoint_word_source,replay,
            &original->word,&original->replay)==ESP_OK,"original Word replay complete");
        original->word_context.overlay_present=original->word_context.paused=true;
        original->word->paused=true;
        session.paused=true;
        session.position=local?1:3;
        if (cross_window) {
            session.remote.items.assign(1,final_item);
            session.remote.cursor="6";
            session.remote.has_more=false;
            session.position=0;
        }
        session.phase=wqn::WordPresentationPhase::kBack;
        session.remote.next_sequence=4;
        expected=wqn::EncodeWordForTest(session);
        session.paused=false;
        wrong=wqn::EncodeWordForTest(session);
    }

    RecoveryNativeStateProof proof;
    proof.error=ESP_OK;
    proof.native_state_complete=proof.contexts_rechecked=proof.content_source_complete=true;
    Check(pin.RecordPath(note?"/storage/nout.rec":"/storage/wout.rec"),"exact admitted journal basename");
    auto& saved=original->session_source.selected;
    Check(saved.RecordPath(note?"/storage/nsess.v1":"/storage/wsess.v1"),"exact admitted session basename");
    saved.sha256=Hash(original_bytes);
    saved.size=original_bytes.size();
    original->word_context.pause_and_generation_complete=true;
    const bool nvs=local;
    auto valid_proof=Proof(*original,prefix,cross_window?0:local?1:partition_drift?2:3,nvs);
    const auto without_descriptor=valid_proof;
    if (cross_window) {
        auto& selected=original->descriptor_source.selected;
        Check(selected.RecordPath("/storage/wl111111111111111111111111.v1"),"descriptor path selected by owner");
        selected.bytes_read=true;
        selected.read_error=selected.decode_error=ESP_OK;
        selected.size=descriptor.size();
        selected.sha256=Hash(descriptor);
        original->descriptor_source.source_bytes_decoded=true;
        valid_proof=Change(valid_proof,"\"candidate_session\":", "\"source_descriptor\":"+
            Quote(selected.basename.data())+",\"source_descriptor_sha256\":"+Digest(descriptor)+",\"candidate_session\":");
    }
    enum class MetadataFault { kNone, kFiles, kAuthority, kDuplicate, kLarge, kProofLimit };
    const auto review = [&](const Bytes& checkpoint,esp_err_t expected_status,bool multi=false,
        std::string proof_json={},MetadataFault fault_input=MetadataFault::kNone,
        esp_err_t metadata_override=ESP_OK,bool two_acks=false) {
        auto input=Make(note);
        input.files[2]=prefix;
        const auto marker=NativeRow(note,3,2);
        input.files[2].insert(input.files[2].end(),marker.begin(),marker.end());
        if (two_acks) {
            const auto earlier=NativeRow(note,2,2);
            input.files[2].insert(input.files[2].end(),earlier.begin(),earlier.end());
        }
        input.files[3]=checkpoint;
        if (multi) input.files.push_back(checkpoint);
        StoreText(input.files[1],proof_json.empty()?valid_proof:proof_json);
        if (fault_input==MetadataFault::kProofLimit) input.files[1].resize(600*1024,' ');
        auto manifest=Manifest(input,note,nvs);
        if (two_acks) manifest=Change(manifest,"\"proposed_operations\":1","\"proposed_operations\":2");
        if (fault_input==MetadataFault::kAuthority)
            manifest=Change(manifest,"\"repair_authorized\":false","\"repair_authorized\":true");
        if (fault_input==MetadataFault::kDuplicate)
            manifest=Change(manifest,"\"proposed_operations\":1","\"proposed_operations\":0,\"proposed_operations\":1");
        if (fault_input==MetadataFault::kLarge) manifest.resize(20*1024,' ');
        StoreText(input.files[0],manifest);
        if (fault_input==MetadataFault::kFiles) input.files[1].push_back(' ');
        Assemble(input);
        StageCase(input,Fault::kNone,ESP_OK);
        RecoveryCandidateJournalReview result;
        const auto before=files;
        const auto status=ReviewRecoveryCandidateJournalOnOwner(accepted,*original,proof,Budget(),&result);
        if (status!=ESP_OK || result.checkpoint_error!=expected_status)
            std::printf("DETAIL checkpoint: note=%d local=%d drift=%d review=%d expected=%d actual=%d\n",
                int(note),int(local),int(partition_drift),status,expected_status,result.checkpoint_error);
        Check(status==ESP_OK && result.acknowledgements==(two_acks?2:1),
            "checkpoint and journal families have separate results");
        Check(result.journal_file.role==RecoveryCandidateRole::kJournal && result.journal_file.checkpoint==0 &&
            result.journal_file.bytes==input.files[2].size() && result.journal_file.sha256==Hash(input.files[2]),
            "install plan uses journal pin from actual staged bytes");
        Check(result.checkpoint_file.role==RecoveryCandidateRole::kCheckpoint && result.checkpoint_file.checkpoint==0 &&
            result.checkpoint_file.bytes==input.files[3].size() && result.checkpoint_file.sha256==Hash(input.files[3]),
            "install plan uses checkpoint pin from actual staged bytes");
        Check(result.checkpoint_error==expected_status,"actual checkpoint compared to original and projected native replay");
        const auto metadata_expected=multi?ESP_ERR_NOT_SUPPORTED:metadata_override!=ESP_OK?metadata_override:
            expected_status==ESP_OK?ESP_OK:ESP_ERR_INVALID_RESPONSE;
        if (result.metadata_error!=metadata_expected)
            std::printf("DETAIL candidate metadata: note=%d local=%d expected=%d actual=%d\n",
                int(note),int(local),metadata_expected,result.metadata_error);
        Check(result.metadata_error==metadata_expected,"actual staged manifest, proof and independently admitted originals agree");
        Check(files==before && handles.empty(),"checkpoint review is read-only");
    };
    review(expected,partition_drift?ESP_ERR_INVALID_RESPONSE:ESP_OK);
    if (partition_drift) return;
    if (cross_window) {
        review(expected,ESP_OK,false,without_descriptor,MetadataFault::kNone,ESP_ERR_INVALID_RESPONSE);
        review(expected,ESP_OK,false,Change(valid_proof,Digest(descriptor),Quote(std::string(64,'7'))),
            MetadataFault::kNone,ESP_ERR_INVALID_RESPONSE);
    }
    review(wrong,ESP_ERR_INVALID_RESPONSE);
    auto corrupt=expected;
    corrupt.back()^=1;
    review(corrupt,ESP_ERR_INVALID_CRC);
    auto future=expected;
    future[4]^=0x40;
    review(future,ESP_ERR_INVALID_STATE);
    review(expected,ESP_ERR_INVALID_STATE,true);
    if (note) {
        review(expected,ESP_OK,false,{},MetadataFault::kFiles,ESP_ERR_INVALID_CRC);
        review(expected,ESP_OK,false,{},MetadataFault::kAuthority,ESP_ERR_INVALID_RESPONSE);
        review(expected,ESP_OK,false,{},MetadataFault::kDuplicate,ESP_ERR_INVALID_RESPONSE);
        review(expected,ESP_OK,false,{},MetadataFault::kLarge,ESP_ERR_INVALID_SIZE);
        review(expected,ESP_OK,false,{},MetadataFault::kProofLimit,ESP_ERR_INVALID_SIZE);
        auto two=Change(valid_proof,"\"proposals\":1,\"matching_proposals\":1","\"proposals\":2,\"matching_proposals\":2");
        two=Change(two,"\"pending\":1,\"acknowledged\":1,\"suspended\":0,\"records\":3",
            "\"pending\":0,\"acknowledged\":2,\"suspended\":0,\"records\":4");
        const auto ordered=Change(two,Quote(Id(3)),Quote(Id(3))+","+Quote(Id(2)));
        const auto reversed=Change(two,Quote(Id(3)),Quote(Id(2))+","+Quote(Id(3)));
        review(expected,ESP_OK,false,ordered,MetadataFault::kNone,ESP_OK,true);
        review(expected,ESP_OK,false,reversed,MetadataFault::kNone,ESP_ERR_INVALID_RESPONSE,true);
        for (const auto& edited : {
            Change(valid_proof,Id(3),Id(2)),
            Change(valid_proof,"nout.rec","nout.bak"),
            Change(valid_proof,"nsess.v1","nsess.bak"),
            Change(valid_proof,Quote(Encode(saved.sha256.data(),saved.sha256.size())),Quote(std::string(64,'7'))),
            Change(valid_proof,"\"position\":3","\"position\":18446744073709551615"),
            Change(valid_proof,"\"matching_proposals\":1","\"matching_proposals\":1e0"),
            Change(valid_proof,"\"acknowledged\":1","\"acknowledged\":0"),
        }) review(expected,ESP_OK,false,edited,MetadataFault::kNone,ESP_ERR_INVALID_RESPONSE);
    }
    if (local) {
        review(expected,ESP_OK,false,Change(valid_proof,"\"paused\":true","\"paused\":false"),
            MetadataFault::kNone,ESP_ERR_INVALID_RESPONSE);
        ++original->word->position;
        review(expected,ESP_ERR_INVALID_STATE);
    }
}
Bytes ReadFixture(const char* name)
{
    std::ifstream stream(name,std::ios::binary);
    return {std::istreambuf_iterator<char>(stream),std::istreambuf_iterator<char>()};
}

bool ReviewHostCandidate(const char* session_path,const char* journal_path,RecoveryCandidateReviewSlot slot={},
    const char* descriptor_path=nullptr,const char* eligibility_path=nullptr)
{
    const auto fail=[](const char* step,esp_err_t error=ESP_FAIL) {
        std::fprintf(stderr,"host candidate preparation %s: %d\n",step,error);
        return false;
    };
    const auto raw_session=ReadFixture(session_path),raw_journal=ReadFixture(journal_path);
    const bool note=accepted.candidate.domain==RecoveryCandidateDomain::kNote;
    auto original=std::make_unique<RecoveryNativeState>();
    original->domain=note?RecoveryJournalDomain::kNote:RecoveryJournalDomain::kWord;
    const auto pin=[](const char* path,const Bytes& body,RecoverySessionSourceObservation& observed) {
        const char* name=std::strrchr(path,'/');
        observed.size=body.size();
        observed.sha256=Hash(body);
        observed.bytes_read=true;
        observed.read_error=observed.decode_error=ESP_OK;
        return name && observed.RecordPath(std::string("/storage")+name);
    };
    if (raw_session.empty() || raw_journal.empty() ||
        !pin(session_path,raw_session,original->session_source.selected) ||
        !pin(journal_path,raw_journal,original->journal_source.selected)) return fail("source pins");
    original->material_policy.observation_policy_complete=true;
    original->journal_source.source_bytes_decoded=true;
    const auto size=note?kRecoveryNoteRecordBytes:kRecoveryWordRecordBytes;
    if (raw_journal.size()%size!=0 || original->journal.Begin(original->domain,raw_journal.size()/size)!=ESP_OK)
        return fail("journal declaration");
    for (size_t at=0;at<raw_journal.size();at+=size)
        if (const auto error=original->journal.Feed(raw_journal.data()+at,size);error!=ESP_OK)
            return fail("journal record",error);
    if (const auto error=original->journal.Finish();error!=ESP_OK) return fail("journal finish",error);
    const RecoveryJournalReplayBudget budget{kDeadline,Cancelled,nullptr};
    if (note) {
        original->checkpoint_note_source=AllocateModel<wqn::BoundedNoteSession>();
        if (const auto error=wqn::DecodeBoundedRetainedNoteSessionBytes(raw_session.data(),raw_session.size(),
                original->checkpoint_note_source.get());error!=ESP_OK) return fail("Note codec",error);
        original->session_mode=static_cast<uint8_t>(original->checkpoint_note_source->remote.mode);
        if (const auto error=ReplayRecoveryNoteJournal(original->journal,*original->checkpoint_note_source,budget,
                &original->note,&original->replay);error!=ESP_OK) return fail("Note replay",error);
    } else {
        original->checkpoint_word_source=AllocateModel<wqn::BoundedWordSession>();
        if (const auto error=wqn::DecodeBoundedRetainedWordSessionBytes(raw_session.data(),raw_session.size(),
                original->checkpoint_word_source.get());error!=ESP_OK) return fail("Word codec",error);
        original->session_mode=static_cast<uint8_t>(original->checkpoint_word_source->remote.mode);
        wqn::BoundedWordSessionOwner expanded;
        if (descriptor_path) {
            const auto descriptor=ReadFixture(descriptor_path);
            original->descriptor=AllocateModel<wqn::BoundedWordDescriptor>();
            if (const auto error=wqn::DecodeBoundedWordDescriptorBytes(descriptor.data(),descriptor.size(),
                    original->descriptor.get());error!=ESP_OK) return fail("Word descriptor codec",error);
            if (!pin(descriptor_path,descriptor,original->descriptor_source.selected)) return fail("descriptor pin");
            original->descriptor_source.source_bytes_decoded=true;
            if (const auto error=BindRecoveryWordDescriptor(*original->checkpoint_word_source,*original->descriptor,
                    budget,&expanded,&original->descriptor_binding);error!=ESP_OK) return fail("descriptor bind",error);
            if (const auto error=ValidateRecoveryLocalWordMaterial(*expanded,original->journal,budget,
                    &original->material_policy);error!=ESP_OK) return fail("full-segment material policy",error);
            // Full pack/actor traversal has separate production tests. Here
            // its admitted inputs feed the real staging and checkpoint review.
            original->word_traversal.traversal_complete=true;
            if (eligibility_path && std::strcmp(eligibility_path,"-")!=0) {
                const auto round=ReadFixture(eligibility_path);
                original->eligibility=AllocateModel<wqn::BoundedWordEligibility>();
                if (const auto error=wqn::DecodeBoundedWordEligibilityBytes(round.data(),round.size(),
                        original->eligibility.get());error!=ESP_OK) return fail("eligibility codec",error);
                if (!pin(eligibility_path,round,original->eligibility_source.selected)) return fail("eligibility pin");
                original->eligibility_source.source_bytes_decoded=true;
                original->word_traversal.eligibility_bound=true;
            }
        }
        if (const auto error=ReplayRecoveryWordJournal(original->journal,expanded?*expanded:*original->checkpoint_word_source,budget,
                &original->word,&original->replay);error!=ESP_OK) return fail("Word replay",error);
    }
    RecoveryNativeStateProof proof;
    proof.error=ESP_OK;
    proof.native_state_complete=proof.contexts_rechecked=proof.content_source_complete=true;
    RecoveryCandidateJournalReview result;
    const auto before=files;
    const auto error=ReviewRecoveryCandidateJournalOnOwner(accepted,*original,proof,Budget(),&result,slot);
    if (error!=ESP_OK || result.checkpoint_error!=ESP_OK || result.metadata_error!=ESP_OK)
        std::fprintf(stderr,"host candidate metadata: %s journal=%d checkpoint=%d metadata=%d\n",
            note?"note":"word",error,result.checkpoint_error,result.metadata_error);
    return error==ESP_OK && result.checkpoint_error==ESP_OK && result.metadata_error==ESP_OK &&
        result.acknowledgements==1 && result.total_acknowledgements==slot.count && files==before && handles.empty();
}
RecoveryInstallPlan MaterialPlan(const Input& candidate,const std::array<uint8_t,32>& dispositions)
{
    Bytes data;
    const auto add=[&](const auto& bytes) { data.insert(data.end(),bytes.begin(),bytes.end()); };
    const auto size=[&](uint32_t value) {
        for (unsigned i=0;i<4;++i) data.push_back(uint8_t(value>>(8*i)));
    };
    add(std::string_view(candidate.reconstructed?kRecoveryReconstructedInstallPlanTag:kRecoveryInstallPlanTag));
    data.push_back(static_cast<uint8_t>(accepted.candidate.domain));
    add(accepted.source.capture_id);
    add(accepted.source.mac);
    add(accepted.source.firmware_elf_sha256);
    add(accepted.source_manifest_sha256);
    add(Bytes(32,0x55));
    add(accepted.candidate.manifest_sha256);
    size(accepted.wire_bytes);
    add(accepted.wire_sha256);
    add(Bytes(32,0x56));
    add(Bytes(64,'a'));
    add(dispositions);
    const bool word=accepted.candidate.domain==RecoveryCandidateDomain::kWord;
    const size_t journal=candidate.reconstructed?3:2;
    const size_t checkpoints=candidate.files.size()-journal-1;
    data.push_back(checkpoints+1);
    const auto target=[&](std::string_view name,RecoveryCandidateRole role,const Bytes& body,const Bytes* prior,
        uint8_t slot=0) {
        data.push_back(name.size());
        add(name);
        data.push_back(static_cast<uint8_t>(role));
        data.push_back(slot);
        data.push_back(prior!=nullptr);
        size(prior?prior->size():0);
        add(prior?Hash(*prior):std::array<uint8_t,32>{});
        size(body.size());
        add(Hash(body));
    };
    target(word?"wout.v1":"nout.v1",RecoveryCandidateRole::kJournal,candidate.files[journal],
        &files.at(word?kWordTarget:kTarget));
    target(word?"wsq.v1":"nses.v1",RecoveryCandidateRole::kCheckpoint,candidate.files[journal+1],nullptr);
    if (checkpoints>1) target("wsr.v1",RecoveryCandidateRole::kCheckpoint,candidate.files[journal+2],nullptr,1);
    RecoveryInstallPlan plan;
    plan.bytes=data.size();
    std::copy(data.begin(),data.end(),plan.wire.begin());
    plan.sha256=Hash(data);
    return plan;
}

void InstallCases(const RecoveryInstallPlan& plan,const Input& candidate)
{
    const auto start=files;
    auto installed=start;
    installed[kTarget]=candidate.files[2];
    installed[kMissingTarget]=candidate.files[3];
    const auto authorize=[&] { return AuthorizeRecoveryInstallOnOwner(plan.sha256,Budget()); };
    const auto publish=[&] { return ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kPublish,Budget()); };
    const auto rollback=[&] { return ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kRollback,Budget()); };
    const auto finish=[&] { return ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kFinish,Budget()); };
    const auto reset=[&] { Prepare(); durable={}; files=start; };

    reset();
    Check(publish()==ESP_ERR_INVALID_STATE && files==start && record_calls==0,"no installation without durable consent");
    files[kTarget].front()^=1;
    const auto alien=files;
    Check(authorize()==ESP_ERR_INVALID_CRC && files==alien && record_calls==0,"live original drift prevents authorization");
    reset();
    files[kInstallDraft]={0x44};
    Check(authorize()==ESP_ERR_INVALID_STATE && files.at(kInstallDraft)==Bytes{0x44},
        "foreign scratch is preserved before authorization");
    reset();
    Check(authorize()==ESP_OK && files==start && durable.status.phase==StorageRepairPhase::kAuthorized &&
        record_calls==1,"authorization results only in durable marker");
    Prepare();
    RecoveryInstallSummary summary;
    Check(PreviewRecoveryInstallOnOwner(plan.sha256,Budget(),&summary)==ESP_OK &&
        summary.status.phase==StorageRepairPhase::kAuthorized && summary.status.targets==2 &&
        summary.sha256==plan.sha256 && summary.targets[0].original_present &&
        !summary.targets[1].original_present,"preview binds the durable plan and original presence");
    Check(finish()==ESP_ERR_INVALID_STATE && files==start,"unfinished installation cannot release the boot hold");
    auto foreign=plan.sha256;
    foreign[0]^=1;
    Check(ExecuteRecoveryInstallOnOwner(foreign,RecoveryInstallAction::kPublish,Budget())==ESP_ERR_INVALID_STATE && files==start,
        "a foreign plan cannot execute authorized installation");
    durable.storage_reset_id[0]^=1;
    Check(publish()==ESP_ERR_INVALID_STATE && files==start,"foreign storage generation identity refuses write");
    durable.storage_reset_id[0]^=1;
    Check(publish()==ESP_OK && files==installed && durable.status.phase==StorageRepairPhase::kPublished &&
        durable.status.published==2 && lease_depth==0 && handles.empty(),"install journal and checkpoint through durable progress");
    Prepare();
    Check(publish()==ESP_OK && record_calls==0 && files==installed && writes==0,
        "terminal retry rechecks physical bytes without rewriting");
    durable.readback_sha256[0]^=1;
    Check(rollback()==ESP_ERR_INVALID_CRC && files==installed && record_calls==0,
        "invalid checkpoint digest stops before rollback");
    durable.readback_sha256[0]^=1;
    Check(rollback()==ESP_OK && files==start && durable.status.phase==StorageRepairPhase::kRestored &&
        durable.status.restored==2,"reverse rollback restores original bytes and previous absence");
    Check(publish()==ESP_ERR_INVALID_STATE && rollback()==ESP_OK && files==start,
        "restored terminal cannot be re-published and is verified idempotently");

    for (const bool write_through : {false,true}) {
        for (unsigned checkpoint=1;checkpoint<=4;++checkpoint) {
            reset();
            Check(authorize()==ESP_OK,"authorized start for checkpoint interruption");
            Prepare();
            record_interrupt=checkpoint;
            record_persists_on_interrupt=write_through;
            Check(publish()==ESP_FAIL && files.at(kRepair)==start.at(kRepair) && handles.empty(),
                "checkpoint interruption preserves repair archive");
            if (checkpoint==1) Check(files==start,"publishing intent must commit before any live file changes");
            Prepare();
            Check(publish()==ESP_OK && files==installed && durable.status.published==2,
                "publish reconciles persisted and unpersisted checkpoint failures");

            Prepare();
            record_interrupt=checkpoint;
            record_persists_on_interrupt=write_through;
            Check(rollback()==ESP_FAIL && files.at(kRepair)==start.at(kRepair) && handles.empty(),
                "rollback interruption preserves repair archive");
            Prepare();
            Check(rollback()==ESP_OK && files==start && durable.status.restored==2,
                "rollback reconciles persisted and unpersisted checkpoint failures");
        }
    }

    reset();
    Check(authorize()==ESP_OK,"authorized start for I/O interruptions");
    Prepare(Fault::kNoSpace);
    Check(publish()==ESP_ERR_NO_MEM && files.at(kTarget)==start.at(kTarget) &&
        !files.count(kMissingTarget) && durable.status.published==0,
        "out-of-space staging preserves primary before unlink");
    Prepare(Fault::kRename);
    Check(publish()==ESP_FAIL && !files.count(kTarget) && files.count(kInstallDraft) &&
        durable.status.phase==StorageRepairPhase::kPublishing && durable.status.published==0,
        "rename failure leaves only the durable publication frontier without a primary");
    Prepare();
    files[kMissingTarget]=candidate.files[3];
    const auto displaced=files;
    Check(publish()==ESP_ERR_INVALID_STATE && files==displaced && record_calls==0,
        "later live target cannot move before its own frontier");
    files.erase(kMissingTarget);
    Check(rollback()==ESP_OK && files==start,
        "rollback after interrupted first publication restores the missing original");

    reset();
    Check(authorize()==ESP_OK,"authorized start for ambiguous rename outcome");
    Prepare(Fault::kRenameCommitted);
    Check(publish()==ESP_FAIL && files.at(kTarget)==installed.at(kTarget) &&
        durable.status.published==0 && !files.count(kInstallDraft),"rename can take effect before returning an error");
    Prepare();
    Check(publish()==ESP_OK && files==installed && fsyncs==1,
        "retry checkpoints already installed bytes without staging them twice");

    reset();
    Check(authorize()==ESP_OK,"authorized start for damaged publication");
    Prepare(Fault::kInstallTargetDamage);
    Check(publish()==ESP_ERR_INVALID_CRC && durable.status.published==0 && !files.count(kMissingTarget),
        "post-rename damage prevents checkpoint and next target mutation");
    const auto suspect=files;
    Prepare();
    Check(publish()==ESP_ERR_INVALID_CRC && rollback()==ESP_ERR_INVALID_CRC && files==suspect,
        "neither direction overwrites unexpected bytes");

    reset();
    Check(authorize()==ESP_OK&&publish()==ESP_OK,"published start for rollback rename interruption");
    Prepare(Fault::kRename);
    Check(rollback()==ESP_FAIL && !files.count(kMissingTarget) && !files.count(kTarget) &&
        durable.status.phase==StorageRepairPhase::kRollingBack && durable.status.restored==1,
        "rollback removal of an installed file is recoverable only at its backward frontier");
    Prepare();
    Check(rollback()==ESP_OK && files==start,"rollback re-enters after original rename failure");

    reset();
    Check(authorize()==ESP_OK,"authorized intent before corrupt archive");
    files.at(kRepair).pop_back();
    const auto corrupted=files;
    Prepare();
    Check(publish()!=ESP_OK && rollback()!=ESP_OK && files==corrupted && record_calls==0,
        "both directions hold suspect files if the retained bundle no longer verifies");
    reset();
    Check(authorize()==ESP_OK && publish()==ESP_OK,"published start for terminal verification");
    files.at(kTarget)[0]^=1;
    Check(finish()==ESP_ERR_INVALID_CRC && durable.status.phase==StorageRepairPhase::kPublished,
        "a changed installed target keeps the boot hold");
    files=installed;
    Check(finish()==ESP_OK && durable.status.phase==StorageRepairPhase::kNone && files==installed,
        "terminal verification releases only the marker and preserves backup material");

    reset();
}

void MaterialCases(Input note)
{
    const auto first=NativeRow(true,3,1), second=NativeRow(true,2,1), third=NativeRow(true,4,1);
    const auto ack=NativeRow(true,3,2);
    note.files[2]=first;
    for (const auto& bytes : {second,third,ack}) note.files[2].insert(note.files[2].end(),bytes.begin(),bytes.end());
    Assemble(note);
    StageCase(note,Fault::kNone,ESP_OK);
    files[kTarget]={1,9,1,2};
    files[kPriorFormat]={1,2,3};
    const auto before=files;
    constexpr std::string_view prefix="WQN-R08-DISPOSITIONS-1";
    Bytes transcript(prefix.begin(),prefix.end());
    transcript.insert(transcript.end(),{2,2,1});
    transcript.insert(transcript.end(),first.begin(),first.end());
    constexpr std::string_view receipt="bbbbbbbb-1111-2222-3333-444444444444";
    transcript.insert(transcript.end(),receipt.begin(),receipt.end());
    transcript.insert(transcript.end(),{0,0});
    transcript.insert(transcript.end(),second.begin(),second.end());
    transcript.insert(transcript.end(),{1,0});
    transcript.insert(transcript.end(),third.begin(),third.end());
    const auto dispositions=Hash(transcript);
    RecoveryInstallEvidence proof;
    Check(proof.BeginSession(0,3)==ESP_OK && proof.Append(0,2,true,"BBBBBBBB-1111-2222-3333-444444444444")==ESP_OK &&
        proof.Append(1,0,false)==ESP_OK && proof.Append(2,1,false)==ESP_OK,"capture compact evidence");
    const auto plan=MaterialPlan(note,dispositions);
    const auto preserve=[&](const RecoveryCandidateStage& stage) {
        return PreserveRecoveryInstallMaterialOnOwner(plan,stage,proof,Budget());
    };
    RecoveryInstallPlanView checked;
    Check(DecodeRecoveryInstallPlan(plan,&checked)==ESP_OK && checked.count==2 &&
        checked.targets[0].original.sha256==Hash(files.at(kTarget)) &&
        checked.targets[1].original.presence==StorageEvidenceFilePresence::kAbsent,
        "decode typed plan and physical rollback pins");
    auto damaged=plan;
    damaged.wire[0]^=1;
    Check(DecodeRecoveryInstallPlan(damaged,&checked)==ESP_ERR_INVALID_CRC,"changed canonical plan rejected");
    auto redirected=plan;
    constexpr std::string_view primary="nout.v1";
    const auto found=std::search(redirected.wire.begin(),redirected.wire.begin()+redirected.bytes,
        primary.begin(),primary.end());
    if (found!=redirected.wire.begin()+redirected.bytes) *found='w';
    redirected.sha256=Hash(Bytes(redirected.wire.begin(),redirected.wire.begin()+redirected.bytes));
    Check(DecodeRecoveryInstallPlan(redirected,&checked)==ESP_ERR_INVALID_RESPONSE,
        "rehashing a redirected plan cannot change the native target allowlist");
    auto substituted=accepted;
    substituted.wire_sha256[0]^=1;
    Check(preserve(substituted)==ESP_ERR_INVALID_STATE &&
        files==before,"spool substitution rejected before draft creation");
    for (const auto injection : {Fault::kOwner,Fault::kRaw,Fault::kRepairPending,Fault::kRepairUnreadable,
             Fault::kCapacity,Fault::kNoSpace,Fault::kFlush,Fault::kWriterClose,Fault::kVerifyBytes,
             Fault::kReadbackShort,Fault::kRename,Fault::kCancel,Fault::kExpired}) {
        Prepare(injection);
        Check(preserve(accepted)!=ESP_OK &&
            files==before && handles.empty(),"failed preservation keeps originals and staged candidate intact");
    }
    Prepare();
    files[kMissingTarget]={2};
    Check(preserve(accepted)==ESP_ERR_INVALID_STATE &&
        files.at(kMissingTarget)==Bytes{2} && !files.count(kRepair),"formerly absent original must still be absent");
    files.erase(kMissingTarget);
    files[kTarget].back()^=1;
    Check(preserve(accepted)==ESP_ERR_INVALID_CRC &&
        !files.count(kRepair),"changed live original content rejected even at same length");
    files=before;
    files[kRepairDraft]={8,7,6};
    Prepare(Fault::kRepairPending);
    Check(preserve(accepted)==ESP_ERR_INVALID_STATE &&
        files.at(kRepairDraft)==Bytes({8,7,6}),"active repair retains abandoned scratch for inspection");
    Prepare(Fault::kPublishedDamage);
    Check(preserve(accepted)==ESP_ERR_INVALID_CRC &&
        files.count(kRepair) && !files.count(kRepairDraft),
        "post-rename corruption is detected and the suspect published bundle is preserved");
    const auto suspect=files.at(kRepair);
    Prepare();
    Check(preserve(accepted)==ESP_ERR_INVALID_CRC &&
        writes==0 && files.at(kRepair)==suspect,"retry does not replace a corrupt published bundle");
    files=before;
    files[kRepairDraft]={4,2};
    Prepare();
    Check(preserve(accepted)==ESP_OK &&
        !files.count(kRepairDraft) && fsyncs==1,"abandoned scratch reclaimed and new bundle synchronized");
    if (!files.count(kRepair)) return;
    Bytes expected{'W','Q','N','R','0','8','T',2,uint8_t(plan.bytes),uint8_t(plan.bytes>>8)};
    expected.insert(expected.end(),plan.wire.begin(),plan.wire.begin()+plan.bytes);
    expected.insert(expected.end(),note.bytes.begin(),note.bytes.end());
    expected.insert(expected.end(),before.at(kTarget).begin(),before.at(kTarget).end());
    expected.insert(expected.end(),{3,0,3,0});
    expected.insert(expected.end(),proof.data(),proof.data()+proof.size()*kRecoveryInstallEvidenceRowBytes);
    auto with_bundle=before;
    with_bundle[kRepair]=expected;
    Check(files==with_bundle && handles.empty(),"published bundle contains exact candidate and original bytes only");
    Prepare();
    Check(preserve(accepted)==ESP_OK &&
        writes==0 && files==with_bundle,"same plan verifies idempotently without rewriting retained bytes");
    accepted={};
    Prepare(Fault::kRepairPending);
    Check(VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,Budget())==ESP_OK &&
        files==with_bundle,"retained material can be verified by identity while repair is pending");
    auto foreign=plan.sha256;
    foreign[0]^=1;
    Check(VerifyRetainedRecoveryInstallMaterialOnOwner(foreign,Budget())==ESP_ERR_INVALID_CRC &&
        files==with_bundle,"foreign transaction identity cannot claim the retained bundle");
    InstallCases(plan,note);
    files.at(kRepair).pop_back();
    Check(VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,Budget())!=ESP_OK,
        "truncated evidence is rejected after reboot");
    files=before;
    files.erase(kTarget);
    // A valid wire/plan can still propose an ACK for a missing disposition.
    // The independent offline check must catch this out-of-set record.
    const auto wrong_ack=NativeRow(true,2,2);
    std::copy(wrong_ack.begin(),wrong_ack.end(),note.files[2].end()-wrong_ack.size());
    Assemble(note);
    accepted=RecoveryCandidateStage{};
    Prepare();
    InputPort input{note};
    Check(StageRecoveryCandidateOnOwner(source,source_manifest,note.identity,
        input.Source(note.bytes.size()),Budget(),&accepted)==ESP_OK,"stage digest-valid wrong ACK fixture");
    files[kTarget]=before.at(kTarget);
    const auto wrong_plan=MaterialPlan(note,dispositions);
    Check(PreserveRecoveryInstallMaterialOnOwner(wrong_plan,accepted,proof,Budget())==ESP_ERR_INVALID_RESPONSE &&
        !files.count(kRepair),"ACK without a matching authenticated disposition is rejected");
    files.erase(kRepair);
    note.files[2]=first;
    for (const auto& bytes:{ack,first,second,third,ack})
        note.files[2].insert(note.files[2].end(),bytes.begin(),bytes.end());
    Assemble(note);
    Prepare();
    InputPort reused{note};
    Check(StageRecoveryCandidateOnOwner(source,source_manifest,note.identity,
        reused.Source(note.bytes.size()),Budget(),&accepted)==ESP_OK,"stage repeated terminal identity fixture");
    RecoveryInstallEvidence conflict;
    Check(conflict.BeginSession(0,5)==ESP_OK && conflict.Append(1,2,true,receipt)==ESP_OK &&
        conflict.Append(2,0,false)==ESP_OK && conflict.Append(3,1,false)==ESP_OK,
        "capture proof for repeated request identity");
    Check(PreserveRecoveryInstallMaterialOnOwner(MaterialPlan(note,dispositions),accepted,conflict,Budget())==
        ESP_ERR_INVALID_RESPONSE && !files.count(kRepair),
        "a pending row with a historical terminal identity cannot authorize a new ACK");
}

void BatchMaterialCase(Input word)
{
    constexpr std::string_view single="WQN-R08-DISPOSITIONS-1", batch="WQN-R08-DISPOSITIONS-BATCH-1";
    constexpr std::string_view first_id="11111111-1111-2222-3333-444444444444";
    constexpr std::string_view second_id="22222222-1111-2222-3333-444444444444";
    const auto first=NativeRow(false,2,1), second=NativeRow(false,3,1,true);
    word.files[2]=first;
    for (const auto& bytes:{second,NativeRow(false,2,2),NativeRow(false,3,2)})
        word.files[2].insert(word.files[2].end(),bytes.begin(),bytes.end());
    word.files.push_back(word.files[3]);
    Assemble(word);
    Prepare();
    InputPort input{word};
    Check(StageRecoveryCandidateOnOwner(source,source_manifest,word.identity,
        input.Source(word.bytes.size()),Budget(),&accepted)==ESP_OK,"stage Word batch material");
    files[kWordTarget]={9,8,7};
    Bytes cumulative(batch.begin(),batch.end());
    cumulative.push_back(2);
    const auto add=[&](const Bytes& row,std::string_view id) {
        Bytes part(single.begin(),single.end());
        part.insert(part.end(),{1,2,1});
        part.insert(part.end(),row.begin(),row.end());
        part.insert(part.end(),id.begin(),id.end());
        const auto digest=Hash(part);
        cumulative.insert(cumulative.end(),digest.begin(),digest.end());
    };
    add(first,first_id);
    add(second,second_id);
    const auto plan=MaterialPlan(word,Hash(cumulative));
    const auto before=files;
    RecoveryInstallEvidence duplicate;
    Check(duplicate.BeginSession(0,2)==ESP_OK && duplicate.Append(0,2,true,first_id)==ESP_OK &&
        duplicate.BeginSession(1,2)==ESP_OK && duplicate.Append(0,2,true,first_id)==ESP_OK,
        "construct duplicate cross-session receipt index");
    Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,duplicate,Budget())==ESP_ERR_INVALID_RESPONSE &&
        files==before,"one source fact cannot satisfy two session proofs");
    RecoveryInstallEvidence correct;
    Check(correct.BeginSession(0,2)==ESP_OK && correct.Append(0,2,true,first_id)==ESP_OK &&
        correct.BeginSession(1,2)==ESP_OK && correct.Append(1,2,true,second_id)==ESP_OK,
        "construct two Word session disposition proofs");
    Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,correct,Budget())==ESP_OK &&
        files.at(kWordTarget)==before.at(kWordTarget) && files.at(kPriorFormat)==before.at(kPriorFormat),
        "preserve two Word proofs with legacy bundle and originals intact");
    accepted={};
    Check(VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,Budget())==ESP_OK,
        "verify retained Word session digest ordering independently after clearing stage receipt");
    const auto retained=files;
    Check(AuthorizeRecoveryInstallOnOwner(plan.sha256,Budget())==ESP_OK &&
        ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kPublish,Budget())==ESP_OK &&
        durable.status.published==3,"publish one Word journal and two independently pinned checkpoints");
    Check(files.at(kWordTarget)==word.files[2] && files.at("/storage/wsq.v1")==word.files[3] &&
        files.at("/storage/wsr.v1")==word.files[4],"Word checkpoint slot order and bytes are preserved");
    Check(ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kRollback,Budget())==ESP_OK &&
        ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kFinish,Budget())==ESP_OK &&
        files==retained && handles.empty(),"Word rollback restores original journal and both absent checkpoints");
}
std::array<std::string,kRecoveryReconstructedSourceCount> ReconstructedPaths(bool note)
{
    std::array<std::string,kRecoveryReconstructedSourceCount> paths;
    const auto domain=note?RecoveryJournalDomain::kNote:RecoveryJournalDomain::kWord;
    for (size_t i=0;i<kRecoveryJournalCopies;++i)
        paths[i]=RecoveryJournalCopyPath(domain,static_cast<RecoveryJournalCopyRole>(i));
    const auto reject=note?"/storage/nrej":"/storage/wrej";
    paths[4]=std::string(reject)+".v1";
    paths[5]=std::string(reject)+".bak";
    paths[6]=std::string(reject)+".tmp";
    return paths;
}

void ReconstructedCases(bool note)
{
    Prepare();
    auto data=Make(note);
    data.reconstructed=true;
    data.files.insert(data.files.begin()+2,Bytes{});
    const auto paths=ReconstructedPaths(note);
    for (const auto& path:paths) files.erase(path);
    const uint8_t domain=note?2:1;
    const size_t stride=note?kRecoveryNoteRecordBytes:kRecoveryWordRecordBytes;
    constexpr unsigned count=36;
    auto damaged=NativeRow(note,99,1);
    damaged.back()^=1;
    files[paths[0]]=damaged;
    files[paths[1]]=damaged;
    auto& journal=data.files[3];
    journal.clear();
    Bytes locations;
    const auto append=[](Bytes& out,const Bytes& row) {out.insert(out.end(),row.begin(),row.end());};
    for (unsigned id=2; id<count+2; ++id) {
        const auto role=id%2;
        const auto row=NativeRow(note,id,1);
        Append(locations,role,1);
        Append(locations,files[paths[role]].size()/stride,2);
        append(files[paths[role]],row);
        append(journal,row);
        if (id==6) {
            const auto marker=NativeRow(note,id,3);
            append(files[paths[role]],marker);
            append(journal,marker);
        }
    }
    append(journal,NativeRow(note,3,2));
    const auto index=[&]() {
        Bytes pins;
        Append(pins,"WQDS1"); Append(pins,domain,1); Append(pins,count,2);
        for (const auto& path:paths) {
            const auto file=files.find(path);
            Append(pins,file==files.end()?UINT32_MAX:file->second.size(),4);
            Append(pins,file==files.end()?std::array<uint8_t,32>{}:Hash(file->second));
        }
        append(pins,locations);
        return pins;
    };
    data.files[2]=index();
    Assemble(data);
    const auto original=files;
    const auto stage=[&](Input input,esp_err_t expected,bool callback=true,bool late_drift=false) {
        Prepare();
        const auto before=files;
        const auto old=accepted;
        InputPort port{input};
        auto in=port.Source(input.bytes.size());
        if (callback) in.recheck_sources=late_drift?+[](void*){return ESP_ERR_INVALID_STATE;}: +[](void*){return ESP_OK;};
        const auto result=StageRecoveryCandidateOnOwner(source,source_manifest,input.identity,in,Budget(),&accepted);
        if (result!=expected) std::printf("WQC2 result %d expected %d\n",result,expected);
        Check(result==expected,"reconstructed stage admission");
        if (expected==ESP_OK) {
            Check(accepted.transfer.reconstructed && accepted.source_observations==count,
                "physical source index covers all 36 observations across copies");
            RecoveryInstallPlan plan;
            RecoveryInstallEvidence evidence;
            Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,evidence,Budget())!=ESP_OK,
                "staging alone grants no installation authority");
            auto wrong=accepted;
            wrong.transfer.reconstructed=false;
            Check(RecheckRecoveryCandidateStageOnOwner(wrong,Budget())==ESP_ERR_INVALID_STATE,
                "cannot re-label a rebuilt stage as an intact file candidate");
        } else Check(old.wire_sha256==accepted.wire_sha256 && before==files,
            "refused reconstruction retains original bytes and previous stage");
        Check(handles.empty(),"all fixed-source and stage handles closed");
    };
    stage(data,ESP_OK);
    {
        const auto staged_files=files;
        files.erase(kRepair);
        const auto checkpoint=note?"/storage/nses.v1":"/storage/wsq.v1";
        files.erase(checkpoint);
        const auto before=files;
        RecoveryInstallEvidence evidence;
        RecoveryInstallEvidence incomplete;
        const size_t records=journal.size()/stride;
        Check(evidence.BeginSession(0,records)==ESP_OK && incomplete.BeginSession(0,records)==ESP_OK,
            "pin final reconstructed journal for its evidence rows");
        constexpr std::string_view tag="WQN-R08-DISPOSITIONS-1";
        constexpr std::string_view receipt="bbbbbbbb-1111-2222-3333-444444444444";
        Bytes transcript(tag.begin(),tag.end());
        transcript.push_back(domain);
        for (unsigned i=0;i<count;++i) {
            const auto id=i+2;
            const uint8_t status=id==3?2:id==6?1:0;
            const bool ack=id==3;
            Check(evidence.Append(i,status,ack,ack?receipt:std::string_view{})==ESP_OK,"write authenticated disposition");
            if (i+1<count) Check(incomplete.Append(i,status,ack,ack?receipt:std::string_view{})==ESP_OK,
                "write incomplete disposition test");
            transcript.insert(transcript.end(),{status,uint8_t(ack)});
            append(transcript,NativeRow(note,id,1));
            if (ack) transcript.insert(transcript.end(),receipt.begin(),receipt.end());
        }
        const auto plan=MaterialPlan(data,Hash(transcript));
        Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,incomplete,Budget())==ESP_ERR_INVALID_RESPONSE &&
            files==before,"absent proof row blocks archive publication");
        files[paths[1]].back()^=1;
        Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,evidence,Budget())==ESP_ERR_INVALID_CRC &&
            !files.count(kRepair),"changed backup blocks archive publication");
        files=before;
        Check(PreserveRecoveryInstallMaterialOnOwner(plan,accepted,evidence,Budget())==ESP_OK &&
            files.count(kRepair),"retain reconstructed plan and exact original copies");
        if (files.count(kRepair)) {
            const auto retained=files;
            const size_t archived_backup=10+plan.bytes+data.bytes.size()+before.at(paths[0]).size();
            files[kRepair].at(archived_backup)^=1;
            Check(VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,Budget())==ESP_ERR_INVALID_CRC,
                "damaged archived backup blocks replay");
            files=retained;
            Check(AuthorizeRecoveryInstallOnOwner(plan.sha256,Budget())==ESP_OK &&
                ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kPublish,Budget())==ESP_OK &&
                files.at(paths[0])==journal && files.at(paths[1])==before.at(paths[1]) &&
                files.at(checkpoint)==data.files[4],"publish reconstructed journal and checkpoint with backup intact");
            Check(ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kRollback,Budget())==ESP_OK &&
                ExecuteRecoveryInstallOnOwner(plan.sha256,RecoveryInstallAction::kFinish,Budget())==ESP_OK &&
                files==retained && handles.empty(),"reconstructed rollback restores exact damaged original");
        }
        files=staged_files;
    }
    stage(data,ESP_ERR_INVALID_ARG,false);
    stage(data,ESP_ERR_INVALID_STATE,true,true);
    auto wrong=data;
    wrong.files[2][kRecoveryReconstructedSourceHeaderBytes+1]=0; // Corrupt first original frame.
    Assemble(wrong);
    stage(wrong,ESP_ERR_NOT_FOUND);
    wrong=data;
    wrong.files[2][8+4]^=1; // Full primary pin, including omitted bad bytes.
    Assemble(wrong);
    stage(wrong,ESP_ERR_INVALID_CRC);
    wrong=data;
    append(wrong.files[3],NativeRow(note,99,2)); // Native orphan handling must not bless a new ACK.
    Assemble(wrong);
    stage(wrong,ESP_ERR_INVALID_RESPONSE);
    const auto changed_source=[&](const std::string& path,const Bytes& addition,esp_err_t expected) {
        files.erase(path);
        if (const auto file=original.find(path);file!=original.end()) files[path]=file->second;
        append(files[path],addition);
        auto changed=data;
        changed.files[2]=index();
        Assemble(changed);
        stage(changed,expected);
        files.erase(path);
        if (const auto file=original.find(path);file!=original.end()) files[path]=file->second;
    };
    changed_source(paths[3],NativeRow(note,2,2),ESP_ERR_INVALID_RESPONSE);
    changed_source(paths[3],NativeRow(note,4,3),ESP_ERR_INVALID_RESPONSE);
    changed_source(paths[4],NativeRow(note,3,1),ESP_ERR_INVALID_RESPONSE);
    changed_source(paths[1],NativeRow(note,4,1,true),ESP_ERR_INVALID_CRC);
    changed_source(paths[2],NativeRow(note,91,1),ESP_ERR_INVALID_STATE);

    // Keep the held originals in place when a competing request claims one
    // selected session/sequence in a different published source.
    auto competitor=NativeRow(note,35,1);
    const auto id=Id(90);
    const size_t offset=note?30:24;
    std::memcpy(competitor.data()+offset,id.data(),id.size());
    const uint32_t crc=esp_rom_crc32_le(UINT32_MAX,competitor.data(),competitor.size()-4)^UINT32_MAX;
    std::memcpy(competitor.data()+competitor.size()-4,&crc,4);
    changed_source(paths[0],competitor,ESP_ERR_INVALID_RESPONSE);

    files[paths[0]][stride-1]^=2; // A different corrupt frame still cannot satisfy the whole original SHA.
    stage(data,ESP_ERR_INVALID_CRC);
}

bool IsCensusPath(std::string_view path)
{
    for (bool note:{false,true})
        for (const auto& source:ReconstructedPaths(note))
            if (path==source) return true;
    return false;
}

bool IsInstallTargetPath(std::string_view path)
{
    return path==kTarget || path==kMissingTarget || path==kWordTarget ||
        path=="/storage/wsq.v1" || path=="/storage/wsr.v1";
}
} // namespace

extern "C" int __wrap_open(const char* name,int flags, ...)
{
    const bool writable = (flags & O_WRONLY) != 0;
    if (std::strcmp(name,kA) && std::strcmp(name,kB) && std::strcmp(name,kRepair) &&
        std::strcmp(name,kRepairDraft) && std::strcmp(name,kInstallDraft) &&
        !IsInstallTargetPath(name) && !IsCensusPath(name))
        std::abort();
    if (writable && std::strcmp(name,kA) && std::strcmp(name,kB) && std::strcmp(name,kRepairDraft) && std::strcmp(name,kInstallDraft)) std::abort();
    if (writable) {
        if ((flags & (O_CREAT|O_EXCL)) != (O_CREAT|O_EXCL)) std::abort();
        if (files.count(name)) { errno = EEXIST; return -1; }
        files.emplace(name,Bytes{});
        ++created;
    } else if (!files.count(name)) { errno = ENOENT; return -1; }
    handles.emplace(next_fd,Handle{name,writable,0});
    return next_fd++;
}

extern "C" ssize_t __wrap_write(int fd,const void* data,size_t size)
{
    auto& handle = handles.at(fd);
    if (!handle.writable || size > 512) std::abort();
    ++writes;
    if (handle.name==kRepairDraft && writes==3) {
        if (fault==Fault::kCancel) cancelled=true;
        if (fault==Fault::kExpired) now_us=kDeadline;
    }
    if (fault == Fault::kInterrupt && writes == 1) { errno = EINTR; return -1; }
    if (writes == 2) {
        if (fault == Fault::kWrite || fault == Fault::kAbortCleanup) { errno = EIO; return -1; }
        if (fault == Fault::kNoSpace) { errno = ENOSPC; return -1; }
        if (fault == Fault::kZeroWrite) return 0;
    }
    size = std::min(size,size_t(53));
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto& file = files.at(handle.name);
    file.insert(file.end(),bytes,bytes+size);
    return size;
}

extern "C" ssize_t __wrap_read(int fd,void* data,size_t size)
{
    auto& handle = handles.at(fd);
    if (handle.writable) std::abort();
    const auto& file = files.at(handle.name);
    if (fault == Fault::kReadbackShort && handle.offset > 0) return 0;
    const auto count = std::min({size,size_t(93),file.size()-handle.offset});
    if (!count) return 0;
    auto* bytes = static_cast<uint8_t*>(data);
    std::copy_n(file.data()+handle.offset,count,bytes);
    if (fault == Fault::kVerifyBytes && handle.offset == 0) bytes[0] ^= 1;
    handle.offset += count;
    return count;
}

extern "C" int __wrap_fsync(int fd)
{
    if (!handles.at(fd).writable) std::abort();
    ++fsyncs;
    return fault == Fault::kFlush ? -1 : 0;
}

extern "C" int __wrap_close(int fd)
{
    const bool writer = handles.at(fd).writable;
    handles.erase(fd);
    return (writer && fault == Fault::kWriterClose) || (!writer && fault == Fault::kReaderClose) ? -1 : 0;
}

extern "C" int __wrap_stat(const char* name,struct stat* value)
{
    const auto it = files.find(name);
    if (it == files.end()) { errno = ENOENT; return -1; }
    *value = {};
    value->st_mode = S_IFREG;
    value->st_size = it->second.size();
    return 0;
}

extern "C" int __wrap_fstat(int fd,struct stat* value)
{
    if (fault == Fault::kReadbackStat) return -1;
    const auto& handle = handles.at(fd);
    return __wrap_stat(handle.name.c_str(),value);
}

extern "C" int __wrap_unlink(const char* name)
{
    const bool install_path=!std::strcmp(name,kInstallDraft) || IsInstallTargetPath(name);
    if (install_path && durable.status.phase!=StorageRepairPhase::kPublishing &&
        durable.status.phase!=StorageRepairPhase::kRollingBack) std::abort();
    if (std::strcmp(name,kA) && std::strcmp(name,kB) && std::strcmp(name,kRepairDraft) &&
        !install_path) std::abort();
    if (fault == Fault::kAbortCleanup) return -1;
    return files.erase(name) == 1 ? 0 : -1;
}

extern "C" int __wrap_rename(const char* from,const char* to)
{
    const bool bundle=!std::strcmp(from,kRepairDraft) && !std::strcmp(to,kRepair);
    const bool install=!std::strcmp(from,kInstallDraft) && IsInstallTargetPath(to);
    if (install && (durable.status.phase!=StorageRepairPhase::kPublishing &&
        durable.status.phase!=StorageRepairPhase::kRollingBack)) std::abort();
    if ((!bundle && !install) || files.count(to)) std::abort();
    if (fault==Fault::kRename) return -1;
    files[to]=std::move(files.at(from));
    files.erase(from);
    if (install && fault==Fault::kRenameCommitted) return -1;
    if (install && fault==Fault::kInstallTargetDamage) files.at(to).front()^=1;
    if (bundle && fault==Fault::kPublishedDamage) {
        auto& bytes=files.at(to);
        bytes[bytes.size()-3*kRecoveryInstallEvidenceRowBytes+3]^=1;
    }
    return 0;
}

extern "C" off_t __wrap_lseek(int fd,off_t offset,int mode)
{
    auto& handle=handles.at(fd);
    if (mode!=SEEK_SET || offset<0 || static_cast<size_t>(offset)>files.at(handle.name).size()) return -1;
    handle.offset=offset;
    return offset;
}

bool esp_spiffs_mounted(const char*) { return fault != Fault::kMount; }
esp_err_t esp_spiffs_info(const char*,size_t* total,size_t* used)
{
    if (fault == Fault::kCapacityQuery) return ESP_FAIL;
    *total = 8*1024*1024;
    *used = fault == Fault::kCapacity ? *total-100 : 0;
    return ESP_OK;
}
void esp_fill_random(void* output, size_t size) { std::memset(output,0x11,size); }

bool HostAcquireLease() { ++lease_depth; return true; }
void HostReleaseLease() { --lease_depth; }
namespace wqn::runtime {
bool HasActiveStorageTempFileLease() { return fault == Fault::kLease; }
bool HasActivePackStreamPath() { return false; }
bool IsStorageEvidenceBootModeActive() { return true; }
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* boot) {
    if (fault == Fault::kBoot) return ESP_ERR_INVALID_STATE;
    boot->preservation_only = fault == Fault::kRaw;
    boot->observed_generation = 3;
    return ESP_OK;
}
esp_err_t ReadStorageRepairIntent(StorageRepairIntent* intent) {
    if (fault == Fault::kRepairUnreadable) return ESP_FAIL;
    *intent = durable;
    if (fault == Fault::kRepairPending) intent->status.phase = StorageRepairPhase::kPublishing;
    return ESP_OK;
}
esp_err_t InspectStorageRecovery(StorageRecoverySnapshot* snapshot) {
    if (fault==Fault::kRepairUnreadable) return ESP_FAIL;
    snapshot->observed_generation=3;
    snapshot->reset_id_size=16;
    snapshot->reset_id={9,8,7,6};
    snapshot->repair=durable.status;
    snapshot->reset_policy=fault==Fault::kRepairPending || durable.status.phase!=StorageRepairPhase::kNone ?
        StorageRecoveryResetPolicy::kUnavailable : StorageRecoveryResetPolicy::kAllowed;
    return ESP_OK;
}
esp_err_t RecordStorageRepairProgressOnOwner(const StorageRepairIntent* prior,const StorageRepairIntent& next)
{
    ++record_calls;
    if (prior ? prior->status.phase!=durable.status.phase || prior->status.published!=durable.status.published ||
                 prior->status.restored!=durable.status.restored || prior->readback_sha256!=durable.readback_sha256
              : durable.status.phase!=StorageRepairPhase::kNone || next.status.phase!=StorageRepairPhase::kAuthorized)
        return ESP_ERR_INVALID_STATE;
    if (prior && !lease_depth) std::abort();
    if (record_calls==record_interrupt) {
        if (record_persists_on_interrupt) durable=next;
        return ESP_FAIL;
    }
    durable=next;
    return ESP_OK;
}
esp_err_t ClearVerifiedStorageRepairOnOwner(const StorageRepairIntent& expected)
{
    if (!lease_depth || expected.status.phase!=durable.status.phase ||
        expected.readback_sha256!=durable.readback_sha256) return ESP_ERR_INVALID_STATE;
    durable={};
    return ESP_OK;
}
} // namespace wqn::runtime

namespace wqn::services {
bool IsStorageServiceTask() { return fault != Fault::kOwner; }
esp_err_t RecheckStorageRecoveryExportOnOwner(const StorageRecoveryExportResult& exported,
    bool (*)(void*),void*,int64_t) {
    ++export_recheck_count;
    return exported.logical_manifest_verified && fault != Fault::kArchiveDrift ? ESP_OK : ESP_ERR_INVALID_STATE;
}
} // namespace wqn::services

namespace wqn::recovery_usb {
esp_err_t Reserve() { ++reserved; return ESP_OK; }
int Write(const uint8_t* bytes,size_t size,uint32_t) {
    if (fault == Fault::kUsbAck && (sent.find("WQCS1 S ") != sent.npos ||
        std::string_view(reinterpret_cast<const char*>(bytes),size).substr(0,8) == "WQCS1 S ")) return -1;
    const auto count = std::min(size,size_t(23));
    if (interactive) {
        std::fwrite(bytes,1,count,stdout);
        std::fflush(stdout);
    } else sent.append(reinterpret_cast<const char*>(bytes),count);
    return static_cast<int>(count);
}
int Read(uint8_t* buffer,size_t size,uint32_t) {
    if (size != 1) return -1;
    if (interactive) {
        const int value = std::fgetc(stdin);
        if (value == EOF) return -1;
        *buffer = static_cast<uint8_t>(value);
    } else {
        if (from_usb == receiving.size()) { now_us += 10000000; return 0; }
        *buffer = receiving[from_usb++];
    }
    return 1;
}
} // namespace wqn::recovery_usb

int main(int argc,char** argv)
{
    source.capture_id.fill(0x11);
    source.mac.fill(0x22);
    source.firmware_elf_sha256.fill(0x33);
    source_manifest.fill(0x44);
    files[kOriginal] = originals;
    if (argc == 2 || (argc >= 4 && argc <= 6)) {
        interactive = true;
        const std::string manifest(argv[1]);
        if (manifest.size() != 64) return 3;
        for (size_t i = 0; i < 32; ++i)
            source_manifest[i] = std::stoul(manifest.substr(2*i,2),nullptr,16);
        const bool reconstructed=argc==6 && std::strcmp(argv[2],"--reconstructed")==0;
        if (reconstructed) {
            for (const auto& path:ReconstructedPaths(std::strcmp(argv[4],"note")==0)) {
                files.erase(path);
                std::ifstream in(std::string(argv[3])+path.substr(8),std::ios::binary);
                if (in) files[path]=Bytes(std::istreambuf_iterator<char>(in),{});
            }
        }
        const auto before=files;
        StorageRecoveryCandidateSummary summary;
        const auto error = ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary);
        if (reconstructed) {
            auto retained=files;
            retained.erase(kA);
            retained.erase(kB);
            return error==ESP_OK && summary.staged && summary.status_sent && accepted.transfer.reconstructed &&
                summary.source_observations==std::stoul(argv[5]) && retained==before &&
                export_recheck_count==2 && RecheckRecoveryCandidateStageOnOwner(accepted,Budget())==ESP_OK ? 0 : 1;
        }
        return error == ESP_OK && summary.staged && summary.status_sent && files.at(kOriginal) == originals &&
            RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_OK &&
            (argc == 2 || (argc == 4 && ReviewHostCandidate(argv[2],argv[3])) ||
             (argc == 5 && ReviewHostCandidate(argv[2],argv[4],{2,0}) &&
                ReviewHostCandidate(argv[3],argv[4],{2,1})) ||
             (argc == 6 && ReviewHostCandidate(argv[2],argv[3],{},argv[4],argv[5]))) ? 0 : 1;
    }
    const auto word = Make(false), note = Make(true);
    files[kA] = {1,2};
    files[kB] = {3,4};
    auto stale = accepted; stale.staged = true;
    Check(RecheckRecoveryCandidateStageOnOwner(stale,Budget()) == ESP_ERR_INVALID_STATE,
        "untrusted spool paths after reboot have no live receipt");
    StageCase(word,Fault::kNone,ESP_OK);
    for (const auto& [injection,expected] : {
        std::pair{Fault::kCapacity,ESP_ERR_NO_MEM}, {Fault::kCapacityQuery,ESP_FAIL}, {Fault::kWrite,ESP_FAIL},
        {Fault::kNoSpace,ESP_ERR_NO_MEM}, {Fault::kZeroWrite,ESP_FAIL}, {Fault::kFlush,ESP_FAIL},
        {Fault::kWriterClose,ESP_FAIL}, {Fault::kReaderClose,ESP_FAIL}, {Fault::kVerifyBytes,ESP_ERR_INVALID_CRC},
        {Fault::kReadbackShort,ESP_FAIL}, {Fault::kReadbackStat,ESP_ERR_INVALID_SIZE},
        {Fault::kOwner,ESP_ERR_INVALID_STATE}, {Fault::kBoot,ESP_ERR_INVALID_STATE}, {Fault::kRaw,ESP_ERR_INVALID_STATE},
        {Fault::kMount,ESP_ERR_INVALID_STATE}, {Fault::kLease,ESP_ERR_INVALID_STATE},
        {Fault::kRepairPending,ESP_ERR_INVALID_STATE}, {Fault::kRepairUnreadable,ESP_FAIL},
        {Fault::kCancel,ESP_ERR_INVALID_STATE}, {Fault::kExpired,ESP_ERR_TIMEOUT},
        {Fault::kInputTruncate,ESP_ERR_INVALID_RESPONSE}, {Fault::kEnd,ESP_ERR_INVALID_RESPONSE},
        {Fault::kLateCancel,ESP_ERR_INVALID_STATE}, {Fault::kAbortCleanup,ESP_FAIL}
    }) StageCase(note,injection,expected);
    StageCase(note,Fault::kNone,ESP_ERR_INVALID_SIZE,1);
    auto corrupt = note;
    corrupt.bytes.back() ^= 1;
    StageCase(corrupt,Fault::kNone,ESP_ERR_INVALID_RESPONSE);
    StageCase(note,Fault::kInterrupt,ESP_OK);
    StageCase(word,Fault::kReenter,ESP_OK);
    auto wrong = accepted;
    wrong.source_manifest_sha256[0] ^= 1;
    Check(RecheckRecoveryCandidateStageOnOwner(wrong,Budget()) == ESP_ERR_INVALID_STATE,
        "receipt is bound to the exported capture and logical manifest");
    wrong = accepted; ++wrong.transfer.files;
    Check(RecheckRecoveryCandidateStageOnOwner(wrong,Budget()) == ESP_ERR_INVALID_STATE,
        "receipt role counts are bound to the accepted spool");

    for (const auto& [injection,expected] : {
        std::pair{Fault::kNone,ESP_OK}, {Fault::kCapacity,ESP_ERR_NO_MEM}, {Fault::kArchiveDrift,ESP_ERR_INVALID_STATE},
        {Fault::kUsbAck,ESP_OK}
    }) {
        Prepare(injection);
        receiving = Frames(note,Challenge(0x55)) + Frames(note);
        StorageRecoveryCandidateSummary summary;
        const auto error = ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary);
        Check(error == expected && summary.staged == (error == ESP_OK),"real USB receive result");
        Check(summary.status_sent == (injection == Fault::kNone),"USB terminal status may be uncertain after readback");
        Check(files.at(kOriginal) == originals && handles.empty(),"USB failure and late receipt loss preserve originals");
        if (injection == Fault::kArchiveDrift) Check(reserved == 0 && sent.empty(),"archive drift stops before USB offer");
        if (injection == Fault::kCapacity) Check(sent.find("WQCS1 A ") == sent.npos,"device refuses space before inviting data");
    }
    Prepare();
    receiving = Frames(note);
    const auto offset = receiving.find("WQCS1 D 00000000");
    receiving[offset+15] = '1';
    StorageRecoveryCandidateSummary summary;
    Check(ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary) ==
        ESP_ERR_INVALID_RESPONSE && !summary.staged && created == 0,"bad USB offset cannot publish or create a spool");
    JournalCases(false);
    JournalCases(true);
    CandidateCheckpointCases(false);
    CandidateCheckpointCases(false,true);
    CandidateCheckpointCases(false,true,false,true);
    CandidateCheckpointCases(true);
    CandidateCheckpointCases(true,false,true);
    MaterialCases(note);
    BatchMaterialCase(word);
    ReconstructedCases(false);
    ReconstructedCases(true);
    std::printf("Recovery candidate staging: %d checks, %d failures (production USB and storage owner, host VFS ports; NOT HIL)\n",checks,failures);
    return failures != 0;
}
