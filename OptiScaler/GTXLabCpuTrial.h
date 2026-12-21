#pragma once
#include <chrono>
#include <cstdint>

// A process-local experiment. Only consider an existing eligible, pending
// direct marker. Never wait for the GPU, replace a XeLL call or change a cap.
namespace GTXLabCpuTrial
{
using Clock = std::chrono::steady_clock;

struct Totals
{
    unsigned controls = 0, tests = 0, stopped = 0;
    double controlMs = 0.0, testMs = 0.0, timerMs = 0.0;
    unsigned controlReadings = 0, testReadings = 0;
    double controlCpuMs = 0.0, testCpuMs = 0.0;
};

struct Policy
{
    uint32_t previous = 0;
    unsigned stable = 0, qualified = 0;
    bool disabled = false;
    Clock::time_point finished {};

    bool Candidate(uint32_t id, bool eligible, Clock::time_point now)
    {
        if (disabled)
            return false;
        if (!eligible || !id || !previous || id != previous + 1u || now < finished ||
            now - finished > std::chrono::milliseconds(65))
            stable = 0;
        previous = eligible ? id : 0;
        return stable >= 8;
    }

    // 0 means unmeasured, 1 is the original path, 2 tests a CPU yield.
    unsigned Choose(bool pending, bool foreground)
    {
        return pending && foreground ? 1u + (++qualified % 2u == 0) : 0u;
    }

    void Finish(Totals& stats, unsigned group, double timer, double sdk, bool success, Clock::time_point now)
    {
        finished = now;
        if (!previous || !success || !(sdk >= 20.0 && sdk < 80.0))
            stable = 0;
        else if (stable < 8)
            ++stable;
        if (!group)
            return;
        if (!success || !(sdk >= 0.0 && sdk < 150.0) ||
            (group == 2 && (!(timer > 0.0 && timer < 3.5) || sdk < 8.0)))
        {
            ++stats.stopped;
            disabled = true;
            return;
        }
        if (group == 1)
        {
            ++stats.controls;
            stats.controlMs += sdk;
        }
        else
        {
            ++stats.tests;
            stats.timerMs += timer;
            stats.testMs += sdk + timer;
        }
    }
};

inline bool Enabled()
{
    static const bool enabled = [] {
        wchar_t option[2] {};
        return GetEnvironmentVariableW(L"GTXLAB_XELL_CPU_TEST", option, 2) == 1 && option[0] == L'1';
    }();
    return enabled;
}

inline bool Foreground()
{
    DWORD pid = 0;
    const auto window = GetForegroundWindow();
    return window && GetWindowThreadProcessId(window, &pid) && pid == GetCurrentProcessId();
}

// A negative return permanently retires this experiment on the calling
// thread. The SDK call that follows always runs, even on a timer error.
inline double YieldCpu()
{
    const auto start = Clock::now();
    constexpr DWORD highResolution = 0x00000002;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!timer)
        return -1.0;
    LARGE_INTEGER due {};
    due.QuadPart = -20000;
    const bool woke = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
                      WaitForSingleObject(timer, 3) == WAIT_OBJECT_0;
    CloseHandle(timer);
    return woke ? std::chrono::duration<double, std::milli>(Clock::now() - start).count() : -1.0;
}
} // namespace GTXLabCpuTrial
