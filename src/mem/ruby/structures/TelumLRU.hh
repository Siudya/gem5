#ifndef __MEM_RUBY_STRUCTURES_TELUM_LRU_HH__
#define __MEM_RUBY_STRUCTURES_TELUM_LRU_HH__

#include <algorithm>
#include <cassert>
#include <vector>

namespace gem5::ruby
{

// One set, in MRU-to-LRU order. Inspired by Walters et al., HPCA 2025,
// Sec. II-E. The half-set threshold is a modeling choice.
class TelumLRU
{
    std::vector<unsigned> order;
    std::vector<bool> stashed;

  public:
    explicit TelumLRU(unsigned ways) : stashed(ways) {}

    void invalidate(unsigned way)
    {
        auto it = std::find(order.begin(), order.end(), way);
        if (it != order.end())
            order.erase(it);
        stashed[way] = false;
    }

    void touch(unsigned way)
    {
        invalidate(way);
        order.insert(order.begin(), way);
    }

    // Allocation first installs at MRU. Move a stash behind the hottest
    // half unless persisted lines already fill that budget, including
    // this fill. Counting the fill allows a full set to grow past half
    // even when the evicted LRU was itself a persisted line.
    void insertStash(unsigned way)
    {
        assert(order.front() == way);
        stashed[way] = true;
        if (2 * std::count(stashed.begin(), stashed.end(), true) <
            static_cast<int>(stashed.size())) {
            auto pos = std::min(order.size() - 1, stashed.size() / 2);
            std::rotate(order.begin(), order.begin() + 1, order.begin() + pos + 1);
        }
    }

    unsigned victim() const
    {
        assert(order.size() == stashed.size());
        return order.back();
    }
};

} // namespace gem5::ruby

#endif // __MEM_RUBY_STRUCTURES_TELUM_LRU_HH__
