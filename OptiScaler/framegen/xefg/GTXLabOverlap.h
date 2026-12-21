#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

// CPU work only. Never retain a live descriptor or transfer command list,
// SDK, resource or queue ownership to another thread.
namespace GTXLabOverlap
{
struct Gate
{
    uint64_t last = 0;
    unsigned stable = 0, cooldown = 0;
    bool active = false;
    unsigned rollbacks = 0;

    void Stop(unsigned frames)
    {
        if (active)
            ++rollbacks;
        active = false;
        last = 0;
        stable = 0;
        if (cooldown < frames)
            cooldown = frames;
    }

    bool Accept(uint64_t id, bool valid, double interval, double present)
    {
        if (!valid || id == 0 || id == UINT64_MAX || !(interval > 0 && interval < 125) ||
            !(present >= 0 && present < 65) || (last != 0 && id != last + 1))
        {
            Stop(8);
            return false;
        }
        last = id;
        if (cooldown)
        {
            --cooldown;
            return false;
        }
        if (stable < 8)
            ++stable;
        active = stable == 8;
        return active;
    }
};

// All slot methods execute under that slot's existing exclusive resource
// lock. Only plain, non-owning descriptors are allowed. The detached map
// contains zeroed values from a slot the game has *already* recycled.
template <class Key, class Value> struct Slot
{
    using Map = std::unordered_map<Key, Value>;
    std::unique_ptr<Map> retired;
    typename Map::node_type nodes[4] {};
    uint64_t target = 0, accepting = 0;
    typename Map::node_type localNodes[4] {};
    uint64_t localFrame = 0;

    // After Present: prepare keys and reusable storage for an empty slot.
    // No reads, mutations or lifetime changes to the live resource map.
    unsigned Prepare(uint64_t next)
    {
        target = accepting = localFrame = 0;
        if (!retired)
        {
            retired = std::make_unique<Map>();
            retired->reserve(4);
        }
        unsigned reused = 0;
        while (!retired->empty())
        {
            auto entry = retired->extract(retired->begin());
            const auto i = static_cast<unsigned>(entry.key());
            if (i < 4 && nodes[i].empty())
            {
                nodes[i] = std::move(entry);
                ++reused;
            }
        }
        target = next;
        return reused;
    }

    // At the original NewFrame boundary under the exclusive resource lock.
    // No live input is published before SetResource.
    void Begin(Map& live, uint64_t id, bool eligible)
    {
        accepting = localFrame = 0;
        if (eligible && id != 0 && target == id && retired && retired->empty())
        {
            for (auto& item : live)
                item.second = Value {};
            live.swap(*retired);
            accepting = id;
        }
        else if (eligible && id != 0)
        {
            // Without a prepared map (including fixed 5X/6X), recycle the
            // emptied nodes here instead of freeing and reallocating them.
            // Keep this pool separate from predicted 4X slots and their
            // telemetry. Never retain a live descriptor or a GPU reference.
            while (!live.empty())
            {
                auto entry = live.extract(live.begin());
                const auto i = static_cast<unsigned>(entry.key());
                if (i < 4 && localNodes[i].empty())
                {
                    entry.mapped() = Value {};
                    localNodes[i] = std::move(entry);
                }
            }
            localFrame = id;
        }
        else
            live.clear();
        target = 0;
    }

    std::pair<typename Map::iterator, bool> Insert(Map& live, Key key, uint64_t id, bool eligible, bool& hit)
    {
        const auto i = static_cast<unsigned>(key);
        hit = false;
        if (eligible && id && accepting == id && i < 4 && !nodes[i].empty())
        {
            auto result = live.insert(std::move(nodes[i]));
            if (!result.inserted)
                nodes[i] = std::move(result.node);
            hit = result.inserted;
            return { result.position, result.inserted };
        }
        if (eligible && id && localFrame == id && i < 4 && !localNodes[i].empty())
        {
            auto result = live.insert(std::move(localNodes[i]));
            if (!result.inserted)
                localNodes[i] = std::move(result.node);
            return { result.position, result.inserted };
        }
        return live.try_emplace(key);
    }
};
} // namespace GTXLabOverlap
