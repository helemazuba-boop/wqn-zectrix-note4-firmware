#pragma once
#include <array>
#include <cstring>
#include <string_view>
#include "runtime/bounded_session.h"

namespace wqn::runtime {
struct RecoverySessionSourceRequest {
    uint8_t mode = 0;
    bool backup = false;
    uint32_t expected_bytes = 0;
    std::array<uint8_t, 32> expected_sha256{};
};
struct RecoverySessionSourceBudget {
    int64_t deadline_us = 0;
    bool (*cancelled)(void*) = nullptr;
    void* context = nullptr;
};
struct RecoverySessionSourceObservation {
    bool checked = false, absent = false, bytes_read = false;
    uint32_t size = 0;
    std::array<char,32> basename{};
    std::array<uint8_t, 32> sha256{};
    esp_err_t read_error = ESP_FAIL, decode_error = ESP_FAIL;

    bool RecordPath(std::string_view path) {
        constexpr std::string_view mount="/storage/";
        if(path.substr(0,mount.size())!=mount)return false;
        const auto name=path.substr(mount.size());
        if(name.empty()||name.size()>=basename.size())return false;
        basename={};
        std::memcpy(basename.data(),name.data(),name.size());
        return true;
    }
};
struct RecoverySessionSourceProof {
    esp_err_t error = ESP_FAIL;
    bool source_bytes_decoded = false;
    bool backup = false;
    RecoverySessionSourceObservation primary, selected;
};

// Boot recovery/current schema/mounted storage/no active leases/sole storage
// owner, within caller's whole transaction. Reads only the native fixed paths;
// never opens .tmp, repairs, migrates, reconciles or mutates caches. An explicit
// backup request still independently checks primary first: only initial proven
// absence or fully read known corrupt/old format permits backup. I/O, cap,
// future/reserved/noncanonical data and valid primary all hold the request.
// Copies request/budget. Deadline/cancel is cooperative around VFS/codec/SHA,
// not preemption. Each file uses checked PSRAM allocations for raw bytes and
// a fixed native session object; its decoder and canonical comparator allocate
// no strings/vectors. NO_MEM retains sources and the previous output owner.
// Output session is unchanged on failure. Recursive calls leave proof untouched;
// always require ESP_OK AND source_bytes_decoded before consuming outputs.
// Proof covers actual read bytes, not authentication or an atomic freeze (SDK
// SPIFFS has no inode identity). Recheck after networking. Pack/default-deck,
// actor/NVS/native replay/receipt checks and installation authority are separate.
esp_err_t ReadRecoveryWordSessionOnOwner(const RecoverySessionSourceRequest& request,
    const RecoverySessionSourceBudget& budget, BoundedWordSessionOwner* session,
    RecoverySessionSourceProof* proof);
esp_err_t ReadRecoveryNoteSessionOnOwner(const RecoverySessionSourceRequest& request,
    const RecoverySessionSourceBudget& budget, BoundedNoteSessionOwner* session,
    RecoverySessionSourceProof* proof);
} // namespace wqn::runtime
