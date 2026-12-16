#pragma once

#include <cstdint>

namespace wqn::runtime {

// One current Word checkpoint per native mode. Note has one physical
// checkpoint path and can use the existing single-session review.
inline constexpr uint8_t kRecoveryCandidateReviewSessions = 7;

struct RecoveryCandidateReviewSlot {
    uint8_t count = 1;
    uint8_t index = 0;
    bool Valid() const { return count>=1 && count<=kRecoveryCandidateReviewSessions && index<count; }
};

} // namespace wqn::runtime
