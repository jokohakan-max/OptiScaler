#pragma once

#include <cstdint>
#include <Windows.h>

namespace GTXLabFsrResidency
{
constexpr uint64_t BufferBytes = 97536ull * 1024ull;

constexpr bool NearBudget(uint64_t budget, uint64_t used)
{
    constexpr uint64_t mib = 1024ull * 1024ull;
    return budget >= 1024ull * mib && budget <= 4096ull * mib && used >= budget - 192ull * mib;
}

inline bool Enabled()
{
    static const bool enabled = []()
    {
        wchar_t optOut[8] {};
        return GetEnvironmentVariableW(L"GTXLAB_NO_FSR_PRIORITY", optOut, 8) == 0;
    }();
    return enabled;
}

// No cross-thread or cross-dispatch ticket. The previous scope is
// suspended during nested evaluations, including non-FFX ones.
class Dispatch
{
    inline static thread_local Dispatch* active = nullptr;
    Dispatch* previous;
    bool eligible = false;
    bool claimed = false;

  public:
    Dispatch() : previous(active) { active = this; }
    ~Dispatch() { active = previous; }
    Dispatch(const Dispatch&) = delete;
    Dispatch& operator=(const Dispatch&) = delete;

    static void Arm()
    {
        if (active)
            active->eligible = true;
    }

    static bool Claim()
    {
        if (!active || !active->eligible || active->claimed)
            return false;
        active->claimed = true;
        return true;
    }
};
} // namespace GTXLabFsrResidency
