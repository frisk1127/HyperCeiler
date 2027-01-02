/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <algorithm>
#include <cstdint>

namespace home_back_arrow {
struct MorphFrame {
    // 0.0 = stock back bubble, 1.0 = expanded bubble for previous-app icon.
    float progress = 0;
    // Legacy ease-out-quad pop-in factor (0.0 -> 1.0) for the active glyph (icon or arrow).
    float icon = 1;
};
struct Morph {
    static constexpr float duration_ms = 100.f;
    uint64_t session = 0, changed = 0;
    float from = 0, current = 0;
    bool recent = false, animating = false;
    MorphFrame sample(uint64_t gesture, bool ready, uint64_t now) {
        if (session != gesture || !gesture) {
            *this = {};
            session = gesture;
        }
        if (!gesture)
            return {};
        if (ready != recent) {
            from = current;
            recent = ready;
            changed = now;
            animating = true;
        }
        float target = recent ? 1.f : 0.f;
        if (!animating) {
            current = target;
            return {current, 1.f};
        }
        float age = float(now >= changed ? now - changed : 0);
        float t = std::clamp(age / duration_ms, 0.f, 1.f);
        current = from + (target - from) * t;
        animating = age < duration_ms;
        if (!animating)
            current = target;
        float inv = 1.f - t;
        return {current, 1.f - inv * inv};
    }
};
} // namespace home_back_arrow
