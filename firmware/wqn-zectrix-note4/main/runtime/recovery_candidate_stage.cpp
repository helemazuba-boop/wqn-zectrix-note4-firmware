#include "runtime/recovery_candidate_stage.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_spiffs.h"
#include "esp_timer.h"
#include "runtime/pack_stream_path_lease.h"
#include "runtime/recovery_reconstructed_candidate.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {

constexpr const char* kPaths[]{"/storage/r08cand-a.wqc", "/storage/r08cand-b.wqc"};
constexpr uint8_t kNoSlot = 2;
uint8_t active_slot = kNoSlot;  // Accessed only under the owner guard.
RecoveryCandidateStage active_stage;
std::atomic_flag busy = ATOMIC_FLAG_INIT;

struct Release { ~Release() { busy.clear(std::memory_order_release); } };

struct File {
    int fd = -1;
    ~File() { if (fd >= 0) close(fd); }
    bool Close() {
        const int retained = fd;
        fd = -1;
        return close(retained) == 0;
    }
};

struct Scratch {
    const char* path;
    File file;
    bool created = false;
    ~Scratch() {
        if (file.fd >= 0) (void)file.Close();
        if (created) (void)unlink(path);
    }
};

struct Sha {
    mbedtls_sha256_context context;
    Sha() { mbedtls_sha256_init(&context); }
    ~Sha() { mbedtls_sha256_free(&context); }
};

esp_err_t Check(const RecoveryCandidateBudget& budget)
{
    if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time() < budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t Admit(const RecoveryCandidateBudget& budget)
{
    if (!services::IsStorageServiceTask() || !esp_spiffs_mounted("storage") ||
        HasActiveStorageTempFileLease() || HasActivePackStreamPath()) return ESP_ERR_INVALID_STATE;
    auto error = Check(budget);
    if (error != ESP_OK) return error;
    StorageEvidenceBootContext boot;
    error = ReadStorageEvidenceBootContextOnOwner(&boot);
    if (error != ESP_OK) return error;
    return !boot.preservation_only && boot.observed_generation == kStorageSchemaGeneration
        ? Check(budget) : ESP_ERR_INVALID_STATE;
}

template<size_t N>
bool Nonzero(const std::array<uint8_t,N>& bytes)
{
    return std::any_of(bytes.begin(), bytes.end(), [](uint8_t value) { return value != 0; });
}

bool SameFile(const struct stat& value, uint32_t expected_bytes)
{
    return S_ISREG(value.st_mode) && value.st_size >= 0 &&
        static_cast<uint64_t>(value.st_size) == expected_bytes;
}

esp_err_t CheckSpool(const char* path, uint32_t bytes, const std::array<uint8_t,32>& expected,
    const RecoveryCandidateBudget& budget, RecoveryCandidateReceiver* decoder = nullptr,
    RecoveryCandidateWireSink copy = nullptr, void* context = nullptr)
{
    auto error = Check(budget);
    if (error != ESP_OK) return error;
    File file;
    file.fd = open(path, O_RDONLY);
    if (file.fd < 0) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    struct stat opened{};
    if (fstat(file.fd, &opened) != 0 || !SameFile(opened, bytes)) return ESP_ERR_INVALID_SIZE;

    Sha hash;
    if (mbedtls_sha256_starts(&hash.context, 0) != 0) return ESP_FAIL;
    uint8_t buffer[512];
    size_t offset = 0;
    for (;;) {
        if ((error = Check(budget)) != ESP_OK) return error;
        const size_t want = offset < bytes ? std::min(sizeof(buffer), size_t(bytes-offset)) : 1;
        const ssize_t got = read(file.fd, buffer, want);
        if (got < 0 && errno == EINTR) continue;
        if (offset == bytes && got == 0) break;
        if (got <= 0 || static_cast<size_t>(got) > want || offset == bytes) return ESP_FAIL;
        if (mbedtls_sha256_update(&hash.context, buffer, got) != 0) return ESP_FAIL;
        if (decoder && (error = decoder->Feed(buffer, static_cast<size_t>(got))) != ESP_OK) return error;
        if (copy && (error = copy(buffer, static_cast<size_t>(got), context)) != ESP_OK) return error;
        offset += static_cast<size_t>(got);
    }
    struct stat closed{}, named{};
    if (fstat(file.fd, &closed) != 0 || stat(path, &named) != 0 ||
        !SameFile(closed, bytes) || !SameFile(named, bytes) ||
        opened.st_mtime != closed.st_mtime || opened.st_mtime != named.st_mtime) return ESP_FAIL;
    if (!file.Close()) return ESP_FAIL;

    std::array<uint8_t,32> digest;
    if (mbedtls_sha256_finish(&hash.context, digest.data()) != 0) return ESP_FAIL;
    if (digest != expected) return ESP_ERR_INVALID_CRC;
    return Check(budget);
}

esp_err_t RemoveScratch(const char* path)
{
    struct stat observed{};
    if (stat(path, &observed) != 0) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    if (!S_ISREG(observed.st_mode)) return ESP_ERR_INVALID_STATE;
    return unlink(path) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t Capacity(uint32_t bytes)
{
    size_t total = 0, used = 0;
    const auto error = esp_spiffs_info("storage", &total, &used);
    if (error != ESP_OK) return error;
    if (used > total || bytes > total-used) return ESP_ERR_NO_MEM;
    // Reported free bytes are an upper bound. Index pages and fragmentation
    // can still cause ENOSPC, which preserves the active slot.
    return ESP_OK;
}

esp_err_t ReadInput(const RecoveryCandidateInput& input, const RecoveryCandidateBudget& budget,
    uint8_t* bytes, size_t wanted, size_t* got)
{
    auto error = Check(budget);
    if (error != ESP_OK) return error;
    *got = 0;
    error = input.read(bytes, wanted, got, input.context);
    if (error != ESP_OK) return error;
    if (*got == 0 || *got > wanted) return ESP_ERR_INVALID_RESPONSE;
    return Check(budget);
}

esp_err_t Store(int fd, Sha& hash, const uint8_t* bytes, size_t remaining,
    const RecoveryCandidateBudget& budget)
{
    if (mbedtls_sha256_update(&hash.context, bytes, remaining) != 0) return ESP_FAIL;
    while (remaining != 0) {
        const auto error = Check(budget);
        if (error != ESP_OK) return error;
        const ssize_t wrote = write(fd, bytes, remaining);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote < 0 && errno == ENOSPC) return ESP_ERR_NO_MEM;
        if (wrote <= 0 || static_cast<size_t>(wrote) > remaining) return ESP_FAIL;
        bytes += wrote;
        remaining -= static_cast<size_t>(wrote);
    }
    return ESP_OK;
}

const RecoveryCandidateSink kValidateOnly{
    [](const RecoveryCandidateFile&, void*) { return ESP_OK; },
    [](const uint8_t*, size_t, void*) { return ESP_OK; },
    [](void*) { return ESP_OK; },
    [](void*) { return ESP_OK; },
    [](void*) {},
    nullptr
};

} // namespace

esp_err_t StageRecoveryCandidateOnOwner(const StorageEvidenceIdentity& source_input,
    const std::array<uint8_t,32>& manifest_input, const RecoveryCandidateIdentity& candidate_input,
    const RecoveryCandidateInput& input_spec, const RecoveryCandidateBudget& input_budget,
    RecoveryCandidateStage* output)
{
    if (!output) return ESP_ERR_INVALID_ARG;
    if (busy.test_and_set(std::memory_order_acquire)) return ESP_ERR_INVALID_STATE;
    Release release;
    const auto input = input_spec;
    const auto budget = input_budget;
    RecoveryCandidateStage staged;
    staged.source = source_input;
    staged.source_manifest_sha256 = manifest_input;
    staged.candidate = candidate_input;
    staged.wire_bytes = input.wire_bytes;
    if (!input.read || !input.finish || !Nonzero(staged.source_manifest_sha256) ||
        !Nonzero(staged.source.capture_id) || staged.source.mac != staged.candidate.mac ||
        staged.source.firmware_elf_sha256 != staged.candidate.firmware_elf_sha256 ||
        input.wire_bytes < kRecoveryCandidateMinWireBytes || input.wire_bytes > kRecoveryCandidateMaxWireBytes)
        return ESP_ERR_INVALID_ARG;
    auto error = Admit(budget);
    if (error != ESP_OK) return error;
    StorageRepairIntent repair;
    error = ReadStorageRepairIntent(&repair);
    if (error != ESP_OK) return error;
    if (repair.status.phase != StorageRepairPhase::kNone) return ESP_ERR_INVALID_STATE;
    RecoveryCandidateReceiver receiver;
    error = receiver.Begin(staged.candidate, kValidateOnly, budget);
    if (error != ESP_OK) return error;

    const uint8_t slot = active_slot == 0 ? 1 : 0;
    // With no repair in progress, reclaim only inactive slots and retain the
    // previous accepted spool until a new one has passed readback.
    if ((error = Check(budget)) != ESP_OK) return error;
    if ((error = RemoveScratch(kPaths[slot])) != ESP_OK) return error;
    if (active_slot == kNoSlot) {
        if ((error = Check(budget)) != ESP_OK) return error;
        if ((error = RemoveScratch(kPaths[1])) != ESP_OK) return error;
    }
    if ((error = Capacity(input.wire_bytes)) != ESP_OK) return error;
    uint8_t buffer[512];
    size_t offset = 0;
    while (offset < kRecoveryCandidateHeaderBytes) {
        size_t got;
        error = ReadInput(input, budget, buffer+offset, kRecoveryCandidateHeaderBytes-offset, &got);
        if (error != ESP_OK) return error;
        offset += got;
    }
    error = receiver.Feed(buffer, offset);
    if (error != ESP_OK) return error;
    if (receiver.expected_wire_bytes() != input.wire_bytes) return ESP_ERR_INVALID_SIZE;
    if (receiver.result().reconstructed && !input.recheck_sources) return ESP_ERR_INVALID_ARG;

    Scratch scratch{kPaths[slot], {}};
    if ((error = Check(budget)) != ESP_OK) return error;
    scratch.file.fd = open(scratch.path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (scratch.file.fd < 0) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    scratch.created = true;

    Sha hash;
    if (mbedtls_sha256_starts(&hash.context, 0) != 0) return ESP_FAIL;
    if ((error = Store(scratch.file.fd, hash, buffer, offset, budget)) != ESP_OK) return error;
    while (offset < input.wire_bytes) {
        size_t got;
        error = ReadInput(input, budget, buffer, std::min(sizeof(buffer), size_t(input.wire_bytes-offset)), &got);
        if (error != ESP_OK) return error;
        if ((error = receiver.Feed(buffer, got)) != ESP_OK) return error;
        if ((error = Store(scratch.file.fd, hash, buffer, got, budget)) != ESP_OK) return error;
        offset += got;
    }
    if ((error = Check(budget)) != ESP_OK) return error;
    if ((error = input.finish(input.context)) != ESP_OK) return error;
    if ((error = receiver.Finish()) != ESP_OK) return error;
    if (fsync(scratch.file.fd) != 0 || !scratch.file.Close()) return ESP_FAIL;
    if (mbedtls_sha256_finish(&hash.context, staged.wire_sha256.data()) != 0) return ESP_FAIL;
    if (receiver.result().reconstructed) {
        {
            RecoveryReconstructedCandidateReader local(staged.candidate.domain,budget);
            const auto sink=local.Sink();
            RecoveryCandidateReceiver decoded;
            if ((error=decoded.Begin(staged.candidate,sink,budget))!=ESP_OK ||
                (error=CheckSpool(scratch.path,staged.wire_bytes,staged.wire_sha256,budget,&decoded))!=ESP_OK ||
                (error=decoded.Finish())!=ESP_OK || !decoded.result().reconstructed)
                return error==ESP_OK?ESP_ERR_INVALID_RESPONSE:error;
            staged.source_observations=local.observations();
            staged.source_pins=local.pins();
        }
        if ((error=input.recheck_sources(input.context))!=ESP_OK ||
            (error=Check(budget))!=ESP_OK) return error;
    } else {
        error = CheckSpool(scratch.path, staged.wire_bytes, staged.wire_sha256, budget);
        if (error != ESP_OK) return error;
    }

    const uint8_t previous = active_slot;
    staged.transfer = receiver.result();
    staged.staged = true;
    active_stage = staged;
    active_slot = slot;
    scratch.created = false;
    *output = staged;
    // Previous staged bytes are replaceable work files. If cleanup fails, the
    // inactive slot can be reclaimed by a subsequent confirmed transfer.
    if (previous != kNoSlot) (void)RemoveScratch(kPaths[previous]);
    return ESP_OK;
}

static esp_err_t Recheck(const RecoveryCandidateStage& requested,
    const RecoveryCandidateBudget& requested_budget, const RecoveryCandidateSink* scratch_reader,
    RecoveryCandidateWireSink copy, void* context)
{
    if (busy.test_and_set(std::memory_order_acquire)) return ESP_ERR_INVALID_STATE;
    Release release;
    const auto budget = requested_budget;
    auto error = Admit(budget);
    if (error != ESP_OK) return error;
    if (active_slot == kNoSlot || !requested.staged ||
        requested.source.capture_id != active_stage.source.capture_id ||
        requested.source.mac != active_stage.source.mac ||
        requested.source.firmware_elf_sha256 != active_stage.source.firmware_elf_sha256 ||
        requested.source_manifest_sha256 != active_stage.source_manifest_sha256 ||
        requested.candidate.nonce != active_stage.candidate.nonce ||
        requested.candidate.mac != active_stage.candidate.mac ||
        requested.candidate.firmware_elf_sha256 != active_stage.candidate.firmware_elf_sha256 ||
        requested.candidate.manifest_sha256 != active_stage.candidate.manifest_sha256 ||
        requested.candidate.domain != active_stage.candidate.domain ||
        requested.wire_bytes != active_stage.wire_bytes ||
        requested.wire_sha256 != active_stage.wire_sha256 ||
        requested.transfer.error != ESP_OK || !requested.transfer.transport_complete ||
        requested.transfer.bytes != active_stage.transfer.bytes ||
        requested.transfer.files != active_stage.transfer.files ||
        requested.transfer.reconstructed != active_stage.transfer.reconstructed ||
        requested.source_observations != active_stage.source_observations ||
        requested.source_pins != active_stage.source_pins) return ESP_ERR_INVALID_STATE;
    const char* path = kPaths[active_slot];
    if (!scratch_reader) return CheckSpool(path, active_stage.wire_bytes, active_stage.wire_sha256, budget,
        nullptr, copy, context);
    RecoveryCandidateReceiver decoder;
    error = decoder.Begin(active_stage.candidate,*scratch_reader,budget);
    if (error != ESP_OK) return error;
    error = CheckSpool(path,active_stage.wire_bytes,active_stage.wire_sha256,budget,&decoder);
    return error == ESP_OK ? decoder.Finish() : error;
}

esp_err_t RecheckRecoveryCandidateStageOnOwner(const RecoveryCandidateStage& requested,
    const RecoveryCandidateBudget& budget, const RecoveryCandidateSink* scratch_reader)
{
    return Recheck(requested,budget,scratch_reader,nullptr,nullptr);
}

esp_err_t CopyRecoveryCandidateWireOnOwner(const RecoveryCandidateStage& requested,
    const RecoveryCandidateBudget& budget, RecoveryCandidateWireSink copy, void* context)
{
    if (!copy) return ESP_ERR_INVALID_ARG;
    return Recheck(requested,budget,nullptr,copy,context);
}

} // namespace wqn::runtime
