#pragma once

#include <cstdint>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>

// Callers serialize access. Interactive events can promote a queued load
// without leaving stale tickets or processing the same form twice.
template <class Event>
class WorkQueue
{
    using ID = std::uint32_t;
    using Item = std::pair<ID, Event>;
    using List = std::list<Item>;
    struct Entry
    {
        typename List::iterator it;
        bool urgent;
    };
    List normal, urgent;
    std::unordered_map<ID, Entry> index;

public:
    void push(ID id, Event event, bool priority)
    {
        if (auto found = index.find(id); found != index.end()) {
            auto& entry = found->second;
            if (priority && !entry.urgent) {
                entry.it->second = event;
                urgent.splice(urgent.end(), normal, entry.it);
                entry.urgent = true;
            }
            return;
        }
        auto& queue = priority ? urgent : normal;
        auto it = queue.emplace(queue.end(), id, event);
        index.emplace(id, Entry{ it, priority });
    }

    std::optional<Item> pop()
    {
        auto& queue = urgent.empty() ? normal : urgent;
        if (queue.empty()) {
            return std::nullopt;
        }
        auto item = queue.front();
        index.erase(item.first);
        queue.pop_front();
        return item;
    }

    std::size_t size() const { return index.size(); }
    void clear()
    {
        index.clear();
        normal.clear();
        urgent.clear();
    }
};
