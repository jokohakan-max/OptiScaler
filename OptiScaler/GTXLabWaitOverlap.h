#pragma once
#include <atomic>
#include <chrono>
#include <mutex>
#include <d3d12.h>
#include <wrl/client.h>

// Diagnostic only. Reuse the existing recording marker. Never issue new
// signals or wait for a fence. The marker is about queue progress and
// does not establish ownership by a particular simulation frame.
namespace GTXLabWaitOverlap
{
using Clock = std::chrono::steady_clock;
struct Stats
{
    unsigned ready = 0, during = 0, pending = 0, rejected = 0;
    double duringMs = 0, pendingMs = 0;
};
struct Marker
{
    ID3D12Fence* fence = nullptr; // borrowed under gate until presenter calls Forget
    UINT64 value = 0;
    Clock::time_point issued {};
    unsigned interpolations = 0;
};
inline std::mutex gate;
inline std::atomic<bool> available { false };
inline Marker latest;

inline void Publish(ID3D12Fence* fence, UINT64 value, unsigned interpolations)
{
    std::unique_lock<std::mutex> lock(gate, std::try_to_lock);
    if (!lock)
        return;
    latest = { fence, value, Clock::now(), interpolations };
    available.store(true, std::memory_order_release);
}

inline void Forget(ID3D12Fence* fence)
{
    if (!fence)
        return;
    std::lock_guard<std::mutex> lock(gate);
    if (latest.fence == fence)
    {
        latest = {};
        available.store(false, std::memory_order_release);
    }
}

struct Sample
{
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value = 0, before = 0;
    unsigned interpolations = 0;

    void Begin(Stats& stats)
    {
        if (!available.load(std::memory_order_acquire))
            return;
        {
            std::unique_lock<std::mutex> lock(gate, std::try_to_lock);
            if (!lock || !latest.fence)
                return;
            available.store(false, std::memory_order_release);
            const auto marker = latest;
            latest = {};
            if (Clock::now() - marker.issued > std::chrono::milliseconds(120))
            {
                ++stats.rejected;
                return;
            }
            fence = marker.fence; // takes a strong reference before unlocking
            value = marker.value;
            interpolations = marker.interpolations;
        }
        before = fence->GetCompletedValue();
    }

    void End(Stats& stats, bool success, double elapsed)
    {
        if (!fence)
            return;
        if (!success || before == UINT64_MAX || !(elapsed >= 0 && elapsed < 150))
        {
            ++stats.rejected;
            return;
        }
        if (before >= value)
        {
            ++stats.ready;
            return;
        }
        const auto after = fence->GetCompletedValue();
        if (after == UINT64_MAX || after < before)
            ++stats.rejected;
        else if (after >= value)
        {
            ++stats.during;
            stats.duringMs += elapsed;
        }
        else
        {
            ++stats.pending;
            stats.pendingMs += elapsed;
        }
    }
};
} // namespace GTXLabWaitOverlap
