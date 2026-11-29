#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace wqn {

enum class Gray16TestMode : uint8_t {
    kFullFive,
    kFullSingle,
    kFullHold,
    kLocalSingle,
    kMonoDither,
};

inline constexpr std::array kGray16TestModeNames{
    "Full Gray16", "Full Single Pass", "Full RAM / Hold Outside",
    "Local Single Pass", "Monochrome Dither",
};

inline constexpr int kGray16TestX = 184;
inline constexpr int kGray16TestY = 128;
inline constexpr int kGray16TestWidth = 32;
inline constexpr int kGray16TestHeight = 24;
inline constexpr std::array<uint8_t, 4> kGray16TestLevels{0, 5, 10, 15};

constexpr size_t Gray16TestTile(int x, int y)
{
    return static_cast<size_t>((y >= kGray16TestHeight / 2 ? 2 : 0) +
                               (x >= kGray16TestWidth / 2 ? 1 : 0));
}

// The caller owns the panel and its display sleep lease. The current mono
// framebuffer contains the presented test card with a white test window.
esp_err_t RunGray16Test(Gray16TestMode mode, uint32_t run_id,
                       bool (*may_continue)());

}  // namespace wqn
