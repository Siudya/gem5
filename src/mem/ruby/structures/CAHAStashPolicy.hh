// HA dynamic Stash feedback for the dual-die CA-HA model.
#ifndef __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__

#include <cstdint>

namespace gem5::ruby
{

// A CA reports a two-bit summary of completed outcomes on the next
// SnpResp. Count a first hit once, or a replacement without any hit.
class StashReuse
{
  public:
    enum Hint { Unknown, Low, High };

    void observe(bool hit)
    {
        hits += hit;
        if (++resolved == 64) {
            hint = hits >= 16 ? High : Low;
            hits = resolved = 0;
        }
    }

    Hint hint = Unknown;

  private:
    unsigned hits = 0;
    unsigned resolved = 0;
};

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

    Mean ddr, dct, admission;
    unsigned candidates = 0;
    unsigned responses = 0;
    unsigned accepted = 0;
    unsigned useful = 0;
    bool previousVote = false;

  public:
    bool enabled = false;

    void demand(bool forwarded, uint64_t ticks)
    {
        (forwarded ? dct : ddr).add(ticks);
    }

    void response(bool pull, uint64_t ticks, int hint)
    {
        admission.add(ticks);
        ++responses;
        accepted += pull;
        useful += hint == StashReuse::High;
    }

    // Decisions use completed, direction-matched samples only. Keep
    // probing in Local mode so the gate can recover after a phase change.
    bool select()
    {
        const bool offer = enabled || candidates % 16 == 0;
        if (++candidates == 256) {
            const bool vote = ddr.samples >= 4 && dct.samples >= 4 &&
                responses >= 4 && 4 * accepted >= 3 * responses &&
                2 * useful >= responses &&
                dct.ticks + admission.ticks / 8 < ddr.ticks;
            if (vote == previousVote)
                enabled = vote;
            previousVote = vote;
            responses = accepted = useful = candidates = 0;
        }
        return offer;
    }

    bool atBoundary() const { return candidates == 0; }
};

} // namespace gem5::ruby

#endif
