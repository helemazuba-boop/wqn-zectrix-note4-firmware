#include "runtime/recovery_candidate.h"
#include "runtime/recovery_reconstructed_sources.h"
#include <algorithm>
#include <cstring>
#include "esp_timer.h"

namespace wqn::runtime {
static_assert(sizeof(RecoveryCandidateReceiver) < 1024, "Keep candidate framing off large task stacks");
namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint64_t U64(const uint8_t* p) {
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) n |= uint64_t(p[i]) << (8*i);
    return n;
}
template<size_t N> bool Nonzero(const std::array<uint8_t, N>& bytes) {
    return std::any_of(bytes.begin(), bytes.end(), [](uint8_t n) { return n != 0; });
}
struct Entry {
    bool& entered;
    explicit Entry(bool& value) : entered(value) { entered = true; }
    ~Entry() { entered = false; }
};
}
RecoveryCandidateReceiver::RecoveryCandidateReceiver() {
    mbedtls_sha256_init(&transcript_); mbedtls_sha256_init(&file_hash_);
}
RecoveryCandidateReceiver::~RecoveryCandidateReceiver() {
    Abort(); mbedtls_sha256_free(&transcript_); mbedtls_sha256_free(&file_hash_);
}
esp_err_t RecoveryCandidateReceiver::Check() const {
    if (budget_.cancelled != nullptr && budget_.cancelled(budget_.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time() >= budget_.deadline_us ? ESP_ERR_TIMEOUT : ESP_OK;
}
esp_err_t RecoveryCandidateReceiver::Fail(esp_err_t error) {
    phase_ = Phase::kFailed; result_.error = error; result_.transport_complete = false;
    if (abort_pending_) { abort_pending_ = false; sink_.abort(sink_.context); }
    return error;
}
void RecoveryCandidateReceiver::Abort(esp_err_t error) {
    if (entered_ || phase_ == Phase::kIdle || phase_ == Phase::kComplete || phase_ == Phase::kFailed) return;
    Entry guard(entered_); Fail(error == ESP_OK ? ESP_FAIL : error);
}
esp_err_t RecoveryCandidateReceiver::Begin(const RecoveryCandidateIdentity& identity,
    const RecoveryCandidateSink& sink, const RecoveryCandidateBudget& budget)
{
    if (entered_) return ESP_ERR_INVALID_STATE;
    Abort(); Entry guard(entered_);
    result_ = {}; expected_ = identity; sink_ = sink; budget_ = budget;
    used_ = 0; declared_files_ = 0; declared_bytes_ = file_received_ = 0;
    abort_pending_ = false; phase_ = Phase::kIdle;
    if (!Nonzero(identity.nonce) || !Nonzero(identity.mac) || (identity.mac[0] & 1) != 0 ||
        !Nonzero(identity.firmware_elf_sha256) || !Nonzero(identity.manifest_sha256) ||
        (identity.domain != RecoveryCandidateDomain::kWord && identity.domain != RecoveryCandidateDomain::kNote) ||
        !sink.begin || !sink.data || !sink.end || !sink.seal || !sink.abort)
        return Fail(ESP_ERR_INVALID_ARG);
    abort_pending_ = true;
    esp_err_t error = Check();
    if (error != ESP_OK) return Fail(error);
    if (mbedtls_sha256_starts(&transcript_, 0) != 0) return Fail(ESP_FAIL);
    phase_ = Phase::kHeader; return result_.error = ESP_OK;
}
esp_err_t RecoveryCandidateReceiver::Header() {
    const uint8_t* p = scratch_.data();
    result_.reconstructed = std::memcmp(p,"WQC2",4)==0;
    if ((!result_.reconstructed && std::memcmp(p, "WQC1", 4) != 0) ||
        std::memcmp(p+4, expected_.nonce.data(), 16) != 0 ||
        std::memcmp(p+20, expected_.mac.data(), 6) != 0 ||
        std::memcmp(p+26, expected_.firmware_elf_sha256.data(), 32) != 0 ||
        p[58] != static_cast<uint8_t>(expected_.domain) ||
        std::memcmp(p+69, expected_.manifest_sha256.data(), 32) != 0)
        return Fail(ESP_ERR_INVALID_RESPONSE);
    declared_files_ = U16(p+59); declared_bytes_ = U64(p+61);
    const uint16_t fixed_files = result_.reconstructed ? 4 : 3;
    if (declared_files_ <= fixed_files || declared_files_ > fixed_files+kRecoveryCandidateMaxCheckpoints ||
        declared_bytes_ < declared_files_ || declared_bytes_ > kRecoveryCandidateMaxTotalBytes)
        return Fail(ESP_ERR_INVALID_SIZE);
    phase_ = Phase::kFile; return ESP_OK;
}
esp_err_t RecoveryCandidateReceiver::File() {
    const uint8_t* p = scratch_.data();
    const uint16_t index = result_.files;
    const uint16_t journal = result_.reconstructed ? 3 : 2;
    const uint16_t slot = index <= journal ? 0 : index-journal-1;
    const auto role = index >= journal
        ? (index == journal ? RecoveryCandidateRole::kJournal : RecoveryCandidateRole::kCheckpoint)
        : (index == 2 ? RecoveryCandidateRole::kSources : static_cast<RecoveryCandidateRole>(index+1));
    if (std::memcmp(p, "WQCF", 4) != 0 || U16(p+4) != index || p[6] != static_cast<uint8_t>(role) || U16(p+7) != slot)
        return Fail(ESP_ERR_INVALID_RESPONSE);
    file_ = {}; file_.role = role; file_.checkpoint = slot; file_.bytes = U64(p+9);
    std::copy(p+17, p+49, file_.sha256.begin()); file_received_ = 0;
    uint64_t maximum = kRecoveryCandidateMaxFileBytes;
    if (role == RecoveryCandidateRole::kSources) maximum = kRecoveryReconstructedSourcesMaxBytes;
    if (role == RecoveryCandidateRole::kJournal) maximum = 4U*1024U*1024U;
    if (role == RecoveryCandidateRole::kCheckpoint)
        maximum = (expected_.domain == RecoveryCandidateDomain::kWord ? 96U : 128U)*1024U+16U;
    if (file_.bytes == 0 || file_.bytes > maximum || file_.bytes > declared_bytes_-result_.bytes)
        return Fail(ESP_ERR_INVALID_SIZE);
    if (role == RecoveryCandidateRole::kManifest && file_.sha256 != expected_.manifest_sha256)
        return Fail(ESP_ERR_INVALID_RESPONSE);
    if (mbedtls_sha256_starts(&file_hash_, 0) != 0) return Fail(ESP_FAIL);
    const esp_err_t error = sink_.begin(file_, sink_.context);
    if (error != ESP_OK) return Fail(error);
    phase_ = Phase::kData; return ESP_OK;
}
esp_err_t RecoveryCandidateReceiver::EndFile() {
    std::array<uint8_t, 32> hash{};
    if (mbedtls_sha256_finish(&file_hash_, hash.data()) != 0) return Fail(ESP_FAIL);
    if (hash != file_.sha256) return Fail(ESP_ERR_INVALID_RESPONSE);
    esp_err_t error = Check(); if (error != ESP_OK) return Fail(error);
    error = sink_.end(sink_.context); if (error != ESP_OK) return Fail(error);
    ++result_.files;
    if (result_.files == declared_files_) {
        if (result_.bytes != declared_bytes_) return Fail(ESP_ERR_INVALID_SIZE);
        phase_ = Phase::kTrailer;
    } else phase_ = Phase::kFile;
    return ESP_OK;
}
esp_err_t RecoveryCandidateReceiver::Feed(const uint8_t* data, size_t size) {
    if (entered_ || phase_ == Phase::kIdle || phase_ == Phase::kComplete || phase_ == Phase::kFailed)
        return ESP_ERR_INVALID_STATE;
    Entry guard(entered_);
    if (data == nullptr && size != 0) return Fail(ESP_ERR_INVALID_ARG);
    esp_err_t error = Check(); if (error != ESP_OK) return Fail(error);
    while (size != 0) {
        error = Check(); if (error != ESP_OK) return Fail(error);
        if (phase_ == Phase::kReceived) return Fail(ESP_ERR_INVALID_SIZE);
        if (phase_ == Phase::kData) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(std::min<size_t>(size, 512), file_.bytes-file_received_));
            if (mbedtls_sha256_update(&transcript_, data, n) != 0 || mbedtls_sha256_update(&file_hash_, data, n) != 0)
                return Fail(ESP_FAIL);
            error = sink_.data(data, n, sink_.context); if (error != ESP_OK) return Fail(error);
            file_received_ += n; result_.bytes += n; data += n; size -= n;
            if (file_received_ == file_.bytes) { error = EndFile(); if (error != ESP_OK) return error; }
        } else {
            const size_t target = phase_ == Phase::kHeader ? kRecoveryCandidateHeaderBytes :
                phase_ == Phase::kFile ? kRecoveryCandidateFileHeaderBytes : kRecoveryCandidateTrailerBytes;
            const size_t n = std::min(size, target-used_);
            if (phase_ != Phase::kTrailer && mbedtls_sha256_update(&transcript_, data, n) != 0) return Fail(ESP_FAIL);
            std::memcpy(scratch_.data()+used_, data, n); used_ += n; data += n; size -= n;
            if (used_ == target) {
                used_ = 0;
                if (phase_ == Phase::kHeader) error = Header();
                else if (phase_ == Phase::kFile) error = File();
                else {
                    std::array<uint8_t, 32> digest{};
                    if (mbedtls_sha256_finish(&transcript_, digest.data()) != 0) return Fail(ESP_FAIL);
                    if (std::memcmp(scratch_.data(), "WQCE", 4) != 0 || std::memcmp(scratch_.data()+4, digest.data(), 32) != 0)
                        return Fail(ESP_ERR_INVALID_RESPONSE);
                    phase_ = Phase::kReceived;
                }
                if (error != ESP_OK) return error;
            }
        }
    }
    error = Check(); return error == ESP_OK ? ESP_OK : Fail(error);
}
esp_err_t RecoveryCandidateReceiver::Finish() {
    if (entered_ || phase_ == Phase::kIdle || phase_ == Phase::kComplete || phase_ == Phase::kFailed)
        return ESP_ERR_INVALID_STATE;
    Entry guard(entered_);
    esp_err_t error = Check(); if (error != ESP_OK) return Fail(error);
    if (phase_ != Phase::kReceived) return Fail(ESP_ERR_INVALID_SIZE);
    error = sink_.seal(sink_.context); if (error != ESP_OK) return Fail(error);
    error = Check(); if (error != ESP_OK) return Fail(error);
    phase_ = Phase::kComplete; abort_pending_ = false;
    result_.transport_complete = true; return result_.error = ESP_OK;
}
} // namespace wqn::runtime
