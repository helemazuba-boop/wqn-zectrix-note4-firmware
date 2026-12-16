#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
#include "runtime/recovery_journal_roles.h"

namespace wqn::runtime {

// Logical Word/Note files and selected typed NVS values, never a Flash/NVS image.
// All numeric fields in the wire format use little endian, without C padding.
constexpr size_t kStorageEvidenceMaxEntities = 512;
constexpr size_t kStorageEvidenceMaxFrameBytes = 523;
constexpr uint64_t kStorageEvidenceMaxFileBytes = 16U * 1024U * 1024U;
constexpr uint64_t kStorageEvidenceMaxTotalBytes = 32U * 1024U * 1024U;
constexpr size_t kStorageEvidenceMaxNvsBytes = 64U * 1024U;

struct StorageEvidenceIdentity {
    std::array<uint8_t, 16> capture_id{};
    std::array<uint8_t, 6> mac{};
    std::array<uint8_t, 32> firmware_elf_sha256{};
};

struct StorageEvidenceSink {
    // Called synchronously on the internal-stack storage owner. Must copy or
    // consume the bytes before return; must not reenter any storage API.
    esp_err_t (*emit)(const uint8_t*, size_t, void*) = nullptr;
    void* context = nullptr;
    bool (*cancelled)(void*) = nullptr;
    void* cancel_context = nullptr;
    // Cooperative absolute deadline: checked between reads/frames. It cannot
    // bound a VFS/NVS call or a blocking sink. Transport must enforce its budget.
    int64_t deadline_us = 0;
    // On a complete logical source, publish the device-computed manifest
    // digest before emitting the final frame which solicits the USB commit.
    esp_err_t (*expect_manifest)(const std::array<uint8_t,32>&, void*) = nullptr;
};

enum class StorageEvidenceFilePresence : uint8_t { kUnknown, kAbsent, kPresent };
struct StorageEvidenceFilePin {
    std::array<uint8_t,32> sha256{};
    uint32_t bytes = 0;
    StorageEvidenceFilePresence presence = StorageEvidenceFilePresence::kUnknown;
};
using StorageEvidenceOutboxPins = std::array<std::array<StorageEvidenceFilePin,kRecoveryJournalCopies>,2>;
struct StorageEvidenceOutboxStatus {
    std::array<uint32_t,kRecoveryJournalCopies> bytes{};
    std::array<RecoveryJournalCopyState,kRecoveryJournalCopies> states{};
    bool archive_matches = false;
    bool held = false;
    bool damaged_frames_scanned = false;
    uint32_t intact_observation_frames = 0;
};
using StorageEvidenceOutboxStatuses = std::array<StorageEvidenceOutboxStatus,2>;
struct StorageEvidenceSummary {
    esp_err_t error = ESP_FAIL;
    uint32_t frames = 0;
    uint32_t entities = 0;
    uint64_t data_bytes = 0;
    bool capture_complete = false;  // Not transport ACK, identity or repair authority.
    std::array<uint8_t, 32> transcript_sha256{};
    std::array<uint8_t, 32> manifest_sha256{}; // Canonical logical manifest, only for a complete source.
    StorageEvidenceOutboxPins outbox_pins;
};

// Compare native diagnosis of every fixed role with the exact pins retained
// by the device's fully ACKed logical capture. No repair or mutation.
esp_err_t VerifyStorageEvidenceOutboxOnOwner(const StorageEvidenceOutboxPins&,
    bool (*cancelled)(void*), void* context, int64_t deadline_us, StorageEvidenceOutboxStatuses*);

struct StorageEvidenceBootContext {
    esp_err_t error = ESP_FAIL;
    uint32_t observed_generation = 0;
    bool preservation_only = false;  // Pre-NVS boot: raw export/restart only.
};

// One-way publication at EnterStorageRecoveryMode, which never resumes business
// startup. Does no I/O and creates no task. A second publication is rejected.
esp_err_t EnterStorageEvidenceBootRecovery(esp_err_t error, uint32_t observed_generation);

// Pre-NVS manual preservation does not inspect/reset/mount source storage.
esp_err_t EnterStorageEvidenceBootPreservation(esp_err_t reason = ESP_OK);

// Copies the one-way boot publication only on the storage owner. No I/O.
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* context);

// Scalar admission check only. True also while the one-way boot publication
// is in progress; it grants no access to storage or recovery credentials.
bool IsStorageEvidenceBootModeActive();

// Caller must already own ONE StorageService transaction for the ENTIRE call.
// Rejects normal business mode, unmounted SPIFFS and active stream/temp leases.
// Never mounts, initializes, migrates, repairs, writes, erases or reads keys
// outside the explicit allowlist. Reads and rehashes all retained source bytes.
// The supplied identity is only a claim; receiver must pin it independently.
// No serial/UI/network trigger is installed by this API.
esp_err_t CaptureStorageEvidenceOnOwner(const StorageEvidenceIdentity& identity,
    const StorageEvidenceSink& sink, StorageEvidenceSummary* summary);

// Repeat exactly the complete logical capture against trusted receipt pins.
// Retains no file payload and emits no USB frames. Same owner/budget rules.
esp_err_t RecheckStorageEvidenceOnOwner(const StorageEvidenceIdentity&,
    const std::array<uint8_t,32>& transcript_sha256,const std::array<uint8_t,32>& manifest_sha256,
    bool (*cancelled)(void*),void* context,int64_t deadline_us);

}  // namespace wqn::runtime
