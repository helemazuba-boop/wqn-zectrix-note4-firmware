#include "services/storage_recovery_candidate.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "esp_random.h"
#include "esp_timer.h"
#include "recovery_usb.h"
#include "runtime/recovery_candidate_stage.h"
#include "services/storage_service.h"

namespace wqn::services {
namespace {
using namespace std::literals;
constexpr size_t kBlockBytes = 192;
constexpr int64_t kIdleUs = 60LL * 1000000;

template<size_t N>
std::array<char,2*N+1> Hex(const std::array<uint8_t,N>& bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::array<char,2*N+1> encoded{};
    for (size_t i = 0; i < N; ++i) {
        encoded[2*i] = digits[bytes[i] >> 4];
        encoded[2*i+1] = digits[bytes[i] & 15];
    }
    return encoded;
}

int Nibble(char c)
{
    if (c >= '0' && c <= '9') return c-'0';
    if (c >= 'a' && c <= 'f') return c-'a'+10;
    return -1;
}

bool HexBytes(std::string_view encoded, uint8_t* bytes, size_t count)
{
    if (encoded.size() != 2*count) return false;
    for (size_t i = 0; i < count; ++i) {
        const int a = Nibble(encoded[2*i]), b = Nibble(encoded[2*i+1]);
        if (a < 0 || b < 0) return false;
        bytes[i] = (a << 4) | b;
    }
    return true;
}

bool HexOffset(std::string_view text, uint32_t* value)
{
    std::array<uint8_t,4> bytes;
    if (!HexBytes(text, bytes.data(), bytes.size())) return false;
    *value = (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
        (uint32_t(bytes[2]) << 8) | bytes[3];
    return true;
}

struct Transfer {
    runtime::RecoveryCandidateBudget budget;
    std::array<char,33> challenge;
    uint32_t total = 0, delivered = 0;
    size_t used = 0, available = 0;
    char line[512];
    uint8_t block[kBlockBytes];
    const StorageRecoveryExportResult* exported;

    esp_err_t Check(int64_t deadline) const {
        if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
        return esp_timer_get_time() < deadline ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    int64_t IoDeadline() const {
        return std::min(budget.deadline_us, esp_timer_get_time()+kIdleUs);
    }
    esp_err_t Write(std::string_view text) const {
        const int64_t deadline = IoDeadline();
        while (!text.empty()) {
            const auto error = Check(deadline);
            if (error != ESP_OK) return error;
            const int count = recovery_usb::Write(reinterpret_cast<const uint8_t*>(text.data()),text.size(),50);
            if (count < 0 || static_cast<size_t>(count) > text.size()) return ESP_FAIL;
            text.remove_prefix(count);
        }
        return ESP_OK;
    }
    esp_err_t ReadLine(std::string_view* text, int64_t deadline) {
        size_t length = 0;
        while (true) {
            const auto error = Check(deadline);
            if (error != ESP_OK) return error;
            uint8_t value;
            const int count = recovery_usb::Read(&value,1,50);
            if (count < 0 || count > 1) return ESP_FAIL;
            if (count == 0) continue;
            if (value == '\n') {
                *text = {line,length};
                if (!text->empty() && text->back() == '\r') text->remove_suffix(1);
                return ESP_OK;
            }
            if (length == sizeof(line)) return ESP_ERR_INVALID_SIZE;
            line[length++] = static_cast<char>(value);
        }
    }
    esp_err_t Ack() const {
        char reply[56];
        std::snprintf(reply,sizeof(reply),"WQCS1 A %s %08lx\n",challenge.data(),static_cast<unsigned long>(delivered));
        return Write(reply);
    }
    esp_err_t Read(uint8_t* out, size_t capacity, size_t* count) {
        if (used == available) {
            auto error = Ack();
            if (error != ESP_OK) return error;
            std::string_view data;
            if ((error = ReadLine(&data,IoDeadline())) != ESP_OK) return error;
            constexpr auto prefix = "WQCS1 D "sv;
            if (data.substr(0,prefix.size()) != prefix) return ESP_ERR_INVALID_RESPONSE;
            data.remove_prefix(prefix.size());
            if (data.size() < 11 || data[8] != ' ') return ESP_ERR_INVALID_RESPONSE;
            uint32_t offset;
            if (!HexOffset(data.substr(0,8),&offset) || offset != delivered) return ESP_ERR_INVALID_RESPONSE;
            const auto payload = data.substr(9);
            available = payload.size()/2;
            if (available > sizeof(block) || available > total-delivered ||
                !HexBytes(payload,block,available)) return ESP_ERR_INVALID_RESPONSE;
            used = 0;
        }
        *count = std::min(capacity,available-used);
        std::memcpy(out,block+used,*count);
        used += *count;
        delivered += static_cast<uint32_t>(*count);
        return ESP_OK;
    }
    esp_err_t Finish() {
        if (delivered != total || used != available) return ESP_ERR_INVALID_SIZE;
        auto error = Ack();
        if (error != ESP_OK) return error;
        std::string_view end;
        if ((error = ReadLine(&end,IoDeadline())) != ESP_OK) return error;
        constexpr auto prefix = "WQCS1 E "sv;
        if (end.substr(0,prefix.size()) != prefix || end.substr(prefix.size()) != challenge.data())
            return ESP_ERR_INVALID_RESPONSE;
        return Check(budget.deadline_us);
    }
};

esp_err_t ReadRequest(Transfer* transfer, runtime::RecoveryCandidateIdentity* identity)
{
    const auto deadline = transfer->IoDeadline();
    for (size_t consumed = 0; consumed < 8192;) {
        std::string_view text;
        const auto error = transfer->ReadLine(&text,deadline);
        if (error != ESP_OK) return error;
        consumed += text.size()+1;
        constexpr auto prefix = "WQCS1 P "sv;
        if (text.substr(0,prefix.size()) != prefix) continue;
        text.remove_prefix(prefix.size());
        constexpr size_t size = 32;
        if (text.size() <= size || text[size] != ' ' ||
            text.substr(0,size) != transfer->challenge.data()) continue;
        text.remove_prefix(size+1);
        if (text.size() != 75 || text[1] != ' ' || text[10] != ' ' ||
            (text[0] != 'W' && text[0] != 'N') ||
            !HexOffset(text.substr(2,8),&transfer->total) ||
            !HexBytes(text.substr(11),identity->manifest_sha256.data(),identity->manifest_sha256.size()))
            return ESP_ERR_INVALID_RESPONSE;
        identity->domain = text[0] == 'W' ? runtime::RecoveryCandidateDomain::kWord :
            runtime::RecoveryCandidateDomain::kNote;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_SIZE;
}
} // namespace

esp_err_t ReceiveStorageRecoveryCandidateOnOwner(const StorageRecoveryExportResult& exported,
    bool (*cancelled)(void*), void* context, int64_t deadline,
    runtime::RecoveryCandidateStage* staged, StorageRecoveryCandidateSummary* summary)
{
    if (!staged || !summary) return ESP_ERR_INVALID_ARG;
    *summary = {};
    if (!IsStorageServiceTask()) return ESP_ERR_INVALID_STATE;
    auto error = RecheckStorageRecoveryExportOnOwner(exported,cancelled,context,deadline);
    if (error != ESP_OK) return error;
    if ((error = recovery_usb::Reserve()) != ESP_OK) return error;

    const runtime::StorageEvidenceIdentity source{exported.capture_id,exported.mac,exported.firmware_elf_sha256};
    runtime::RecoveryCandidateIdentity identity;
    esp_fill_random(identity.nonce.data(), identity.nonce.size());
    identity.mac = source.mac;
    identity.firmware_elf_sha256 = source.firmware_elf_sha256;
    Transfer transfer{{deadline,cancelled,context},Hex(identity.nonce),0,0,0,0,{},{},&exported};
    char reply[224];
    std::snprintf(reply,sizeof(reply),"\nWQCS1 O %s %s %s %s %s\n",transfer.challenge.data(),
        Hex(source.capture_id).data(),Hex(source.mac).data(),Hex(source.firmware_elf_sha256).data(),
        Hex(exported.manifest_sha256).data());
    if ((error = transfer.Write(reply)) != ESP_OK) return error;
    error = ReadRequest(&transfer,&identity);
    if (error == ESP_OK) {
        const runtime::RecoveryCandidateInput input{transfer.total,
            [](uint8_t* bytes,size_t limit,size_t* count,void* ctx) {
                return static_cast<Transfer*>(ctx)->Read(bytes,limit,count);
            },
            [](void* ctx) { return static_cast<Transfer*>(ctx)->Finish(); }, &transfer,
            [](void* ctx) {
                const auto& current=*static_cast<const Transfer*>(ctx);
                return RecheckStorageRecoveryExportOnOwner(*current.exported,
                    current.budget.cancelled,current.budget.context,current.budget.deadline_us);
            }};
        error = runtime::StageRecoveryCandidateOnOwner(source,exported.manifest_sha256,identity,
            input,transfer.budget,staged);
    }
    if (error != ESP_OK) {
        std::snprintf(reply,sizeof(reply),"WQCS1 F %s %08lx\n",transfer.challenge.data(),static_cast<unsigned long>(error));
        (void)transfer.Write(reply);
        return error;
    }
    summary->wire_bytes = staged->wire_bytes;
    summary->files = staged->transfer.files;
    summary->staged = true;
    summary->source_observations = staged->source_observations;
    std::snprintf(reply,sizeof(reply),"WQCS1 S %s %s\n",transfer.challenge.data(),Hex(staged->wire_sha256).data());
    summary->status_sent = transfer.Write(reply) == ESP_OK;
    return ESP_OK;
}

} // namespace wqn::services
