#pragma once
#include "GTXLabQueuePolicy.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <chrono>
#include <mutex>
#include <atomic>

namespace GTXLabQueue
{
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
struct Ticket
{
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0, serial = 0;
    HWND window = nullptr;
    double frameMs = 0;
    Clock::time_point issued {};
};

inline std::mutex gate;
inline Ticket latest;
inline UINT64 serial = 0;
inline std::atomic<bool> ready { false };

inline bool Enabled()
{
    static const bool enabled = [] {
        wchar_t flag[8] {};
        return GetEnvironmentVariableW(L"GTXLAB_NO_QUEUE_PACING", flag, 8) == 0;
    }();
    return enabled;
}

// Owned by the XeFG presenter. Only the fence crosses to the input
// thread, with its own strong reference. No GPU wait or queue flush.
struct Feed
{
    ComPtr<ID3D12Fence> fence;
    ID3D12CommandQueue* source = nullptr; // identity only
    UINT64 value = 0;
    bool failed = false;

    void Invalidate()
    {
        if (!ready.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lock(gate);
        if (latest.fence.Get() == fence.Get())
        {
            ready.store(false, std::memory_order_release);
            latest = {};
            ++serial;
        }
    }

    void Reset()
    {
        Invalidate();
        fence.Reset();
        source = nullptr;
        value = 0;
        failed = false;
    }

    void Submit(ID3D12CommandQueue* queue, HWND window, double ms)
    {
        if (!queue || !window || !Enabled() || !(ms >= 55 && ms < 130) || GetForegroundWindow() != window)
        {
            Invalidate();
            return;
        }
        if (source != queue)
        {
            Reset();
            source = queue;
            ComPtr<ID3D12Device> device;
            if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
                FAILED(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) || !fence)
                failed = true;
        }
        if (failed)
            return;
        if (FAILED(queue->Signal(fence.Get(), ++value)))
        {
            failed = true;
            Invalidate();
            return;
        }
        std::lock_guard<std::mutex> lock(gate);
        latest = { fence, value, ++serial, window, ms, Clock::now() };
        ready.store(true, std::memory_order_release);
    }
};

struct Stats
{
    unsigned samples = 0, backlogged = 0, nudges = 0, cleared = 0, stopped = 0;
    double waitMs = 0;
};

// A timer is only opened after consecutive confirmed backlogs. Do not
// register fence events which could outlive a timeout or a context teardown.
inline void BeforeSimulation(Stats& stats)
{
    if (!ready.load(std::memory_order_acquire))
        return;
    Ticket t;
    static thread_local Policy policy;
    {
        std::unique_lock<std::mutex> lock(gate, std::try_to_lock);
        if (!lock || !latest.fence || latest.serial == policy.previous)
            return;
        t = latest;
    }
    const auto now = Clock::now();
    if (now - t.issued > std::chrono::milliseconds(120) || GetForegroundWindow() != t.window)
        return;
    const auto completed = t.fence->GetCompletedValue();
    if (completed == UINT64_MAX)
        return;
    const bool deep = completed < t.value - 1;
    ++stats.samples;
    if (deep)
        ++stats.backlogged;
    const auto tick = GetTickCount64();
    if (!policy.Try(t.serial, tick, deep, t.frameMs))
        return;
    // Claim exactly once across threads. A stale or already-completed
    // ticket is never grounds for a new delay.
    {
        std::unique_lock<std::mutex> lock(gate, std::try_to_lock);
        static UINT64 claimed = 0;
        if (!lock || latest.serial != t.serial || claimed == t.serial)
            return;
        claimed = t.serial;
    }
    constexpr DWORD highResolution = 0x00000002;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!timer)
    {
        policy.Pause(tick);
        ++stats.stopped;
        return;
    }
    LARGE_INTEGER due {};
    due.QuadPart = -20000; // relative 2 ms, independent of global timer settings
    if (t.fence->GetCompletedValue() >= t.value - 1 || GetForegroundWindow() != t.window)
    {
        CloseHandle(timer);
        return;
    }
    const auto start = Clock::now();
    const bool woke = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
                      WaitForSingleObject(timer, 3) == WAIT_OBJECT_0;
    CloseHandle(timer);
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ++stats.nudges;
    stats.waitMs += elapsed;
    const auto after = t.fence->GetCompletedValue();
    const bool cleared = after != UINT64_MAX && after >= t.value - 1;
    if (cleared)
        ++stats.cleared;
    if (policy.Observe(tick, cleared, woke ? elapsed : -1.0))
        ++stats.stopped;
}
}
