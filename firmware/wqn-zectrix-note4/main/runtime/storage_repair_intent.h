#pragma once

#include <array>
#include <cstdint>

#include "esp_err.h"

namespace wqn::runtime {

enum class StorageRepairPhase : uint8_t {
    kNone = 0,
    kAuthorized = 1,
    kPublishing = 2,
    kPublished = 3,
    kRollingBack = 4,
    kRestored = 5,
    kUnreadable = 255,
};

struct StorageRepairStatus {
    StorageRepairPhase phase = StorageRepairPhase::kNone;
    uint8_t targets = 0;
    uint8_t published = 0;
    uint8_t restored = 0;
};

struct StorageRepairIntent {
    StorageRepairStatus status;
    std::array<uint8_t, 16> repair_id{};
    std::array<uint8_t, 16> storage_reset_id{};
    std::array<uint8_t, 32> source_manifest_sha256{};
    // Binds this authorization to the exact ordered targets and before/after
    // bytes, candidate material, verification proof and rollback material.
    std::array<uint8_t, 32> install_plan_sha256{};
    // Digest of the most recently verified prefix (rollback in reverse order).
    // A persisted digest still requires independent readback on re-entry.
    std::array<uint8_t, 32> readback_sha256{};
};

// Metadata only. A valid factory-reset intent or an absent intent returns
// kNone. Unknown, unreadable or conflicting records fail closed.
esp_err_t ReadStorageRepairIntent(StorageRepairIntent* intent);

// Only the recovery storage owner may record a separately confirmed write
// plan (expected == nullptr) or advance its durable checkpoint. Publication
// requires kPublishing to be persisted first. Advance each target only after
// its write, sync and readback. A failed NVS call may have persisted the update.
// Reset and repair use mutually exclusive records in the existing boot key so
// that a reset-only firmware refuses the repair blob. Terminal records remain
// present until a separate verified finalization.
esp_err_t RecordStorageRepairProgressOnOwner(
    const StorageRepairIntent* expected, const StorageRepairIntent& next);

// Only after the runtime has verified every terminal file against this exact
// intent. A stale or unfinished record must never release the startup hold.
esp_err_t ClearVerifiedStorageRepairOnOwner(const StorageRepairIntent& expected);

}  // namespace wqn::runtime
