#pragma once

#include "runtime/recovery_candidate.h"
#include "runtime/recovery_reconstructed_sources.h"
#include "runtime/storage_evidence.h"

namespace wqn::runtime {

struct RecoveryCandidateInput {
    uint32_t wire_bytes = 0;
    // These callbacks run synchronously on the storage owner. Return between
    // reads on cancellation/deadline. EOF before wire_bytes is an error.
    esp_err_t (*read)(uint8_t*, size_t capacity, size_t* received, void*) = nullptr;
    esp_err_t (*finish)(void*) = nullptr;
    void* context = nullptr;
    // Recheck the complete logical export after WQC2 source verification,
    // before installing the new staging receipt over the previous one.
    esp_err_t (*recheck_sources)(void*) = nullptr;
};

struct RecoveryCandidateStage {
    StorageEvidenceIdentity source;
    std::array<uint8_t,32> source_manifest_sha256{};
    RecoveryCandidateIdentity candidate;
    RecoveryCandidateResult transfer;
    uint32_t wire_bytes = 0;
    std::array<uint8_t,32> wire_sha256{};
    // This receipt is valid only in the current recovery boot and for the
    // current spool. It authorizes a byte recheck, never installation.
    bool staged = false;
    uint16_t source_observations = 0;
    RecoveryReconstructedSourcePins source_pins{};
};

esp_err_t StageRecoveryCandidateOnOwner(const StorageEvidenceIdentity&,
    const std::array<uint8_t,32>& source_manifest_sha256, const RecoveryCandidateIdentity&,
    const RecoveryCandidateInput&, const RecoveryCandidateBudget&, RecoveryCandidateStage*);

// Optionally decode each staged file in sequence. The sink must keep its
// work discardable until this function returns ESP_OK. It cannot mutate
// storage or perform network/repair effects. Seal runs after checked close,
// whole-spool SHA and the native WQC1 trailer.
esp_err_t RecheckRecoveryCandidateStageOnOwner(const RecoveryCandidateStage&,
    const RecoveryCandidateBudget&, const RecoveryCandidateSink* scratch_reader = nullptr);

// Stream exact wire bytes into a disposable owner-only sink. No caller may
// publish its output until the complete staged SHA passes.
using RecoveryCandidateWireSink = esp_err_t (*)(const uint8_t*,size_t,void*);
esp_err_t CopyRecoveryCandidateWireOnOwner(const RecoveryCandidateStage&,
    const RecoveryCandidateBudget&, RecoveryCandidateWireSink, void*);

} // namespace wqn::runtime
