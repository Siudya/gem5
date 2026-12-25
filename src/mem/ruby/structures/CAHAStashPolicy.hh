// HA dynamic Stash feedback for the dual-die CA-HA model.
#ifndef __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_STASH_POLICY_HH__

#include <cstdint>

namespace gem5::ruby
{

// CA and HA must classify every address in a physical set identically.
// In the 1 MiB, 16-way topology PA[10] fixes home; PA[19:11] selects
// one of the 512 sets for that home. Rank permutes these 512 indices.
struct Sdm
{
    enum Mode { AA = 4, AB, BA, Hybrid, LatencyOnly, SdmOnly, HybridV2 };
    enum Group { Group0, Group1, Follower };

    static unsigned rank(uint64_t addr, unsigned slice)
    {
        const unsigned q = (addr >> 11) & 511;
        const unsigned high = q >> 5;
        return (((q & 31) ^ high ^ slice) << 4) | high;
    }

    static Group group(unsigned rank, unsigned sets)
    {
        if (rank < sets)
            return Group0;
        return rank < 2 * sets ? Group1 : Follower;
    }

    static bool systemLeader(int mode, Group group)
    {
        return mode != AA && group == (mode == BA ? Group0 : Group1);
    }
};

// One monitor per receiving CA. A window also closes on W leader fills,
// so a target with no local demand can still report successful DCTs.
struct SdmMonitor
{
    uint64_t localReads = 0, localMisses = 0;
    uint64_t systemReads = 0, systemMisses = 0;
    uint64_t fills = 0, useful = 0;
    unsigned busy = 0;

    void read(bool system, bool miss)
    {
        ++(system ? systemReads : localReads);
        if (miss)
            ++(system ? systemMisses : localMisses);
    }

    unsigned encode() const
    {
        // No comparable group, no exposure, or no outcomes => unknown.
        if (!fills || ((localReads == 0) != (systemReads == 0)))
            return 0;
        if (!localReads)
            return useful ? 1 : 0;

        // H = max(0, M_s - A_s * M_l / A_l). Scale both H and U by
        // A_l before dividing to retain the fractional part of H.
        const uint64_t observed = systemMisses * localReads;
        const uint64_t expected = localMisses * systemReads;
        const uint64_t harm = observed > expected ? observed - expected : 0;
        const uint64_t total = harm + useful * localReads;
        if (!total)
            return 0;
        return harm == total ? 7 : 1 + 7 * harm / total;
    }

    bool publish(unsigned window)
    {
        if (localReads + systemReads < window && fills < window)
            return false;
        busy = encode();
        localReads = localMisses = systemReads = systemMisses = 0;
        fills = useful = 0;
        return true;
    }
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

    Mean ddr, dct;
    unsigned evictions = 0;
    unsigned localSource = 0;
    unsigned probeIndex = 0;
    bool previousVote = false;
    unsigned receivedBusy = 0;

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

    void feedback(unsigned busy) { receivedBusy = busy; }

    bool sdmVote(int mode) const
    {
        if (mode == Sdm::SdmOnly)
            return receivedBusy && 2 * receivedBusy < 7;
        if (ddr.samples < 4 || dct.samples < 4 || dct.ticks >= ddr.ticks)
            return false;
        if (mode == Sdm::LatencyOnly)
            return true;
        if (!receivedBusy)
            return false;

        // Compare R to G/(G+C), using DDR as a proxy for C. Hybrid
        // uses the bin upper bound, V2 the midpoint. No division.
        const uint64_t gain = ddr.ticks - dct.ticks;
        const unsigned twiceBin = 2 * receivedBusy - (mode == Sdm::HybridV2);
        return twiceBin * (gain + ddr.ticks) < 14 * gain;
    }

    // SDM windows count only candidates for the extra cross-die path.
    // Fixed leaders keep sampling even when followers are closed.
    bool selectSdm(int mode, Sdm::Group group)
    {
        const bool offer = group == Sdm::Follower ?
            (mode <= Sdm::BA || enabled) : Sdm::systemLeader(mode, group);
        if (++evictions == 256) {
            previousSdmBusy = receivedBusy;
            const bool vote = mode <= Sdm::BA || sdmVote(mode);
            if (mode <= Sdm::BA || vote == previousVote)
                enabled = vote;
            previousVote = vote;
            receivedBusy = 0;
            evictions = 0;
        }
        return offer;
    }

    bool votedSystem() const { return previousVote; }
    unsigned previousSdmBusy = 0;
};

} // namespace gem5::ruby

#endif
