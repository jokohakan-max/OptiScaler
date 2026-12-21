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
    unsigned stable = 0;
    bool disabled = false;
    Clock::time_point finished {};
    unsigned pairs = 0;
    double controlWall = 0, testWall = 0, controlCycles = 0, testCycles = 0;
    bool haveControl = false;
    double pairWall = 0, pairCycles = 0;
    unsigned delayUs = 1000;
    unsigned safetyStop = 0;
    unsigned mode = 0;
    bool highMode = false;

    // A change of multiplier/context must discard the open pair and learning.
    void SelectMode(unsigned interpolations)
    {
        if (mode == interpolations) return;
        mode = interpolations;
        highMode = mode == 4 || mode == 5;
        previous = 0;
        finished = {};
        ResetSeries();
        pairs = 0;
        controlWall = testWall = controlCycles = testCycles = 0;
        delayUs = 1000;
    }

    double MinimumSdkMs() const { return highMode ? 8.0 : 20.0; }

    void ResetSeries()
    {
        stable = 0;
        haveControl = false;
    }

    // A fresh local control is mandatory. Learn only from valid pairs.
    // Compare timer-inclusive wall time and cycles, never just SDK time.
    void Feedback(Totals& stats, unsigned group, double wall, double cycles, bool valid)
    {
        if (!group || disabled)
            return;
        if (!valid || !(cycles > 0.0) || !(wall > 0.0 && wall < 80.0))
            safetyStop = 1;
        else if (group == 1)
        {
            if (wall < MinimumSdkMs())
            {
                ResetSeries();
                return;
            }
            pairWall = wall;
            pairCycles = cycles;
            haveControl = true;
            return;
        }
        else if (group == 2)
        {
            haveControl = false;
            // High-MFG tests must stop early if a single trial adds a large
            // delay. This cannot prove user-facing latency, but bounds the risk.
            if (highMode && wall > pairWall + 6.0)
            {
                safetyStop = 3;
                disabled = true;
                ++stats.stopped;
                return;
            }
            controlWall += pairWall;
            controlCycles += pairCycles;
            testWall += wall;
            testCycles += cycles;
            if (++pairs < (highMode ? 16u : 32u))
                return;

            if (testWall > controlWall + (highMode ? 2.0 : 8.0) || testCycles >= controlCycles)
                safetyStop = 2;
            else if (!highMode)
                delayUs = 2000;
            pairs = 0;
            controlWall = testWall = controlCycles = testCycles = 0.0;
        }
        if (safetyStop)
        {
            disabled = true;
            ++stats.stopped;
        }
    }

    bool Candidate(uint32_t id, bool eligible, Clock::time_point now)
    {
        if (disabled)
            return false;
        if (!eligible || !id || !previous || id != previous + 1u || now < finished ||
            now - finished > std::chrono::milliseconds(highMode ? 125 : 65))
            ResetSeries();
        previous = eligible ? id : 0;
        return stable >= 8;
    }

    // 0 means unmeasured, 1 is the original path, 2 tests a CPU yield.
    unsigned Choose(bool pending, bool foreground)
    {
        if (!pending || !foreground)
        {
            ResetSeries();
            return 0;
        }
        return haveControl ? 2u : 1u;
    }

    void Finish(Totals& stats, unsigned group, double timer, double sdk, bool success, Clock::time_point now)
    {
        finished = now;
        if (!previous || !success || !(sdk >= MinimumSdkMs() && sdk < 80.0))
            ResetSeries();
        else if (stable < 8)
            ++stable;
        if (!group)
            return;
        if (!success || !(sdk >= 0.0 && sdk < 150.0) ||
            (group == 2 && (!(timer > 0.0 && timer < delayUs / 1000.0 + 1.5) || sdk < (highMode ? 4.0 : 8.0))))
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

inline bool HighEnabled()
{
    static const bool enabled = [] {
        wchar_t option[2] {};
        return GetEnvironmentVariableW(L"GTXLAB_XELL_HIGH_MFG_TEST", option, 2) == 1 && option[0] == L'1';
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
inline double YieldCpu(unsigned delayUs = 2000)
{
    const auto start = Clock::now();
    constexpr DWORD highResolution = 0x00000002;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!timer)
        return -1.0;
    LARGE_INTEGER due {};
    due.QuadPart = -10LL * delayUs;
    const bool woke = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
                      WaitForSingleObject(timer, delayUs / 1000 + 1) == WAIT_OBJECT_0;
    CloseHandle(timer);
    return woke ? std::chrono::duration<double, std::milli>(Clock::now() - start).count() : -1.0;
}
} // namespace GTXLabCpuTrial
