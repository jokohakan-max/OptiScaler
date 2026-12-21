#pragma once
#include <cmath>
#include <cstdint>

namespace GTXLabReplayGuard
{
// A full clean application window backed by a currently expensive FSR
// restart. The two timing sources describe overlapping work. Never add them.
struct Window
{
    std::uint64_t now, ready, start, gpu;
    unsigned count;
    double baseline, game, opti, maxGame, maxOpti;

    bool Severe() const
    {
        if (!ready || start < ready || now < start || now - ready > 22000 || now - start < 5000 ||
            now - start >= 6000 || gpu <= start || gpu > now || now - gpu > 3500 || count < 32)
            return false;
        if (!std::isfinite(baseline) || !std::isfinite(game) || !std::isfinite(opti) ||
            !std::isfinite(maxGame) || !std::isfinite(maxOpti) || baseline < 10.0 || baseline > 110.0 ||
            game < 95.0 || opti < 95.0 || game < 1.55 * baseline || opti < 1.55 * baseline)
            return false;
        // Exclude isolated hitches, clock disagreement and partial bins.
        const double duration = static_cast<double>(now - start);
        return maxGame >= game && maxOpti >= opti && maxGame < 200.0 && maxOpti < 200.0 &&
               maxGame <= 1.55 * game && maxOpti <= 1.55 * opti && std::abs(game - opti) <= 0.08 * game &&
               std::abs(game * count - duration) <= 0.10 * duration &&
               std::abs(opti * count - duration) <= 0.10 * duration;
    }
};

struct Request
{
    std::uint64_t issued = 0, epoch = 0, evidence = 0;

    bool Fresh(std::uint64_t now, std::uint64_t currentEpoch, std::uint64_t currentEvidence) const
    {
        return issued && now >= issued && now - issued < 250 && epoch == currentEpoch &&
               evidence && currentEvidence >= evidence && currentEvidence <= now &&
               now - currentEvidence <= 3500;
    }
};
} // namespace GTXLabReplayGuard

