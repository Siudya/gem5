#include <gtest/gtest.h>

#include "mem/ruby/structures/CAHAGatePolicy.hh"

namespace gem5::ruby
{

// Use the first index of a dedicated group, for which rank[3:0] is 0.
static uint64_t
address(unsigned group, unsigned slice = 0, unsigned home = 0)
{
    return ((group ^ slice) << 11) | (home << 10) | (slice << 6);
}

TEST(GatePolicyTest, OnlyFourAdmissionModes)
{
    for (int mode = 0; mode <= 15; ++mode) {
        EXPECT_EQ(GatePolicy::isGate(mode), mode >= 11 && mode <= 14);
        EXPECT_EQ(GatePolicy::isDsr(mode), mode == 11 || mode == 13);
        EXPECT_EQ(GatePolicy::isSsl(mode), mode == 12 || mode == 14);
    }
}

TEST(GatePolicyTest, DisjointDedicatedSetsAcrossBothHomes)
{
    for (unsigned slice = 0; slice < 16; ++slice) {
        unsigned counts[2][5] = {};
        for (unsigned set = 0; set < 1024; ++set) {
            const auto addr = (set << 10) | (slice << 6);
            const unsigned g = GatePolicy::group(addr, slice);
            ASSERT_LE(g, 4u);
            EXPECT_EQ(g, GatePolicy::group(addr | (1 << 20), slice));
            ++counts[set & 1][g];
        }
        for (auto &home : counts) {
            for (unsigned g = 0; g < 4; ++g)
                EXPECT_EQ(home[g], 16u);
            EXPECT_EQ(home[4], 448u);
        }
    }
}

TEST(GatePolicyTest, MissTrainingIsGlobalAndSaturating)
{
    GatePolicy p;
    for (unsigned die = 0; die < 2; ++die) {
        const unsigned send = 2 * die, receive = send + 1;
        EXPECT_EQ(p.psel(die), 511u);
        EXPECT_EQ(p.dramMiss(address(4), 0), 4u);
        EXPECT_EQ(p.psel(die), 511u);
        EXPECT_EQ(p.dramMiss(address(receive, 15, 1), 15), receive);
        EXPECT_EQ(p.psel(die), 512u);
        EXPECT_EQ(p.dramMiss(address(send), 0), send);
        EXPECT_EQ(p.psel(die), 511u);
        for (int i = 0; i < 1025; ++i)
            p.dramMiss(address(send), 0);
        EXPECT_EQ(p.psel(die), 0u);
        for (int i = 0; i < 1025; ++i)
            p.dramMiss(address(receive), 0);
        EXPECT_EQ(p.psel(die), 1023u);
    }
    GatePolicy fresh;
    EXPECT_EQ(fresh.psel(0), 511u);
    EXPECT_EQ(fresh.psel(1), 511u);
}

TEST(GatePolicyTest, DsrOnlySendsToReceivers)
{
    GatePolicy p;
    auto allow = [&](unsigned src, unsigned g) {
        return p.decide(GatePolicy::Dsr, address(g, 7, src), 7, src,
                        true, 0).offer;
    };
    EXPECT_FALSE(allow(0, 4)); // both receive
    EXPECT_TRUE(allow(0, GatePolicy::Send0));
    EXPECT_FALSE(allow(0, GatePolicy::Receive0));
    EXPECT_TRUE(allow(1, GatePolicy::Send1));

    p.dramMiss(address(GatePolicy::Receive0), 0);
    EXPECT_TRUE(allow(0, 4));
    EXPECT_FALSE(allow(1, 4));
    EXPECT_FALSE(allow(0, GatePolicy::Send1));
    EXPECT_FALSE(allow(0, GatePolicy::Receive0));

    p.dramMiss(address(GatePolicy::Receive1), 0);
    EXPECT_FALSE(allow(0, 4)); // both send
    EXPECT_FALSE(allow(1, 4));
    EXPECT_TRUE(allow(0, GatePolicy::Receive1));
    EXPECT_TRUE(allow(1, GatePolicy::Receive0));

    p.dramMiss(address(GatePolicy::Send0), 0);
    EXPECT_TRUE(allow(1, 4));
    EXPECT_FALSE(allow(0, 4));
}

TEST(GatePolicyTest, SslUsesIndependentPhysicalSets)
{
    GatePolicy p;
    const auto a = address(2, 15);
    for (int i = 0; i < 32; ++i)
        p.access(a, 15, 1, true);
    EXPECT_EQ(p.ssl(a, 15, 1), 31u);
    EXPECT_EQ(p.ssl(a | (1 << 20), 15, 1), 31u);
    EXPECT_EQ(p.ssl(a | (1 << 10), 15, 1), 15u);
    EXPECT_EQ(p.ssl(a, 15, 0), 15u);
    EXPECT_EQ(p.ssl(a, 14, 1), 15u);
    for (int i = 0; i < 32; ++i)
        p.access(a, 15, 1, false);
    EXPECT_EQ(p.ssl(a, 15, 1), 0u);
}

TEST(GatePolicyTest, SslSnapshotsSourceButConsultsLiveTarget)
{
    for (unsigned src = 0; src < 2; ++src) {
        GatePolicy p;
        const auto a = address(4, 10, src);
        auto decide = [&](unsigned snapshot) {
            return p.decide(GatePolicy::Ascc, a, 10, src, true, snapshot);
        };
        for (int i = 0; i < 15; ++i)
            p.access(a, 10, src, true);
        EXPECT_EQ(p.ssl(a, 10, src), 30u);
        EXPECT_FALSE(decide(30).offer);
        const auto snapshot = p.access(a, 10, src, true);
        ASSERT_EQ(snapshot, 31u);
        EXPECT_EQ(p.access(a, 10, src, false), 30u);
        EXPECT_TRUE(decide(snapshot).offer);
        EXPECT_EQ(p.access(a, 10, 1 - src, true), 16u);
        const auto d = decide(snapshot);
        EXPECT_EQ(d.targetSsl, 16u);
        EXPECT_TRUE(d.sourceSends);
        EXPECT_FALSE(d.targetReceives);
        EXPECT_FALSE(d.offer);
        EXPECT_EQ(p.access(a, 10, 1 - src, false), 15u);
        EXPECT_TRUE(decide(snapshot).offer);
    }
}

TEST(GatePolicyTest, LocalOverridesOnlyTheHomeLocalPath)
{
    GatePolicy p;
    for (int mode : {GatePolicy::Dsr, GatePolicy::Ascc,
                     GatePolicy::LocalDsr, GatePolicy::LocalSsl}) {
        const auto local = p.decide(mode, address(4, 0, 1), 0, 0, false, 15);
        EXPECT_EQ(local.bypass, mode == GatePolicy::LocalDsr ||
                                mode == GatePolicy::LocalSsl);
        EXPECT_EQ(local.offer, local.bypass);
        const auto extra = p.decide(mode, address(4), 0, 0, true, 15);
        EXPECT_FALSE(extra.bypass);
        EXPECT_FALSE(extra.offer);
    }
    EXPECT_TRUE(p.decide(GatePolicy::LocalDsr, address(GatePolicy::Send0),
                         0, 0, true, 0).offer);
    EXPECT_TRUE(p.decide(GatePolicy::LocalSsl, address(4),
                         0, 0, true, 31).offer);
}

} // namespace gem5::ruby
