// Admission controls for the two-die CA-HA topology.
#ifndef __MEM_RUBY_STRUCTURES_CAHA_GATE_POLICY_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_GATE_POLICY_HH__

#include <array>
#include <cassert>
#include <cstdint>

#include "mem/ruby/structures/CAHAStashPolicy.hh"

namespace gem5::ruby
{

// Shared by all CA and HA slices of one Ruby system. Both controls are
// trained online, starting cold when the original ROI checkpoint resumes.
class GatePolicy
{
  public:
    enum Mode { Dsr = 11, Ascc, LocalDsr, LocalSsl };
    enum Group { Send0, Receive0, Send1, Receive1, Follower };

    struct Decision
    {
        bool bypass;  // Local path taken without consulting either predictor.
        bool sourceSends;
        bool targetReceives;
        bool offer;
        unsigned targetSsl;
    };

    static bool isDsr(int mode) { return mode == Dsr || mode == LocalDsr; }
    static bool isSsl(int mode) { return mode == Ascc || mode == LocalSsl; }
    static bool isGate(int mode) { return isDsr(mode) || isSsl(mode); }

    GatePolicy()
    {
        for (auto &die : levels)
            for (auto &slice : die)
                slice.fill(15);
    }

    // Each physical index can force one die into a single role. Both
    // homes participate in each of the four disjoint 32-set samples.
    static unsigned group(uint64_t addr, unsigned slice)
    {
        const unsigned rank = 2 * Sdm::rank(addr, slice) + ((addr >> 10) & 1);
        return rank < 128 ? rank / 32 : unsigned(Follower);
    }

    unsigned psel(unsigned die) const { return selectors[die]; }

    // Called once per demand reaching DRAM, independently of requester
    // and home die. Penalize the forced role that incurred this miss.
    unsigned dramMiss(uint64_t addr, unsigned slice)
    {
        const unsigned g = group(addr, slice);
        if (g != Follower)
            update(selectors[g / 2], g == Receive0 || g == Receive1, 1023);
        return g;
    }

    // PA[19:10] includes the home bit. Capture the post-access level
    // at the CA so later hits cannot change an in-flight victim's role.
    unsigned access(uint64_t addr, unsigned slice, unsigned die, bool miss)
    {
        auto &level = levels[die][slice][setIndex(addr)];
        update(level, miss, 31);
        return level;
    }

    unsigned ssl(uint64_t addr, unsigned slice, unsigned die) const
    {
        return levels[die][slice][setIndex(addr)];
    }

    Decision decide(int mode, uint64_t addr, unsigned slice, unsigned src,
                    bool cross, unsigned srcSsl) const
    {
        assert(isGate(mode) && src < 2 && slice < 16);
        if (!cross && (mode == LocalDsr || mode == LocalSsl))
            return {true, false, false, true, 0};

        if (isDsr(mode)) {
            const unsigned g = group(addr, slice);
            const bool send = sends(src, g);
            const bool receive = !sends(1 - src, g);
            return {false, send, receive, send && receive, 0};
        }

        const unsigned target = ssl(addr, slice, 1 - src);
        const bool send = srcSsl == 31;
        const bool receive = target < 16;
        return {false, send, receive, send && receive, target};
    }

  private:
    uint16_t selectors[2] = {511, 511};
    std::array<uint8_t, 1024> levels[2][16];

    bool sends(unsigned die, unsigned g) const
    {
        if (g == 2 * die)
            return true;
        if (g == 2 * die + 1)
            return false;
        return selectors[die] >= 512;
    }

    static unsigned setIndex(uint64_t addr) { return (addr >> 10) & 1023; }

    template <class T>
    static void update(T &value, bool increase, unsigned maximum)
    {
        if (increase && value < maximum)
            ++value;
        else if (!increase && value > 0)
            --value;
    }
};

} // namespace gem5::ruby

#endif
