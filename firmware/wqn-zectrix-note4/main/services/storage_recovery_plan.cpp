#include "services/storage_recovery_plan.h"

#include <algorithm>
#include <cstring>
#include <string_view>
#include "device_protocol/receipt_values.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "recovery_usb.h"
#include "services/storage_service.h"

namespace wqn::services {
namespace {
using namespace std::literals;
constexpr size_t kMaxLine = 511;  // Including any optional carriage return, excluding LF.
constexpr size_t kMaxInput = 8 * 1024;

struct Budget {
    bool (*cancelled)(void*);
    void* context;
    int64_t deadline;
    esp_err_t Check() const {
        if (cancelled && cancelled(context)) return ESP_ERR_INVALID_STATE;
        return esp_timer_get_time() < deadline ? ESP_OK : ESP_ERR_TIMEOUT;
    }
};

template<size_t N>
std::array<char,2*N> Hex(const std::array<uint8_t,N>& value)
{
    constexpr char digits[] = "0123456789abcdef";
    std::array<char,2*N> text;
    for (size_t i = 0; i < N; ++i) {
        text[i*2] = digits[value[i] >> 4];
        text[i*2+1] = digits[value[i] & 15];
    }
    return text;
}

int Nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

template<typename Pin>
bool FilePin(std::string_view text, Pin* file)
{
    if (text.size() != 72) return false;
    for (const auto digit : text.substr(0,8)) {
        const int value = Nibble(digit);
        if (value < 0) return false;
        file->bytes = (file->bytes << 4) | static_cast<uint32_t>(value);
    }
    if (file->bytes > 16 * 1024 * 1024) return false;
    for (size_t i = 0; i < file->sha256.size(); ++i) {
        const int high = Nibble(text[8+i*2]), low = Nibble(text[9+i*2]);
        if (high < 0 || low < 0) return false;
        file->sha256[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return std::any_of(file->sha256.begin(), file->sha256.end(), [](uint8_t byte) { return byte != 0; });
}

bool File(std::string_view text, RecoveryVerificationFile* file)
{
    if (text.empty() || (text.front() != 'P' && text.front() != 'B')) return false;
    file->backup = text.front() == 'B';
    return FilePin(text.substr(1), file);
}

bool Journal(std::string_view text, RecoveryVerificationJournal* file)
{
    using Role = runtime::RecoveryJournalCopyRole;
    if (text.empty()) return false;
    switch (text.front()) {
        case 'P': file->role = Role::kPrimary; break;
        case 'R': file->role = Role::kInterrupted; break;
        case 'B': file->role = Role::kBackup; break;
        default: return false;
    }
    return FilePin(text.substr(1), file);
}

bool Uuid(std::string_view text, std::array<char,37>* output)
{
    if (!protocol::outbox::values::Uuid(text)) return false;
    std::memcpy(output->data(),text.data(),text.size());
    return true;
}

bool Decode(std::string_view line, StorageRecoveryVerificationRequest* request,bool damaged=false)
{
    // Nine space-delimited fields after the validated challenge.
    std::array<std::string_view,9> fields;
    for (size_t i = 0; i < fields.size(); ++i) {
        const size_t delimiter = line.find(' ');
        if ((delimiter == line.npos) != (i == fields.size()-1)) return false;
        fields[i] = line.substr(0,delimiter);
        if (fields[i].empty()) return false;
        if (delimiter != line.npos) line.remove_prefix(delimiter+1);
    }
    if (fields[1].size() != 1 || fields[1][0] < '0' || fields[1][0] > '6') return false;
    request->mode = fields[1][0] - '0';
    if (fields[0] == "W") request->kind = RecoveryVerificationKind::kServerWord;
    else if (fields[0] == "L") request->kind = RecoveryVerificationKind::kLocalWord;
    else if (fields[0] == "N") request->kind = RecoveryVerificationKind::kNote;
    else return false;
    const bool local = request->kind == RecoveryVerificationKind::kLocalWord;
    const bool shuffle = request->mode == 5;
    if ((local && request->mode != 0 && !shuffle) ||
        (request->kind == RecoveryVerificationKind::kNote && request->mode > 1)) return false;
    return Uuid(fields[2], &request->user_id) && Uuid(fields[3], &request->device_id) &&
        Uuid(fields[4], &request->expected_session_id) &&
        File(fields[5], &request->session) && request->session.bytes != 0 &&
        (damaged ? fields[6]=="-" : Journal(fields[6], &request->journal)) &&
        (local ? File(fields[7], &request->descriptor) && request->descriptor.bytes != 0 : fields[7] == "-") &&
        (local && shuffle ? File(fields[8], &request->eligibility) && request->eligibility.bytes != 0 : fields[8] == "-");
}

bool DamagedFrame(std::string_view line,runtime::RecoveryDamagedObservationPin* pin)
{
    constexpr size_t kUuidAt=90,kRequestAt=kUuidAt+37;
    if(line.size()<=kRequestAt||line[kUuidAt-1]!=' '||line[kRequestAt-1]!=' '||
       !Uuid(line.substr(kUuidAt,36),&pin->receipt_id))return false;
    RecoveryVerificationJournal location;
    if(!Journal(line.substr(0,73),&location))return false;
    pin->role=location.role;
    pin->offset=location.bytes;
    pin->sha256=location.sha256;
    for(const char c:line.substr(73,16)){
        const int digit=Nibble(c);
        if(digit<0)return false;
        pin->sequence=(pin->sequence<<4)|static_cast<uint64_t>(digit);
    }
    const auto request=line.substr(kRequestAt);
    if(!protocol::outbox::values::RequestId(request))return false;
    std::memcpy(pin->request_id.data(),request.data(),request.size());
    return true;
}

esp_err_t Write(std::string_view line, const Budget& budget)
{
    while (!line.empty()) {
        const auto error = budget.Check();
        if (error != ESP_OK) return error;
        const int bytes = recovery_usb::Write(reinterpret_cast<const uint8_t*>(line.data()),line.size(),50);
        if (bytes < 0 || static_cast<size_t>(bytes) > line.size()) return ESP_FAIL;
        line.remove_prefix(bytes);
    }
    return ESP_OK;
}
} // namespace

esp_err_t ReceiveStorageRecoveryPlanOnOwner(const StorageRecoveryExportResult& exported,
    bool (*cancelled)(void*), void* context, int64_t deadline, StorageRecoveryVerificationPlan* output)
{
    if (!output) return ESP_ERR_INVALID_ARG;
    *output = {};
    struct ClearOnFailure {
        StorageRecoveryVerificationPlan& plan;
        bool complete=false;
        ~ClearOnFailure() { if (!complete) plan={}; }
    } clear{*output};
    if (!IsStorageServiceTask() || !exported.logical_manifest_verified || !exported.identity_available ||
        !exported.source_complete || !exported.commit_acknowledged || exported.error != ESP_OK ||
        exported.source_error != ESP_OK || exported.transfer_error != ESP_OK)
        return ESP_ERR_INVALID_STATE;
    runtime::StorageEvidenceBootContext boot;
    if (runtime::ReadStorageEvidenceBootContextOnOwner(&boot) != ESP_OK || boot.preservation_only)
        return ESP_ERR_INVALID_STATE;
    const Budget budget{cancelled,context,deadline};
    auto error = budget.Check();
    if (error != ESP_OK) return error;
    error = recovery_usb::Reserve();
    if (error != ESP_OK) return error;

    std::array<uint8_t,16> nonce;
    esp_fill_random(nonce.data(), nonce.size());
    const auto challenge = Hex(nonce);
    const auto capture = Hex(exported.capture_id);
    const auto manifest = Hex(exported.manifest_sha256);
    const auto mac = Hex(exported.mac);
    const auto elf = Hex(exported.firmware_elf_sha256);
    char text[kMaxLine];
    size_t used=0;
    const auto append = [&](std::string_view value) {
        std::memcpy(text+used,value.data(),value.size());
        used+=value.size();
    };
    append("\nWQVP1 O "sv);
    append({challenge.data(),challenge.size()});
    append(" "sv); append({capture.data(),capture.size()});
    append(" "sv); append({mac.data(),mac.size()});
    append(" "sv); append({elf.data(),elf.size()});
    append(" "sv); append({manifest.data(),manifest.size()});
    append("\n"sv);
    error = Write({text,used},budget);
    if (error != ESP_OK) return error;

    used=0;
    uint8_t announced=0,damaged_announced=0;
    for (size_t consumed=0; consumed<kMaxInput;) {
        error=budget.Check();
        if (error != ESP_OK) return error;
        uint8_t byte;
        const int read = recovery_usb::Read(&byte,1,50);
        if (read < 0 || read > 1) return ESP_FAIL;
        if (read == 0) continue;
        ++consumed;
        if (byte != '\n') {
            if (used == sizeof(text)) return ESP_ERR_INVALID_SIZE;
            text[used++] = static_cast<char>(byte);
            continue;
        }
        std::string_view line(text,used);
        used=0;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        constexpr auto prefix = "WQVP1 "sv;
        if (line.substr(0,prefix.size()) != prefix) continue;
        line.remove_prefix(prefix.size());
        if (line.size()<2+challenge.size() || line[1]!=' ' ||
            line.substr(2,challenge.size())!=std::string_view(challenge.data(),challenge.size()) ||
            (line.size()>2+challenge.size() && line[2+challenge.size()]!=' ')) continue;
        const char role=line.front();
        line.remove_prefix(2+challenge.size());
        if (role=='E') {
            if (!line.empty() || (damaged_announced?
                output->sessions!=1||output->damaged.count!=damaged_announced:
                announced==0||output->sessions!=announced)) return ESP_ERR_INVALID_RESPONSE;
        } else {
            if (line.empty()) return ESP_ERR_INVALID_RESPONSE;
            line.remove_prefix(1);
            if(role=='F'){
                if(!damaged_announced||output->damaged.count>=damaged_announced||
                   !DamagedFrame(line,&output->damaged.pins[output->damaged.count]))return ESP_ERR_INVALID_RESPONSE;
                ++output->damaged.count;
                continue;
            }
            if (role=='B'||role=='R') {
                if (announced!=0 || output->sessions!=0 || line.size()!=66 || line[1]!=' ' ||
                    line[0]<(role=='R'?'1':'2') || line[0]>'0'+runtime::kRecoveryCandidateReviewSessions)
                    return ESP_ERR_INVALID_RESPONSE;
                announced=static_cast<uint8_t>(line[0]-'0');
                output->reconstructed=role=='R';
                for (size_t i=0;i<output->candidate_manifest_sha256.size();++i) {
                    const int high=Nibble(line[2+i*2]),low=Nibble(line[3+i*2]);
                    if (high<0 || low<0) return ESP_ERR_INVALID_RESPONSE;
                    output->candidate_manifest_sha256[i]=static_cast<uint8_t>(16*high+low);
                }
                if (std::none_of(output->candidate_manifest_sha256.begin(),output->candidate_manifest_sha256.end(),
                        [](uint8_t byte){return byte!=0;})) return ESP_ERR_INVALID_RESPONSE;
                continue;
            }
            if(damaged_announced||(role!='P'&&role!='D')||(announced!=0&&output->sessions>=announced))
                return ESP_ERR_INVALID_RESPONSE;
            const bool damaged=role=='D';
            if(damaged){
                if(announced||output->sessions||line.size()<4||line[2]!=' ')return ESP_ERR_INVALID_RESPONSE;
                const int high=Nibble(line[0]),low=Nibble(line[1]);
                if(high<0||low<0||high*16+low<1||
                   high*16+low>static_cast<int>(runtime::kRecoveryDamagedSelectionMax))return ESP_ERR_INVALID_RESPONSE;
                damaged_announced=static_cast<uint8_t>(high*16+low);
                line.remove_prefix(3);
            }
            StorageRecoveryVerificationRequest request;
            if (!Decode(line,&request,damaged||output->reconstructed)) return ESP_ERR_INVALID_RESPONSE;
            if(damaged&&(exported.outbox_inspection_error!=ESP_OK||
                !exported.outbox[request.kind==RecoveryVerificationKind::kNote?1:0].damaged_frames_scanned))
                return ESP_ERR_INVALID_STATE;
            if (announced!=0 && request.kind==RecoveryVerificationKind::kNote && (!output->reconstructed||announced!=1)) return ESP_ERR_INVALID_RESPONSE;
            request.capture_id=exported.capture_id;
            request.manifest_sha256=exported.manifest_sha256;
            if (!output->Add(request)) return ESP_ERR_INVALID_RESPONSE;
            if (announced!=0||damaged_announced) continue;
        }
        append("WQVP1 A "sv); append({challenge.data(),challenge.size()}); append("\n"sv);
        error=Write({text,used},budget);
        if (error != ESP_OK) return error;
        if ((error=budget.Check()) != ESP_OK) return error;
        clear.complete=true;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_SIZE;
}
} // namespace wqn::services
