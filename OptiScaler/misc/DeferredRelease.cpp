#include "pch.h"
#include "DeferredRelease.h"

#include <State.h>

#include <mutex>
#include <vector>

namespace
{
constexpr uint64_t MinPresents = 8;
constexpr auto MinAge = std::chrono::milliseconds(500);

// Without hooked presents only the age tells when the GPU is done
constexpr auto FallbackAge = std::chrono::seconds(2);

struct Entry
{
    std::function<void()> destroy;
    uint64_t owner = 0;
    uint64_t present = 0;
    std::chrono::steady_clock::time_point time;
};

std::mutex mutex;
std::vector<Entry> entries;
uint64_t presentCounter = 0;
size_t peakPending = 0;
size_t releasedSinceReport = 0;
auto lastReport = std::chrono::steady_clock::now();
} // namespace

void DeferredRelease::Enqueue(std::function<void()> destroy, uint64_t owner)
{
    if (!destroy)
        return;

    // The process is going away, the OS cleans up
    if (State::Instance().isShuttingDown)
        return;

    std::lock_guard lock(mutex);
    entries.push_back({ std::move(destroy), owner, presentCounter, std::chrono::steady_clock::now() });
    if (entries.size() > peakPending)
        peakPending = entries.size();
}

void DeferredRelease::DropOwnersExcept(const std::unordered_set<uint64_t>& keep)
{
    std::lock_guard lock(mutex);

    const auto dropped =
        std::erase_if(entries, [&keep](const Entry& entry) { return entry.owner != 0 && !keep.contains(entry.owner); });

    if (dropped > 0)
        LOG_WARN("Dropped {} deferred objects of a previous device", dropped);
}

void DeferredRelease::ReleaseOwner(uint64_t owner)
{
    size_t released = 0;

    // Destroying an entry can enqueue new ones for the same owner
    while (true)
    {
        std::vector<std::function<void()>> ready;

        {
            std::lock_guard lock(mutex);

            std::erase_if(entries,
                          [&](Entry& entry)
                          {
                              if (entry.owner != owner)
                                  return false;

                              ready.push_back(std::move(entry.destroy));
                              return true;
                          });
        }

        if (ready.empty())
            break;

        for (auto& destroy : ready)
            destroy();

        released += ready.size();
    }

    if (released > 0)
        LOG_DEBUG("Released {} deferred objects of a destroyed device", released);
}

static void ReleaseReady(bool present)
{
    if (State::Instance().isShuttingDown)
        return;

    std::vector<std::function<void()>> ready;
    bool report = false;
    size_t reportPending = 0;
    size_t reportPeak = 0;
    size_t reportReleased = 0;

    {
        std::lock_guard lock(mutex);

        if (present)
            presentCounter++;

        if (entries.empty() && peakPending == 0 && releasedSinceReport == 0)
            return;

        const auto now = std::chrono::steady_clock::now();

        // Enqueue stamps both clocks under this mutex. Owner removals
        // preserve order, so nothing behind an ineligible entry is ready.
        // Avoid rescanning the entire backlog on every generated present.
        auto firstPending = entries.begin();
        for (; firstPending != entries.end(); ++firstPending)
        {
            const auto age = now - firstPending->time;
            const bool presentsPassed = presentCounter - firstPending->present >= MinPresents && age >= MinAge;
            if (!presentsPassed && age < FallbackAge)
                break;
        }
        if (firstPending != entries.begin())
        {
            ready.reserve(static_cast<size_t>(firstPending - entries.begin()));
            for (auto it = entries.begin(); it != firstPending; ++it)
                ready.push_back(std::move(it->destroy));
            entries.erase(entries.begin(), firstPending);
        }

        releasedSinceReport += ready.size();
        if (now - lastReport >= std::chrono::seconds(5))
        {
            report = true;
            reportPending = entries.size();
            reportPeak = peakPending;
            reportReleased = releasedSinceReport;
            peakPending = entries.size();
            releasedSinceReport = 0;
            lastReport = now;
        }
    }

    for (auto& destroy : ready)
        destroy();

    if (report)
        LOG_INFO("GTXLab deferred release: pending={} peak={} scheduled={}", reportPending, reportPeak,
                 reportReleased);

    if (!ready.empty())
        LOG_DEBUG("Released {} deferred objects", ready.size());
}

void DeferredRelease::Process() { ReleaseReady(true); }

void DeferredRelease::Collect() { ReleaseReady(false); }
