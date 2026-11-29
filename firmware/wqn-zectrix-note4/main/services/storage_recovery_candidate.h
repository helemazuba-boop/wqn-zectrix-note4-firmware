#pragma once

#include "services/storage_recovery_export.h"

namespace wqn::runtime { struct RecoveryCandidateStage; }

namespace wqn::services {

struct StorageRecoveryCandidateSummary {
    uint32_t wire_bytes = 0;
    uint16_t files = 0;
    bool staged = false;
    bool status_sent = false;
    uint16_t source_observations = 0;
};

// Run on StorageService after a freshly presented device confirmation. The
// returned spool receipt is untrusted staging for a later independent review.
esp_err_t ReceiveStorageRecoveryCandidateOnOwner(const StorageRecoveryExportResult&,
    bool (*cancelled)(void*), void* context, int64_t deadline_us,
    runtime::RecoveryCandidateStage*, StorageRecoveryCandidateSummary*);

} // namespace wqn::services
