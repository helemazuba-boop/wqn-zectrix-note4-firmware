#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include "recovery_usb.h"
#include "services/storage_recovery_plan.h"

using namespace wqn::services;
using Role = wqn::runtime::RecoveryJournalCopyRole;
using namespace std::string_literals;
namespace {
constexpr char uuid[] = "00112233-4455-6677-8899-aabbccddeeff";
constexpr int64_t deadline = 60000;
const std::string nonce(32, '5');
enum class Mode { kFixture, kInteractive };
Mode mode;
bool owner = true, preserve = false, stop = false, cancel_at_ack = false;
unsigned opens = 0, checks = 0, failures = 0;
int64_t now = 0;
std::string input, written;
size_t offset = 0;
const char* scenario = "";
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL recovery-plan [%s]:%d %s\n", scenario, __LINE__, #c); } } while(false)

StorageRecoveryExportResult Export()
{
    StorageRecoveryExportResult result;
    result.source_complete = result.commit_acknowledged = result.logical_manifest_verified =
        result.identity_available = true;
    result.error = result.source_error = result.transfer_error = ESP_OK;
    result.capture_id.fill(0x11);
    result.mac.fill(0x22);
    result.firmware_elf_sha256.fill(0x33);
    result.manifest_sha256.fill(0x44);
    return result;
}

std::string Frame(std::string_view fields, std::string_view challenge)
{
    return "WQVP1 P " + std::string(challenge) + " " + std::string(fields) + "\n";
}
bool Cancelled(void*) { return stop || (cancel_at_ack && written.find("WQVP1 A ") != written.npos); }

void Test(const char* name, const StorageRecoveryExportResult& exported, std::string data, esp_err_t expected, Role role = Role::kBackup,bool batch=false)
{
    scenario = name;
    input = std::move(data);
    written.clear(); now = 0; opens = 0; offset = 0;
    StorageRecoveryVerificationPlan received;
    received.first.capture_id.fill(0xff);
    const auto status = ReceiveStorageRecoveryPlanOnOwner(exported, Cancelled, nullptr, deadline, &received);
    const auto& plan=received.first;
    CHECK(status == expected);
    if (expected == ESP_OK) {
        CHECK(received.sessions==(batch?2:1));
        if (batch) CHECK(received.candidate_manifest_sha256[0]==0xcc && received.Session(1).mode==0);
        CHECK(opens == 1 && plan.capture_id == exported.capture_id && plan.manifest_sha256 == exported.manifest_sha256);
        CHECK(plan.kind == RecoveryVerificationKind::kLocalWord && plan.mode == 5);
        CHECK(std::string_view(plan.expected_session_id.data()) == uuid);
        CHECK(plan.session.bytes == 18 && !plan.session.backup && plan.session.sha256[0] == 0xaa);
        CHECK(plan.journal.bytes == 0 && plan.journal.role == role && plan.journal.sha256[31] == 0xbb);
        CHECK(plan.descriptor.bytes == 18 && plan.eligibility.bytes == 18);
        const auto offer = "\nWQVP1 O " + nonce + " " + std::string(32,'1') + " " + std::string(12,'2') +
            " " + std::string(64,'3') + " " + std::string(64,'4') + "\n";
        CHECK(written == offer + "WQVP1 A " + nonce + "\n");
    } else {
        CHECK(received.sessions == 0 && plan.capture_id[0] == 0 && plan.expected_session_id[0] == 0);
        if (!cancel_at_ack) CHECK(written.find("WQVP1 A ") == written.npos);
        if (!owner || preserve || !exported.logical_manifest_verified || stop) CHECK(opens == 0);
    }
}
} // namespace

int64_t esp_timer_get_time() { return now; }
void esp_fill_random(void* bytes, size_t size) { std::memset(bytes, 0x55, size); }
namespace wqn::services {
bool IsStorageServiceTask() { return owner; }
}
namespace wqn::runtime {
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* result) {
    result->preservation_only = preserve;
    return ESP_OK;
}
}
namespace wqn::recovery_usb {
esp_err_t Reserve() { ++opens; return ESP_OK; }
int Write(const uint8_t* data, size_t size, uint32_t) {
    const auto count = size > 17 ? 17 : size;
    if (mode == Mode::kInteractive) {
        std::fwrite(data, 1, count, stdout);
        std::fflush(stdout);
    } else written.append(reinterpret_cast<const char*>(data), count);
    return static_cast<int>(count);
}
int Read(uint8_t* data, size_t size, uint32_t) {
    if (size != 1) return -1;
    if (mode == Mode::kInteractive) {
        const int byte = std::fgetc(stdin);
        if (byte == EOF) return -1;
        *data = static_cast<uint8_t>(byte);
    } else {
        if (offset == input.size()) { now += 10000; return 0; }
        *data = static_cast<uint8_t>(input[offset++]);
    }
    return 1;
}
}

int main(int argc, char** argv)
{
    auto exported = Export();
    if (argc == 3) {
        mode = Mode::kInteractive;
        exported.outbox_inspection_error=ESP_OK;
        exported.outbox[0].damaged_frames_scanned=true;
        const std::string manifest(argv[1]);
        if (manifest.size() != 64) return 3;
        for (size_t i = 0; i < 32; ++i)
            exported.manifest_sha256[i] = std::stoul(manifest.substr(i*2,2), nullptr, 16);
        StorageRecoveryVerificationPlan received;
        if (ReceiveStorageRecoveryPlanOnOwner(exported,nullptr,nullptr,deadline,&received) != ESP_OK) return 1;
        const auto& result=received.first;
        if(argv[2][0]=='D'){
            const auto& pin=received.damaged.pins[0];
            return received.sessions==1&&received.damaged.count==1&&
                result.kind==RecoveryVerificationKind::kServerWord&&result.mode==0&&
                pin.role==Role::kPrimary&&pin.offset==200&&pin.sequence==3&&
                std::string_view(pin.request_id.data())=="request-original-03"?0:2;
        }
        if (argv[2][0]=='C') {
            return received.reconstructed && received.sessions==1 && received.damaged.count==0 &&
                received.candidate_manifest_sha256[0]==0xcc &&
                result.kind==RecoveryVerificationKind::kNote && result.mode==0 &&
                result.session.bytes==7 && result.journal.sha256[0]==0 ? 0 : 2;
        }
        if (argv[2][0]=='M') {
            return received.sessions==2 && received.candidate_manifest_sha256[0]==0xcc &&
                received.Session(0).mode==5 && received.Session(1).mode==0 &&
                received.Session(1).session.bytes==7 && result.journal.role==Role::kPrimary ? 0 : 2;
        }
        if (received.sessions!=1) return 2;
        const bool interrupted = argv[2][0] == 'R';
        const auto expected_role = interrupted ? Role::kInterrupted : Role::kPrimary;
        if (result.kind != RecoveryVerificationKind::kLocalWord || result.mode != 5 ||
            std::string_view(result.expected_session_id.data()) != uuid || result.session.bytes != 7 ||
            result.journal.role != expected_role || result.journal.bytes != (interrupted ? 11u : 0u) ||
            !result.descriptor.backup || result.eligibility.bytes != 5) return 2;
        return 0;
    }

    const std::string pin = "P00000012" + std::string(64,'a');
    const std::string journal = "B00000000" + std::string(64,'b');
    const std::string fields = "L 5 " + std::string(uuid) + " " + uuid + " " + uuid +
        " " + pin + " " + journal + " " + pin + " " + pin;
    const auto accepted = Frame(fields, nonce);
    const std::string damaged_fields="W 0 "+std::string(uuid)+" "+uuid+" "+uuid+" "+pin+" - - -";
    const std::string damage_begin="WQVP1 D "+nonce+" 01 "+damaged_fields+"\n";
    const std::string damage_fact="WQVP1 F "+nonce+" P000000c8"+std::string(64,'b')+
        "0000000000000003 "+uuid+" request-original-03\n";
    const std::string damage_end="WQVP1 E "+nonce+"\n";
    Test("damage admission requires preserved damaged copy status",exported,damage_begin+damage_fact+damage_end,ESP_ERR_INVALID_STATE);
    auto held=exported;
    held.outbox_inspection_error=ESP_OK;
    held.outbox[0].damaged_frames_scanned=true;
    Test("damage admission requires all announced facts",held,damage_begin+damage_end,ESP_ERR_INVALID_RESPONSE);
    Test("damage admission rejects additional facts",held,damage_begin+damage_fact+damage_fact+damage_end,ESP_ERR_INVALID_RESPONSE);
    Test("valid after old control and stale plan", exported,
        "WQNT1 F discarded\n"+Frame(fields,std::string(32,'1'))+accepted,ESP_OK);
    const auto batch_begin="WQVP1 B "+nonce+" 2 "+std::string(64,'c')+"\n";
    const auto batch_end="WQVP1 E "+nonce+"\n";
    const std::string second="W 0 "+std::string(uuid)+" "+uuid+
        " 00112233-4455-6677-8899-aabbccddee00 "+pin+" "+journal+" - -";
    Test("two sessions pinned as a batch",exported,batch_begin+accepted+Frame(second,nonce)+batch_end,
        ESP_OK,Role::kBackup,true);
    Test("missing batch terminator",exported,batch_begin+accepted+Frame(second,nonce),ESP_ERR_TIMEOUT);
    Test("short batch",exported,batch_begin+accepted+batch_end,ESP_ERR_INVALID_RESPONSE);
    Test("duplicate session and mode",exported,batch_begin+accepted+accepted+batch_end,ESP_ERR_INVALID_RESPONSE);
    auto changed=second;
    changed[4]='1';
    Test("mixed actor batch",exported,batch_begin+accepted+Frame(changed,nonce)+batch_end,ESP_ERR_INVALID_RESPONSE);
    changed=second;
    changed[changed.find(journal)]='P';
    Test("mixed journal batch",exported,batch_begin+accepted+Frame(changed,nonce)+batch_end,ESP_ERR_INVALID_RESPONSE);
    Test("overfilled batch",exported,batch_begin+accepted+Frame(second,nonce)+Frame(second,nonce)+batch_end,
        ESP_ERR_INVALID_RESPONSE);
    Test("stale second batch row",exported,batch_begin+accepted+Frame(second,std::string(32,'1'))+batch_end,
        ESP_ERR_INVALID_RESPONSE);
    Test("zero candidate pin",exported,"WQVP1 B "+nonce+" 2 "+std::string(64,'0')+"\n"+accepted,
        ESP_ERR_INVALID_RESPONSE);
    Test("non-Word row in a batch",exported,batch_begin+accepted+Frame("N"+second.substr(1),nonce)+batch_end,
        ESP_ERR_INVALID_RESPONSE);
    const auto journal_offset = fields.find(journal);
    const auto selected = [&](char token) {
        auto body = fields;
        body[journal_offset] = token;
        return Frame(body,nonce);
    };
    Test("published primary remains accepted", exported,selected('P'),ESP_OK,Role::kPrimary);
    Test("published interrupted journal", exported,selected('R'),ESP_OK,Role::kInterrupted);
    Test("temporary journal refused", exported,selected('T'),ESP_ERR_INVALID_RESPONSE);
    for (const auto offset : {fields.find(pin),fields.find(pin,journal_offset),fields.rfind(pin)}) {
        auto body = fields;
        body[offset] = 'R';
        Test("interrupted tag limited to journal", exported,Frame(body,nonce),ESP_ERR_INVALID_RESPONSE);
    }
    Test("stale challenge", exported,Frame(fields,std::string(32,'1')),ESP_ERR_TIMEOUT);
    Test("embedded NUL", exported,Frame(fields.substr(0,2)+"\0"s+fields.substr(2),nonce),ESP_ERR_INVALID_RESPONSE);
    Test("extra field", exported,Frame(fields+" extra",nonce),ESP_ERR_INVALID_RESPONSE);
    Test("incomplete frame", exported,accepted.substr(0,accepted.size()-1),ESP_ERR_TIMEOUT);
    Test("oversize line", exported,std::string(512,'x'),ESP_ERR_INVALID_SIZE);
    Test("excess ignored bytes", exported,std::string(8200,'\n'),ESP_ERR_INVALID_SIZE);
    Test("missing eligibility", exported,Frame(fields.substr(0,fields.size()-pin.size())+"-",nonce),ESP_ERR_INVALID_RESPONSE);
    Test("unexpected descriptor", exported,Frame("W"+fields.substr(1),nonce),ESP_ERR_INVALID_RESPONSE);
    Test("unrecognized mode", exported,Frame("L 7"+fields.substr(3),nonce),ESP_ERR_INVALID_RESPONSE);
    cancel_at_ack = true;
    Test("late cancel", exported,accepted,ESP_ERR_INVALID_STATE);
    cancel_at_ack = false;
    stop = true;
    Test("early cancel", exported,accepted,ESP_ERR_INVALID_STATE);
    stop = false;
    owner = false;
    Test("wrong owner", exported,accepted,ESP_ERR_INVALID_STATE);
    owner = true; preserve = true;
    Test("preservation only", exported,accepted,ESP_ERR_INVALID_STATE);
    preserve = false; exported.logical_manifest_verified = false;
    Test("raw only", exported,accepted,ESP_ERR_INVALID_STATE);
    std::printf("Recovery plan wire: %u checks, %u failures (host USB ports; NOT HIL)\n",checks,failures);
    return failures != 0;
}
