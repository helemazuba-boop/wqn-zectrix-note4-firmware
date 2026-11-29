// Built by outbox_candidate.py from pinned production codec/scanner/replay code.
// Inputs and outputs are private host files. No device/storage service is linked.
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
@@HEADER@@
extern "C" uint32_t esp_rom_crc32_le(uint32_t, const uint8_t*, uint32_t);
void Log(const char*, const char*, ...) {}
#define ESP_LOGW(...) Log(__VA_ARGS__)
constexpr char kTag[] = "native-candidate";
@@DECLARATIONS@@
namespace native_candidate {
@@CONSTANTS@@
@@RECORDS@@
@@FUNCTIONS@@
}
using namespace native_candidate;
using Session = wqn::Persisted@@DOMAIN@@Session;

int Fail(const char* reason) {
    std::printf("{\"error\":\"%s\"}\n", reason); return 3;
}
bool Read(const char* path, std::vector<uint8_t>* bytes) {
    FILE* file = std::fopen(path, "rb"); if (!file) return false;
    uint8_t block[8192]; size_t count;
    while ((count = std::fread(block, 1, sizeof(block), file)) != 0) {
        bytes->insert(bytes->end(), block, block + count);
        if (bytes->size() > 4U * 1024U * 1024U) { std::fclose(file); return false; }
    }
    const bool ok = std::ferror(file) == 0;
    return std::fclose(file) == 0 && ok;
}
bool Put(const char* path, const std::vector<uint8_t>& bytes) {
    FILE* file = std::fopen(path, "wbx"); if (!file) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() && std::fflush(file) == 0;
    return std::fclose(file) == 0 && ok;
}
std::vector<uint8_t> SessionBytes(const Session& session) {
    std::vector<uint8_t> payload;
    if (!EncodeSession(session, &payload)) return {};
    SessionHeader header{};
    header.magic = kSessionMagic; header.version = kSessionSchemaVersion;
    header.payload_size = payload.size(); header.payload_crc = Crc32(payload.data(), payload.size());
    std::vector<uint8_t> bytes(sizeof(header) + payload.size());
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), payload.data(), payload.size());
    return bytes;
}
void Replay(const OutboxScan& scan, Session* session) {
    bool changed = false;
#if WORD
    ReconcileSession(scan.acknowledged, session, &changed);
    ReconcileSession(scan.pending, session, &changed);
    ReconcileSession(scan.suspended, session, &changed);
#else
    ReconcileSessionFromOutbox(scan, session, &changed);
#endif
}
void Counts(const OutboxScan& scan) {
    std::printf("{\"pending\":%zu,\"acknowledged\":%zu,\"suspended\":%zu,\"records\":%zu}",
        scan.pending.size(), scan.acknowledged.size(), scan.suspended.size(), scan.total_records);
}
#if WORD
bool Expand(const Session& retained,const wqn::LocalWordSessionDescriptor& descriptor,Session* full)
{
    const auto& native=descriptor.session;
    const auto& a=retained.remote;
    const auto& b=native.remote;
    if (a.items.empty() || retained.start_index!=native.start_index ||
        retained.deck_scope_generation!=native.deck_scope_generation ||
        a.session_id!=b.session_id || a.mode!=b.mode || a.purpose!=b.purpose ||
        a.ordering!=b.ordering || a.seed!=b.seed || a.include_mastered!=b.include_mastered ||
        a.optional_count!=b.optional_count || a.progress_revision!=b.progress_revision ||
        a.deck_ids.size()!=b.deck_ids.size() || a.snapshot.size()!=b.snapshot.size()) return false;
    for (size_t i=0;i<a.deck_ids.size();++i) {
        if (std::strcmp(a.deck_ids[i].value,b.deck_ids[i].value)!=0) return false;
    }
    for (size_t i=0;i<a.snapshot.size();++i) {
        const auto& left=a.snapshot[i];
        const auto& right=b.snapshot[i];
        if (std::strcmp(left.deck_id,right.deck_id)!=0 || std::strcmp(left.sha256,right.sha256)!=0 ||
            left.content_revision!=right.content_revision || left.pack_revision!=right.pack_revision) return false;
    }
    const size_t first=a.items.front().ordinal;
    wqn::runtime::RecoveryWordWindow window;
    if (!wqn::runtime::ResolveRecoveryWordWindow(first,a.items.size(),b.items.size(),first,&window) ||
        a.cursor!=std::to_string(first+a.items.size()) || a.has_more!=(first+a.items.size()<b.items.size()))
        return false;
    for (size_t i=0;i<a.items.size();++i) {
        const auto& left=a.items[i];
        const auto& right=b.items[first+i];
        if (left.ordinal!=right.ordinal || std::strcmp(left.item_id,right.item_id)!=0 ||
            std::strcmp(left.deck_id,right.deck_id)!=0) return false;
    }
    *full=retained;
    full->position=first+retained.position;
    full->remote.items=b.items;
    full->remote.has_more=false;
    full->remote.cursor.clear();
    return true;
}
#endif

int main(int argc, char** argv) {
    const bool recovered = argc > 1 && std::strcmp(argv[1], "--recovered-source") == 0;
    if (recovered) {
        ++argv;
        --argc;
    }
    if (argc < 6 || argc > 8) return Fail("NATIVE_ARGUMENTS");
    const bool pause_override = argc>=7 && std::strcmp(argv[6], "-")!=0;
#if WORD
    if (pause_override && std::strcmp(argv[6], "0")!=0 && std::strcmp(argv[6], "1")!=0)
        return Fail("NATIVE_PAUSE_ARGUMENT");
#else
    if (argc!=6) return Fail("NATIVE_PAUSE_WORD_ONLY");
#endif
    Session original;
    if (LoadSessionFile(argv[1], &original@@LOAD_SCOPE@@) != ESP_OK) return Fail("NATIVE_SESSION_INVALID");
    std::vector<uint8_t> original_session;
    if (!Read(argv[1], &original_session) || SessionBytes(original) != original_session)
        return Fail("NATIVE_SESSION_ROUNDTRIP_NOT_EXACT");
    std::vector<uint8_t> journal;
    if (!Read(argv[2], &journal)) return Fail("NATIVE_SOURCE_READ");
    const size_t original_size = journal.size();
    OutboxScan source;
    const auto source_result = ScanOutboxFile(argv[2], &source);
#if WORD
    constexpr size_t live_capacity = wqn::kWordObservationOutboxCapacity;
#else
    constexpr size_t live_capacity = wqn::kNoteObservationOutboxCapacity;
#endif
    // The private reconstructed prefix contains observations whose verified
    // ACKs have not been encoded yet. The native scanner fills the complete
    // result before returning its final live-queue capacity check.
    const bool temporary_capacity_exceeded = recovered && source_result == ESP_ERR_INVALID_SIZE &&
        original_size % sizeof(OutboxRecord) == 0 &&
        source.total_records == original_size / sizeof(OutboxRecord) &&
        source.pending.size() + source.suspended.size() > live_capacity;
    if (source.partial_tail || (source_result != ESP_OK && !temporary_capacity_exceeded))
        return Fail("NATIVE_SOURCE_INVALID");
    std::vector<uint8_t> query;
    if (!Read(argv[3], &query)) return Fail("NATIVE_REQUEST_LIST");
    const size_t max_ids = recovered ? source.pending.size() : 8192;
    std::vector<std::string> ids;
    std::string current;
    for (uint8_t ch : query) {
        if (ch == '\n') {
            if (current.size() < 16 || current.size() > 64 ||
                std::find(ids.begin(), ids.end(), current) != ids.end() ||
                ids.size() >= max_ids)
                return Fail("NATIVE_REQUEST_LIST");
            ids.push_back(current); current.clear();
        } else {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') || current.size() >= 64)
                return Fail("NATIVE_REQUEST_LIST");
            current.push_back(static_cast<char>(ch));
        }
    }
    if (!current.empty() || (!recovered && ids.empty())) return Fail("NATIVE_REQUEST_LIST");
    size_t matching = 0;
    for (const auto& id : ids) {
        const auto found = std::find_if(source.pending.begin(), source.pending.end(),
            [&](const auto& record) { return id == record.request_id; });
        if (found == source.pending.end()) return Fail("NATIVE_PROPOSAL_NOT_PENDING");
        if (original.remote.session_id == found->session_id &&
            static_cast<uint8_t>(original.remote.mode) == found->mode) ++matching;
        wqn::Durable@@DOMAIN@@Observation observation;
        observation.request_id = id;
        OutboxRecord marker{};
        if (BuildObservationRecord(observation, OutboxRecordKind::kAck, &marker) != ESP_OK)
            return Fail("NATIVE_ACK_ENCODE");
        const auto* raw = reinterpret_cast<const uint8_t*>(&marker);
        journal.insert(journal.end(), raw, raw + sizeof(marker));
    }
    if (!matching && !recovered) return Fail("NATIVE_SESSION_HAS_NO_PROPOSALS");
    if (!Put(argv[5], journal)) return Fail("NATIVE_OUTPUT_WRITE");
    OutboxScan candidate;
    if (ScanOutboxFile(argv[5], &candidate) != ESP_OK || candidate.partial_tail ||
        source.pending.size() != candidate.pending.size() + ids.size() ||
        candidate.acknowledged.size() != source.acknowledged.size() + ids.size() ||
        candidate.suspended.size() != source.suspended.size() ||
        candidate.suspended_reasons != source.suspended_reasons) return Fail("NATIVE_DISPOSITION_CHANGED");
    auto expected = original;
#if WORD
    const bool has_descriptor=argc==8;
    if (has_descriptor) {
        std::vector<uint8_t> raw;
        wqn::LocalWordSessionDescriptor descriptor;
        if (!Read(argv[7],&raw) ||
            DecodeLocalDescriptor(raw,original.remote.session_id,&descriptor)!=ESP_OK ||
            !Expand(original,descriptor,&expected)) return Fail("NATIVE_DESCRIPTOR_BINDING");
    }
#endif
    auto result = expected;
    Replay(source, &expected);
    Replay(candidate, &result);
    // Match the production load order: NVS/legacy pause wins after replay,
    // including terminal replay. No argument preserves the prior behavior.
    if (pause_override) {
        expected.paused = result.paused = argv[6][0] == '1';
    }
    auto bytes = SessionBytes(result);
    if (bytes.empty() || bytes != SessionBytes(expected)) return Fail("NATIVE_REPLAY_CHANGED_BY_ACK_PARTITION");
#if WORD
    if (!SessionCoversRecords(candidate.acknowledged, result)) return Fail("NATIVE_CHECKPOINT_INCOMPLETE");
    if ((has_descriptor || recovered) && (!SessionCoversRecords(candidate.pending,result) ||
        !SessionCoversRecords(candidate.suspended,result))) return Fail("NATIVE_CHECKPOINT_INCOMPLETE");
    if (has_descriptor) {
        wqn::runtime::RecoveryWordWindow window;
        Session persisted;
        if (!wqn::runtime::ResolveRecoveryWordWindow(original.remote.items.front().ordinal,
                original.remote.items.size(),result.remote.items.size(),result.position,&window) ||
            !wqn::runtime::StoreRecoveryWordWindow(result,window,&persisted)) return Fail("NATIVE_WINDOW_PROJECTION");
        result=std::move(persisted);
        bytes=SessionBytes(result);
        if (bytes.empty()) return Fail("NATIVE_WINDOW_ENCODE");
    }
#else
    const auto covered = [&](const auto& records) {
        return std::none_of(records.begin(), records.end(), [&](const auto& record) {
            return result.remote.session_id == record.session_id && record.sequence >= result.remote.next_sequence;
        });
    };
    if (!covered(candidate.acknowledged) ||
        (recovered && (!covered(candidate.pending) || !covered(candidate.suspended))))
        return Fail("NATIVE_CHECKPOINT_INCOMPLETE");
#endif
    if (!Put(argv[4], bytes)) return Fail("NATIVE_OUTPUT_WRITE");
    Session reloaded;
    if (LoadSessionFile(argv[4], &reloaded@@LOAD_SCOPE@@) != ESP_OK || SessionBytes(reloaded) != bytes)
        return Fail("NATIVE_CANDIDATE_RELOAD_FAILED");
    std::printf("{\"session_id\":\"%s\",\"mode\":%u,\"proposals\":%zu,\"matching_proposals\":%zu,",
        original.remote.session_id.c_str(), static_cast<unsigned>(original.remote.mode), ids.size(), matching);
    std::printf("\"source\":"); Counts(source); std::printf(",\"candidate\":"); Counts(candidate);
    if (pause_override) std::printf(",\"pause_overlay_applied\":true,\"checkpoint_paused\":%s", result.paused ? "true" : "false");
    std::printf(",\"checkpoint_next_sequence\":%llu,\"position\":%u,\"prefix_bytes\":%zu,"
        "\"replay_partition_invariant\":true,\"native_reload_verified\":true}\n",
        static_cast<unsigned long long>(result.remote.next_sequence), result.position, original_size);
}
