// HA dynamic Stash feedback for the dual-die CA-HA model.
#ifndef __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__

#include <cstdint>

namespace gem5::ruby
{

// One instance per HA slice: there is just one opposite die. Local-Stash
// stays enabled. Only a source on the HA die consults this extra gate.
class StashPolicy
{
  private:
    struct Mean {
        uint64_t ticks = 0;
        unsigned samples = 0;

        void add(uint64_t value)
        {
            if (samples < 32)
                ++samples;
            ticks = (ticks * (samples - 1) + value) / samples;
        }
    };

    Mean ddr, dct;
    unsigned evictions = 0;
    unsigned localSource = 0;
    unsigned probeIndex = 0;
    bool previousVote = false;

  public:
    bool enabled = false;
    bool pressurePass = false;
    bool latencyPass = false;

    void demand(bool forwarded, uint64_t ticks)
    {
        (forwarded ? dct : ddr).add(ticks);
    }

    // A local source needs a cross-die offer. A remote source always
    // retains the Local-Stash path, but contributes to the same window.
    bool select(bool crossDie)
    {
        bool offer = true;
        if (crossDie) {
            ++localSource;
            if (!enabled) {
                offer = probeIndex == 0;
                probeIndex = (probeIndex + 1) % 16;
            }
        }
        if (++evictions == 256) {
            const unsigned remoteSource = evictions - localSource;
            pressurePass = localSource > 4 * remoteSource;
            latencyPass = ddr.samples >= 4 && dct.samples >= 4 &&
                          dct.ticks < ddr.ticks;
            const bool vote = pressurePass && latencyPass;
            if (vote == previousVote)
                enabled = vote;
            previousVote = vote;
            evictions = localSource = 0;
        }
        return offer;
    }

    bool atBoundary() const { return evictions == 0; }
};

} // namespace gem5::ruby

#endif
