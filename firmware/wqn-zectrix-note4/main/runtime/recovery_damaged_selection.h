#pragma once

#include <array>
#include "runtime/recovery_journal_roles.h"

namespace wqn::runtime {
constexpr size_t kRecoveryDamagedSelectionMax = 16;
struct RecoveryDamagedObservationPin {
    RecoveryJournalCopyRole role = RecoveryJournalCopyRole::kPrimary;
    uint32_t offset = 0;
    uint64_t sequence = 0;
    std::array<char,65> request_id{};
    std::array<char,37> receipt_id{};
    std::array<uint8_t,32> sha256{};
};
struct RecoveryDamagedJournalSelection {
    std::array<RecoveryDamagedObservationPin,kRecoveryDamagedSelectionMax> pins{};
    uint8_t count=0;
};
} // namespace wqn::runtime
