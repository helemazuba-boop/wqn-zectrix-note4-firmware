#pragma once

#include <cstdint>

namespace device_ui_internal {

enum class NavigationMotionPhase { kIdle, kWaiting, kVisible };

struct NavigationMotion {
    uint32_t focus_seq = 0;
    uint8_t selected = 0;
    NavigationMotionPhase phase = NavigationMotionPhase::kIdle;
    int64_t due_ms = 0;
    bool panel_fault = false;

    void Cancel() { phase = NavigationMotionPhase::kIdle; }

    void Presented(uint32_t sequence, uint8_t index, int64_t now_ms, int64_t debounce_ms)
    {
        if (sequence == 0 || phase == NavigationMotionPhase::kVisible ||
            (phase == NavigationMotionPhase::kWaiting && now_ms >= due_ms)) Cancel();
        if (sequence == 0) panel_fault = false;
        if (!panel_fault && sequence != 0 && sequence != focus_seq) {
            selected = index;
            phase = NavigationMotionPhase::kWaiting;
            due_ms = now_ms + debounce_ms;
        }
        focus_seq = sequence;
    }

    bool Due(int64_t now_ms) const
    {
        return phase != NavigationMotionPhase::kIdle && now_ms >= due_ms;
    }

    void Shown()
    {
        phase = NavigationMotionPhase::kVisible;
        due_ms = 0;  // Restore on the next idle owner pass, after checking foreground work.
    }
};

}  // namespace device_ui_internal
