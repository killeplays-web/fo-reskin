#include "../shared/Timers.h"
#include "../shared/WorkQueue.h"
#include "../src/SkinMatching.h"
#include <cassert>
#include <random>

struct Mod
{
    std::uint32_t id;
    std::uint32_t GetFormID() const { return id; }
};

int main()
{
    using namespace std::chrono_literals;
    WorkQueue<int> queue;
    for (unsigned id = 1; id <= 565; ++id) {
        queue.push(id, 1, false);
        queue.push(id, 2, false);
    }
    queue.push(300, 3, true);
    queue.push(300, 1, false);
    assert(queue.size() == 565);
    const auto first = queue.pop();
    assert(first->first == 300 && first->second == 3);
    for (unsigned id = 1; id <= 565; ++id) {
        if (id != 300) {
            const auto item = queue.pop();
            assert(item->first == id && item->second == 1);
        }
    }
    assert(!queue.pop());
    queue.push(5, 3, true);
    queue.clear();
    assert(!queue.size());

    Timers<int> timers;
    auto now = std::chrono::steady_clock::now();
    timers.add(8, now + 300ms, 5);
    timers.add(8, now, 9);
    timers.add(1, now, 0);
    timers.cancel(1);
    assert(!timers.take(now));
    assert(timers.take(now + 300ms)->second == 5);
    assert(!timers.size());
    assert(ProbeDelay(0) == 150ms && ProbeDelay(4) == 300ms && ProbeDelay(8) == 600ms);

    std::mt19937 rng(12345);
    int keys[12]{};
    unsigned weapons[179]{};
    SkinMatching::Index<unsigned, int> index;
    for (auto& w : weapons) {
        w = rng() & 1023;
        for (unsigned k = 0; k < 10; ++k) {
            if (w & (1u << k)) {
                index.add(keys + k, &w);
                index.add(keys + k, &w);
            }
        }
    }
    for (unsigned i = 0; i < 5411; ++i) {
        const unsigned a = rng() % 11, b = rng() % 10, ap = rng() % 2;
        auto accept = [&](unsigned* w) {
            return (*w & (1u << a)) && (*w & (1u << b)) && (*w & (1u << ap));
        };
        std::vector<unsigned*> expected;
        for (auto& w : weapons) {
            if (accept(&w)) {
                expected.push_back(&w);
            }
        }
        auto actual = index.match(keys + ap, { keys + a, keys + b }, accept);
        assert(actual == expected);
        actual.clear();
    }
    assert(index.hits > 5000);

    Mod mods[16]{};
    for (unsigned i = 0; i < 16; ++i) {
        mods[i].id = i + 1;
    }
    for (unsigned n = 0; n < 10000; ++n) {
        std::vector<Mod*> wanted;
        for (unsigned i = rng() % 120; i; --i) {
            wanted.push_back(&mods[rng() % 16]);
        }
        auto expected = wanted;
        std::unordered_map<std::uint32_t, std::uint32_t> counts;
        const unsigned count = rng() % 120;
        unsigned unmatched = 0;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned id = rng() % 20;
            ++counts[id];
            auto found = std::ranges::find(expected, id, &Mod::id);
            if (found != expected.end()) {
                expected.erase(found);
            } else {
                ++unmatched;
            }
        }
        expected.resize(expected.size() - std::min<std::size_t>(expected.size(), unmatched));
        SkinMatching::Consume(wanted, counts, count);
        assert(wanted == expected);
    }
}
