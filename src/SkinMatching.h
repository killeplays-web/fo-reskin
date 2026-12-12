#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace SkinMatching
{
    // Index in original weapon order. Cache the shared keyword + slot test
    // only. Material paths still have to be checked for each paint.
    template <class Weapon, class Keyword>
    class Index
    {
        using List = std::vector<Weapon*>;
        using Keys = std::vector<const Keyword*>;
        std::unordered_map<const Keyword*, List> byKeyword;
        std::unordered_map<const Keyword*, std::map<Keys, List>> cache;

    public:
        std::size_t tested = 0;
        std::size_t hits = 0;

        void add(const Keyword* keyword, Weapon* weapon)
        {
            auto& bucket = byKeyword[keyword];
            if (bucket.empty() || bucket.back() != weapon) {
                bucket.push_back(weapon);
            }
        }
        bool contains(const Keyword* keyword) const { return byKeyword.contains(keyword); }

        template <class Predicate>
        const List& match(const Keyword* point, const Keys& keys, Predicate accepts)
        {
            auto [it, inserted] = cache[point].try_emplace(keys);
            auto& result = it->second;
            if (!inserted) {
                ++hits;
                return result;
            }
            const List* smallest = nullptr;
            for (const auto* key : keys) {
                auto found = byKeyword.find(key);
                if (found == byKeyword.end()) {
                    return result;
                }
                if (!smallest || found->second.size() < smallest->size()) {
                    smallest = &found->second;
                }
            }
            if (smallest) {
                tested += smallest->size();
                for (auto* weapon : *smallest) {
                    if (accepts(weapon)) {
                        result.push_back(weapon);
                    }
                }
            }
            return result;
        }
    };

    // Consume first matching wins in roll order, then drop unmatched
    // existing skins from the tail. No per-copy expansion of large stacks.
    template <class Mod>
    void Consume(std::vector<Mod*>& wanted, std::unordered_map<std::uint32_t, std::uint32_t>& existing,
        std::uint32_t count)
    {
        if (!count) {
            return;
        }
        if (count >= wanted.size()) {
            wanted.clear();
            return;
        }
        const auto remaining = wanted.size() - count;
        std::erase_if(wanted, [&](const Mod* mod) {
            const auto it = existing.find(mod->GetFormID());
            if (it == existing.end() || !it->second) {
                return false;
            }
            --it->second;
            return true;
        });
        wanted.resize(remaining);
    }
}
