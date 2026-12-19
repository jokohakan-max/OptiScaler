#pragma once
#include <atomic>
#include <cmath>
#include <cstdint>

namespace GTXLabRestart
{
// One process-local timestamp, no resource references or extra GPU queries.
// Only the current FFX feature publishes. Invalidate it before changing keys.
inline std::atomic<std::uint64_t> corroborated { 0 };

struct Reference
{
    std::uintptr_t device = 0;
    unsigned width = 0, height = 0, targetWidth = 0, targetHeight = 0;
    unsigned model = 0, preset = 0, support = 0;
    std::uint64_t trained = 0;
    double baseline = 0.0;

    bool Matches(const Reference& next, std::uint64_t now) const
    {
        return trained && now >= trained && now - trained <= 55000 && baseline > 0.0 && device &&
               device == next.device && width && height && targetWidth && targetHeight &&
               width == next.width && height == next.height && targetWidth == next.targetWidth &&
               targetHeight == next.targetHeight && model == next.model && preset == next.preset &&
               support == next.support;
    }
};

inline bool Echo(double priorGap, double raw, double present, double other)
{
    // The game's input clock can report a load one submission later.
    // Require both fresh clocks and a match within 250 microseconds.
    return priorGap >= 250.0 && priorGap < 60000.0 && raw >= 250.0 &&
           std::abs(raw - priorGap) <= 0.25 && present >= 1.0 && present < 250.0 &&
           other >= 1.0 && other < 250.0 && std::abs(other - present) <= 2.0;
}

inline bool Severe(std::uint64_t now, std::uint64_t ready, std::uint64_t start, std::uint64_t evidence,
                   unsigned samples, unsigned slow, double game, double opti, double reference,
                   std::uint64_t over)
{
    return ready && start >= ready && now >= ready && now - ready <= 15000 &&
           evidence > ready && evidence <= now && now - evidence <= 3500 && samples >= 32 &&
           slow * 4 >= samples * 3 && over >= 192ull * 1024 * 1024 &&
           game >= 100.0 && opti >= 100.0 && game >= 1.70 * reference && opti >= 1.70 * reference;
}
} // namespace GTXLabRestart
