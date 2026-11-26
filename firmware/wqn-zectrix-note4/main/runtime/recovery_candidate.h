#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "mbedtls/sha256.h"

namespace wqn::runtime {
constexpr uint16_t kRecoveryCandidateMaxCheckpoints = 512;
constexpr uint64_t kRecoveryCandidateMaxFileBytes = 8U * 1024U * 1024U;
constexpr uint64_t kRecoveryCandidateMaxTotalBytes = 32U * 1024U * 1024U;
constexpr size_t kRecoveryCandidateHeaderBytes = 101;
constexpr size_t kRecoveryCandidateFileHeaderBytes = 49;
constexpr size_t kRecoveryCandidateTrailerBytes = 36;
constexpr size_t kRecoveryCandidateMinWireBytes = kRecoveryCandidateHeaderBytes +
    4*(kRecoveryCandidateFileHeaderBytes+1) + kRecoveryCandidateTrailerBytes;
constexpr size_t kRecoveryCandidateMaxWireBytes = kRecoveryCandidateMaxTotalBytes + kRecoveryCandidateHeaderBytes +
    (4+kRecoveryCandidateMaxCheckpoints)*kRecoveryCandidateFileHeaderBytes + kRecoveryCandidateTrailerBytes;
enum class RecoveryCandidateDomain : uint8_t { kWord = 1, kNote = 2 };
enum class RecoveryCandidateRole : uint8_t { kManifest = 1, kProof = 2, kJournal = 3, kCheckpoint = 4, kSources = 5 };

struct RecoveryCandidateIdentity {
    // The coordinator supplies a fresh device nonce, actual station MAC and
    // running app ELF identity. A host-selected manifest pin is an integrity
    // claim only; it is never source authenticity or installation authority.
    std::array<uint8_t, 16> nonce{};
    std::array<uint8_t, 6> mac{};
    std::array<uint8_t, 32> firmware_elf_sha256{}, manifest_sha256{};
    RecoveryCandidateDomain domain = RecoveryCandidateDomain::kWord;
};
struct RecoveryCandidateFile {
    RecoveryCandidateRole role = RecoveryCandidateRole::kManifest;
    uint16_t checkpoint = 0; // Zero for other roles. Never a filesystem path.
    uint64_t bytes = 0;
    std::array<uint8_t, 32> sha256{};
};
struct RecoveryCandidateSink {
    // Synchronous single-owner callbacks. Copy/consume data before return.
    // Use separate untrusted staging, never original storage or repair ACKs.
    // Hash/transport success does not validate native replay, source, NVS,
    // scope, packs or online receipts. That verifier must run independently.
    esp_err_t (*begin)(const RecoveryCandidateFile&, void*) = nullptr;
    esp_err_t (*data)(const uint8_t*, size_t, void*) = nullptr;
    esp_err_t (*end)(void*) = nullptr;
    esp_err_t (*seal)(void*) = nullptr; // Untrusted staging complete only.
    void (*abort)(void*) = nullptr; // Discard/quarantine partial staging once.
    void* context = nullptr;
};
struct RecoveryCandidateBudget {
    int64_t deadline_us = 0; // Absolute, cooperative around callbacks/hashing.
    bool (*cancelled)(void*) = nullptr;
    void* context = nullptr;
};
struct RecoveryCandidateResult {
    esp_err_t error = ESP_FAIL;
    uint16_t files = 0;
    uint64_t bytes = 0;
    bool transport_complete = false; // Never installation/repair permission.
    bool reconstructed = false;
};

// WQC1 binary stream: identity header, ordered role/size/SHA file headers and
// exact payloads, then WQCE transcript SHA. All integers little endian, no C
// padding, names, arbitrary paths or deserialization of host native objects.
// Header (101): magic4, nonce16, MAC6, ELF32, domain1, file_count2,
// total_payload_bytes8, manifest_SHA32. File header (49): WQCF4, ordinal2,
// role1, checkpoint2, payload_bytes8, SHA32. Trailer (36): WQCE4, SHA32
// over every preceding header/payload byte. Order: manifest, proof, journal,
// checkpoint[0..N). WQC2 inserts an exact source index after proof for the
// all-copies-damaged path. The header size and challenge binding are unchanged.
// Limits match native candidate files, total <=32 MiB.
// Fixed scratch space <1 KiB, no dynamic allocation or storage/USB side effects.
// One coordinator owns this object. Reentrant callbacks cannot reset/consume it.
// Feed accepts fragmented bytes; Finish explicitly closes the framed input.
// Extra bytes in any Feed before Finish abort. The caller must not silently
// drop bytes already read beyond the trailer. No task-safe shared ownership.
class RecoveryCandidateReceiver {
public:
    RecoveryCandidateReceiver();
    ~RecoveryCandidateReceiver();
    RecoveryCandidateReceiver(const RecoveryCandidateReceiver&) = delete;
    RecoveryCandidateReceiver& operator=(const RecoveryCandidateReceiver&) = delete;
    esp_err_t Begin(const RecoveryCandidateIdentity&, const RecoveryCandidateSink&, const RecoveryCandidateBudget&);
    esp_err_t Feed(const uint8_t*, size_t);
    esp_err_t Finish();
    void Abort(esp_err_t error = ESP_FAIL);
    size_t expected_wire_bytes() const {
        return declared_files_ ? kRecoveryCandidateHeaderBytes + declared_files_*kRecoveryCandidateFileHeaderBytes +
            declared_bytes_ + kRecoveryCandidateTrailerBytes : 0;
    }
    const RecoveryCandidateResult& result() const { return result_; }
private:
    enum class Phase : uint8_t { kIdle, kHeader, kFile, kData, kTrailer, kReceived, kComplete, kFailed };
    esp_err_t Check() const;
    esp_err_t Fail(esp_err_t);
    esp_err_t Header();
    esp_err_t File();
    esp_err_t EndFile();
    Phase phase_ = Phase::kIdle;
    bool entered_ = false, abort_pending_ = false;
    RecoveryCandidateIdentity expected_;
    RecoveryCandidateSink sink_;
    RecoveryCandidateBudget budget_;
    RecoveryCandidateResult result_;
    RecoveryCandidateFile file_;
    mbedtls_sha256_context transcript_, file_hash_;
    std::array<uint8_t, kRecoveryCandidateHeaderBytes> scratch_{};
    size_t used_ = 0;
    uint16_t declared_files_ = 0;
    uint64_t declared_bytes_ = 0, file_received_ = 0;
};
} // namespace wqn::runtime
