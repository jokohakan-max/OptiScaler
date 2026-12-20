#pragma once
#include <cstdint>

namespace GTXLabQueue
{
// Only attempt late starts with a real GPU backlog. Never base a delay on
// generated output cadence or on a single slow frame.
struct Policy
{
    uint64_t previous = 0, stamp = 0, resume = 0;
    unsigned consecutive = 0, misses = 0, attempts = 0;
    double reference = 0;

    bool Try(uint64_t serial, uint64_t now, bool deep, double ms)
    {
        const bool next = serial == previous + 1 && now >= stamp && now - stamp <= 160;
        previous = serial;
        stamp = now;
        if (!next || !deep || now < resume || !(ms >= 55 && ms < 130))
        {
            consecutive = 0;
            reference = 0;
            return false;
        }
        if (++consecutive <= 3)
        {
            reference += ms / 3;
            return false;
        }
        if (ms > reference * 1.08)
        {
            Pause(now);
            return false;
        }
        // Requalify after every short change. At most one per four probes.
        consecutive = 0;
        reference = 0;
        return true;
    }

    void Pause(uint64_t now)
    {
        resume = now + 30000;
        consecutive = misses = attempts = 0;
        reference = 0;
    }

    bool Observe(uint64_t now, bool cleared, double elapsed)
    {
        ++attempts;
        misses = cleared ? 0 : misses + 1;
        if (misses >= 3 || attempts >= 12 || !(elapsed >= 0 && elapsed < 4))
        {
            Pause(now);
            return true;
        }
        return false;
    }
};
}
