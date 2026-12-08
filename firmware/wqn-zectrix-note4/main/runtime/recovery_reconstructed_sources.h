#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "runtime/recovery_journal_roles.h"

namespace wqn::runtime {

class RecoveryJournal;
struct RecoverySessionSourceBudget;

// WQDS1, domain byte, selected observation count LE16, then seven fixed
// source pins (byte size LE32 / SHA-256). 0xffffffff + zero SHA means absent.
// Final rows, in candidate observation order, identify a published copy and a
// LE16 frame index. No path, time, receipt status or authority comes from this index.
constexpr size_t kRecoveryReconstructedSourceCount = 7;
constexpr size_t kRecoveryReconstructedSourceHeaderBytes = 8 + kRecoveryReconstructedSourceCount*36;
constexpr size_t kRecoveryReconstructedLocationBytes = 3;
constexpr size_t kRecoveryReconstructedSourcesMaxBytes = kRecoveryReconstructedSourceHeaderBytes + 16448*3;

struct RecoveryReconstructedSourcePin {
    uint32_t bytes = UINT32_MAX;
    std::array<uint8_t,32> sha256{};
    bool operator==(const RecoveryReconstructedSourcePin& other) const {
        return bytes==other.bytes && sha256==other.sha256;
    }
};
using RecoveryReconstructedSourcePins =
    std::array<RecoveryReconstructedSourcePin,kRecoveryReconstructedSourceCount>;

esp_err_t DecodeRecoveryReconstructedSourceHeader(const uint8_t*,size_t bytes,RecoveryJournalDomain,
    RecoveryReconstructedSourcePins*,uint16_t* observations);
const char* RecoveryReconstructedSourcePath(RecoveryJournalDomain,size_t index);

esp_err_t VerifyRecoveryReconstructedSourcesOnOwner(const RecoveryJournal&,
    const std::array<RecoveryReconstructedSourcePin,kRecoveryReconstructedSourceCount>&,
    const uint8_t* locations, size_t observations, const RecoverySessionSourceBudget&);

} // namespace wqn::runtime
