#pragma once

#include <atomic>
#include <cstdint>

namespace GTXLabFramePolicy
{
// Only a backend transition invalidates a trained recovery window. No
// feature pointer, descriptor or SDK object is shared with the presenter.
inline std::atomic<unsigned> backend { 0 };
inline std::atomic<unsigned> generation { 0 };

inline void Publish(unsigned kind)
{
    if (backend.load(std::memory_order_relaxed) == kind)
        return;
    const auto old = backend.exchange(kind, std::memory_order_relaxed);
    if (old && old != kind)
        generation.fetch_add(1, std::memory_order_release);
}

struct Cadence
{
    unsigned warm = 0, phase = 0;

    bool Measure(bool direct)
    {
        if (!direct)
        {
            warm = phase = 0;
            return true;
        }
        if (warm < 16)
        {
            ++warm;
            return true;
        }
        // Avoid consistently sampling a single frame parity or ring slot.
        phase = (phase + 1) % 7;
        return phase == 1 || phase == 4;
    }
};

inline bool FixedStage(unsigned interpolations)
{
    return interpolations >= 3 && interpolations <= 5;
}
} // namespace GTXLabFramePolicy
