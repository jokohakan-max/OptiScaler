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

    // After Present: prepare keys and reusable storage for an empty slot.
    // No reads, mutations or lifetime changes to the live resource map.
    unsigned Prepare(uint64_t next)
    {
        target = accepting = 0;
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

    // At the original NewFrame boundary. Replace clear() only if a spare
    // empty container is ready. No live input is published before SetResource.
    void Begin(Map& live, uint64_t id, bool eligible)
    {
        accepting = 0;
        if (eligible && id != 0 && target == id && retired && retired->empty())
        {
            for (auto& item : live)
                item.second = Value {};
            live.swap(*retired);
            accepting = id;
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
        return live.try_emplace(key);
    }
};
} // namespace GTXLabOverlap
