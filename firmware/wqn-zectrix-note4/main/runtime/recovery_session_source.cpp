#include "runtime/recovery_session_source.h"
#include "runtime/recovery_descriptor_source.h"
#include "runtime/recovery_eligibility_source.h"
#include "device_protocol/word_edition.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include "esp_heap_caps.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "runtime/pack_stream_path_lease.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_reading = ATOMIC_FLAG_INIT;
struct Release { ~Release() { g_reading.clear(std::memory_order_release); } };
struct File {
    int fd = -1;
    ~File() { if (fd >= 0) close(fd); }
    bool Close() { const int old = fd; fd = -1; return close(old) == 0; }
};
struct Free { void operator()(uint8_t* p) const { heap_caps_free(p); } };
esp_err_t Check(const RecoverySessionSourceBudget& budget) {
    if (budget.cancelled != nullptr && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time() >= budget.deadline_us ? ESP_ERR_TIMEOUT : ESP_OK;
}
bool Same(const struct stat& a, const struct stat& b) {
    // SDK SPIFFS zeros inode/dev. Compare only metadata it actually supplies;
    // this catches some drift, not same-size/same-mtime replacement.
    return S_ISREG(a.st_mode) && S_ISREG(b.st_mode) && a.st_size == b.st_size && a.st_mtime == b.st_mtime;
}
bool Uuid(std::string_view id) {
    if (id.size() != 36) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
template<class Session>
esp_err_t Read(const char* path, size_t cap, const RecoverySessionSourceBudget& budget,
    esp_err_t (*decode)(const uint8_t*, size_t, Session*), BoundedSessionOwner<Session>* session,
    RecoverySessionSourceObservation* observation)
{
    observation->checked = true;
    const auto fail = [&](esp_err_t e) { return observation->read_error = e; };
    if (!observation->RecordPath(path)) return fail(ESP_ERR_INVALID_ARG);
    esp_err_t e = Check(budget); if (e != ESP_OK) return fail(e);
    struct stat before{};
    if (stat(path, &before) != 0) {
        observation->absent = errno == ENOENT;
        return fail(observation->absent ? ESP_ERR_NOT_FOUND : ESP_FAIL);
    }
    if (!S_ISREG(before.st_mode) || before.st_size < 0 || static_cast<uint64_t>(before.st_size) > cap)
        return fail(ESP_ERR_INVALID_SIZE);
    observation->size = static_cast<uint32_t>(before.st_size);
    e = Check(budget); if (e != ESP_OK) return fail(e);
    File file; file.fd = open(path, O_RDONLY);
    if (file.fd < 0) return fail(errno == ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL);
    struct stat opened{};
    if (fstat(file.fd, &opened) != 0 || !Same(before, opened)) return fail(ESP_FAIL);
    std::unique_ptr<uint8_t, Free> raw(static_cast<uint8_t*>(heap_caps_malloc(
        std::max<size_t>(observation->size, 1), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    if (!raw) return fail(ESP_ERR_NO_MEM);
    uint8_t scratch[512]; // VFS/flash destinations remain on the internal owner stack.
    size_t offset = 0;
    for (;;) {
        e = Check(budget); if (e != ESP_OK) return fail(e);
        const size_t want = offset < observation->size ? std::min<size_t>(sizeof(scratch), observation->size - offset) : 1;
        const ssize_t got = read(file.fd, scratch, want);
        if (got < 0) { if (errno == EINTR) continue; return fail(ESP_FAIL); }
        if (offset == observation->size) { if (got != 0) return fail(ESP_FAIL); break; }
        if (got == 0 || static_cast<size_t>(got) > want) return fail(ESP_FAIL);
        std::memcpy(raw.get() + offset, scratch, got); offset += got;
    }
    struct stat after{}, named{};
    if (fstat(file.fd, &after) != 0 || stat(path, &named) != 0 ||
        !Same(before, after) || !Same(before, named)) return fail(ESP_FAIL);
    if (!file.Close()) return fail(ESP_FAIL);
    e = Check(budget); if (e != ESP_OK) return fail(e);
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    int error = mbedtls_sha256_starts(&hash, 0);
    if (error == 0) error = mbedtls_sha256_update(&hash, raw.get(), observation->size);
    uint8_t digest[32]; // SHA destinations also stay internal during SDK calls.
    if (error == 0) error = mbedtls_sha256_finish(&hash, digest);
    mbedtls_sha256_free(&hash);
    if (error != 0) return fail(ESP_FAIL);
    std::memcpy(observation->sha256.data(), digest, sizeof(digest));
    observation->bytes_read = true; observation->read_error = ESP_OK;
    e = Check(budget); if (e != ESP_OK) return fail(e);
    BoundedSessionOwner<Session> parsed(static_cast<Session*>(heap_caps_malloc(
        sizeof(Session), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    if (!parsed) return fail(ESP_ERR_NO_MEM);
    observation->decode_error = decode(raw.get(), observation->size, parsed.get());
    e = Check(budget); if (e != ESP_OK) return fail(e);
    if (observation->decode_error == ESP_OK) *session = std::move(parsed);
    return observation->decode_error;
}
bool Corrupt(const RecoverySessionSourceObservation& primary) {
    if (primary.absent && primary.read_error == ESP_ERR_NOT_FOUND) return true;
    if (primary.read_error != ESP_OK || !primary.bytes_read) return false;
    return primary.decode_error == ESP_ERR_INVALID_VERSION || primary.decode_error == ESP_ERR_INVALID_CRC ||
        primary.decode_error == ESP_ERR_INVALID_RESPONSE || primary.decode_error == ESP_ERR_INVALID_SIZE;
}
template<class Session> bool SourceIdentity(const Session& parsed,uint8_t mode){
    return static_cast<unsigned>(parsed.remote.mode)==mode&&Uuid(storage_codec::View(parsed.remote.session_id));
}
bool SourceIdentity(const BoundedWordEligibility& parsed,uint8_t mode){
    return mode==0&&Uuid(storage_codec::View(parsed.round_id));
}
template<class Session>
esp_err_t Run(const RecoverySessionSourceRequest& request, const RecoverySessionSourceBudget& budget,
    BoundedSessionOwner<Session>* session, RecoverySessionSourceProof* proof, unsigned modes, size_t cap,
    const char* primary, const char* backup, esp_err_t (*decode)(const uint8_t*, size_t, Session*))
{
    if (session == nullptr || proof == nullptr) return ESP_ERR_INVALID_ARG;
    if (g_reading.test_and_set(std::memory_order_acquire)) return ESP_ERR_INVALID_STATE;
    Release release;
    const RecoverySessionSourceRequest retained = request;
    const RecoverySessionSourceBudget retained_budget = budget;
    *proof = {}; proof->backup = retained.backup;
    const auto fail = [&](esp_err_t e) { proof->source_bytes_decoded = false; return proof->error = e; };
    if (retained.mode >= modes || primary == nullptr || backup == nullptr || retained.expected_bytes < 16 ||
        retained.expected_bytes > cap || retained_budget.deadline_us <= 0) return fail(ESP_ERR_INVALID_ARG);
    if (!services::IsStorageServiceTask()) return fail(ESP_ERR_INVALID_STATE);
    esp_err_t e = Check(retained_budget); if (e != ESP_OK) return fail(e);
    StorageEvidenceBootContext boot;
    if (ReadStorageEvidenceBootContextOnOwner(&boot) != ESP_OK || boot.preservation_only ||
        boot.observed_generation != kStorageSchemaGeneration || !esp_spiffs_mounted("storage") ||
        HasActiveStorageTempFileLease() || HasActivePackStreamPath()) return fail(ESP_ERR_INVALID_STATE);
    if (retained.backup) {
        // The probe is independent of caller's expected size/hash/mode/SID.
        BoundedSessionOwner<Session> probe;
        e = Read(primary, cap, retained_budget, decode, &probe, &proof->primary);
        if (!Corrupt(proof->primary)) return fail(e == ESP_OK ? ESP_ERR_INVALID_STATE : e);
    }
    BoundedSessionOwner<Session> parsed;
    e = Read(retained.backup ? backup : primary, cap, retained_budget, decode, &parsed, &proof->selected);
    if (!retained.backup) proof->primary = proof->selected;
    if (e != ESP_OK) return fail(e);
    if (proof->selected.size != retained.expected_bytes || proof->selected.sha256 != retained.expected_sha256)
        return fail(ESP_ERR_INVALID_CRC);
    if (!SourceIdentity(*parsed,retained.mode))
        return fail(ESP_ERR_INVALID_STATE);
    e = Check(retained_budget); if (e != ESP_OK) return fail(e);
    *session = std::move(parsed);
    proof->source_bytes_decoded = true; return proof->error = ESP_OK;
}
} // namespace
esp_err_t ReadRecoveryWordSessionOnOwner(const RecoverySessionSourceRequest& request,
    const RecoverySessionSourceBudget& budget, BoundedWordSessionOwner* session, RecoverySessionSourceProof* proof)
{
    const auto mode = static_cast<protocol::word_study_v1::Mode>(request.mode);
    return Run(request, budget, session, proof, 7, RetainedWordSessionMaxBytes(),
        RetainedWordSessionPath(mode, false), RetainedWordSessionPath(mode, true), DecodeBoundedRetainedWordSessionBytes);
}
esp_err_t ReadRecoveryNoteSessionOnOwner(const RecoverySessionSourceRequest& request,
    const RecoverySessionSourceBudget& budget, BoundedNoteSessionOwner* session, RecoverySessionSourceProof* proof)
{
    return Run(request, budget, session, proof, 2, RetainedNoteSessionMaxBytes(),
        RetainedNoteSessionPath(false), RetainedNoteSessionPath(true), DecodeBoundedRetainedNoteSessionBytes);
}
esp_err_t ReadRecoveryWordDescriptorOnOwner(const RecoveryDescriptorSourceRequest& request,
    const RecoverySessionSourceBudget& budget,BoundedWordDescriptorOwner* output,RecoverySessionSourceProof* proof)
{
    if(!output||!proof)return ESP_ERR_INVALID_ARG;
    const auto retained=request;
    const std::string_view sid(retained.session_id.data(),36);
    const bool valid=retained.session_id[36]==0&&Uuid(sid)&&(retained.mode==0||retained.mode==5)&&retained.pin.expected_bytes>=61;
    char primary[40]="/storage/wl",backup[40]="/storage/wl";
    if(valid){
        size_t at=11;
        for(char c:sid){if(c!='-'&&at<35)primary[at]=backup[at]=c,++at;}
        std::memcpy(primary+35,".v1",4);std::memcpy(backup+35,".bak",5);
    }
    const RecoverySessionSourceRequest pin{retained.mode,retained.pin.backup,retained.pin.expected_bytes,retained.pin.expected_sha256};
    BoundedWordDescriptorOwner candidate;
    const auto error=Run(pin,budget,&candidate,proof,7,RetainedWordDescriptorMaxBytes(),
        valid?primary:nullptr,valid?backup:nullptr,DecodeBoundedWordDescriptorBytes);
    if(error!=ESP_OK)return error;
    if(storage_codec::View(candidate->remote.session_id)!=sid){
        proof->source_bytes_decoded=false;return proof->error=ESP_ERR_INVALID_STATE;
    }
    *output=std::move(candidate);return ESP_OK;
}
esp_err_t ReadRecoveryWordEligibilityOnOwner(const RecoveryEligibilitySourceRequest& request,
    const RecoverySessionSourceBudget& budget,BoundedWordEligibilityOwner* output,RecoverySessionSourceProof* proof)
{
    if(!output||!proof)return ESP_ERR_INVALID_ARG;
    const RecoveryEligibilitySourceRequest frozen=request;
    const std::string_view round(frozen.round_id.data(),36);
    const bool valid=frozen.round_id[36]==0&&Uuid(round);
    char primary[40]="/storage/we",backup[40]="/storage/we";
    if (protocol::word_edition::kJapanese) primary[9] = backup[9] = 'j';
    if(valid){
        size_t at=11;
        for(char c:round){if(c!='-'&&at<35)primary[at]=backup[at]=c,++at;}
        std::memcpy(primary+35,".v1",4);std::memcpy(backup+35,".bak",5);
    }
    const RecoverySessionSourceRequest pin{0,frozen.backup,frozen.expected_bytes,frozen.expected_sha256};
    BoundedWordEligibilityOwner candidate;
    const auto error=Run(pin,budget,&candidate,proof,1,RetainedWordEligibilityMaxBytes(),
        valid?primary:nullptr,valid?backup:nullptr,DecodeBoundedWordEligibilityBytes);
    if(error!=ESP_OK)return error;
    if(storage_codec::View(candidate->round_id)!=round){
        proof->source_bytes_decoded=false;return proof->error=ESP_ERR_INVALID_STATE;
    }
    *output=std::move(candidate);return ESP_OK;
}
} // namespace wqn::runtime
