#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <unordered_map>

// One timer per form, with constant-time lookup for unload cancellation.
// All calls for the same instance must be serialized by the caller.
template <class State>
class Timers
{
    using Time = std::chrono::steady_clock::time_point;
    using ID = std::uint32_t;
    using Entry = std::pair<ID, State>;
    using Timeline = std::multimap<Time, Entry>;
    Timeline due;
    std::unordered_map<ID, typename Timeline::iterator> active;

public:
    void add(ID id, Time when, State state)
    {
        if (!active.contains(id)) {
            active.emplace(id, due.emplace(when, Entry{ id, state }));
        }
    }
    void cancel(ID id)
    {
        if (auto found = active.find(id); found != active.end()) {
            due.erase(found->second);
            active.erase(found);
        }
    }
    std::optional<Entry> take(Time now)
    {
        if (!ready(now)) {
            return std::nullopt;
        }
        auto item = due.begin()->second;
        active.erase(item.first);
        due.erase(due.begin());
        return item;
    }
    bool ready(Time now) const { return !due.empty() && due.begin()->first <= now; }
    std::size_t size() const { return active.size(); }
    void clear()
    {
        active.clear();
        due.clear();
    }
};

inline std::chrono::milliseconds ProbeDelay(unsigned misses)
{
    return std::chrono::milliseconds(misses < 4 ? 150 : misses < 8 ? 300 : 600);
}
