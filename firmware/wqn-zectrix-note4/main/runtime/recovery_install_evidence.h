#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

#include "esp_err.h"
#include "runtime/recovery_candidate_scope.h"

namespace wqn::runtime {

// LE16 source observation index, disposition/ACK flags, binary observation UUID.
constexpr size_t kRecoveryInstallEvidenceRowBytes = 19;
using RecoveryInstallEvidenceRow = std::array<uint8_t,kRecoveryInstallEvidenceRowBytes>;

struct RecoveryEvidenceRowsDeleter {
    void operator()(RecoveryInstallEvidenceRow*) const;
};

class RecoveryInstallEvidence {
public:
    esp_err_t BeginSession(uint8_t slot, size_t source_records);
    esp_err_t Append(uint16_t fact_index, uint8_t state, bool ack, std::string_view observation_id = {});
    bool Complete(uint8_t expected_sessions) const;

    uint16_t source_records() const { return source_records_; }
    uint16_t count(uint8_t slot) const { return counts_[slot]; }
    size_t size() const { return size_; }
    const uint8_t* data() const { return reinterpret_cast<const uint8_t*>(rows_.get()); }
private:
    std::unique_ptr<RecoveryInstallEvidenceRow[],RecoveryEvidenceRowsDeleter> rows_;
    std::array<uint16_t,kRecoveryCandidateReviewSessions> counts_{};
    uint16_t source_records_ = 0;
    uint16_t size_ = 0;
    uint8_t sessions_ = 0;
};

struct RecoveryInstallDisposition {
    uint16_t fact_index = 0;
    uint8_t state = 0;
    bool append_ack = false;
    std::array<char,36> observation_id{};
};
bool DecodeRecoveryInstallDisposition(const RecoveryInstallEvidenceRow&, RecoveryInstallDisposition*);

}  // namespace wqn::runtime
