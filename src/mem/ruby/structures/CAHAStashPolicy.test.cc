#include <gtest/gtest.h>

#include "mem/ruby/structures/CAHAStashPolicy.hh"

namespace gem5::ruby
{

static unsigned
window(StashPolicy &policy, unsigned local = 256, unsigned ddr = 200,
       unsigned dct = 100)
{
    unsigned offers = 0;
    for (unsigned i = 0; i < 256; ++i) {
        policy.demand(false, ddr);
        policy.demand(true, dct);
        if (i < local) {
            offers += policy.select(true);
        } else {
            EXPECT_TRUE(policy.select(false));
        }
        EXPECT_EQ(policy.atBoundary(), i == 255);
    }
    return offers;
}

TEST(StashPolicyTest, ProbeSwitchAndRecover)
{
    StashPolicy policy;
    EXPECT_EQ(window(policy), 16);
    EXPECT_FALSE(policy.enabled);
    EXPECT_EQ(window(policy), 16);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 256, 80), 256);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 256, 80), 256);
    EXPECT_FALSE(policy.enabled);
    EXPECT_EQ(window(policy), 16);
    EXPECT_EQ(window(policy), 16);
    EXPECT_TRUE(policy.enabled);
}

TEST(StashPolicyTest, PressureUsesBothSourcesAndOneWindow)
{
    StashPolicy policy;
    window(policy, 204); // 204 <= 4 * 52
    EXPECT_TRUE(policy.latencyPass);
    EXPECT_FALSE(policy.pressurePass);
    window(policy, 205); // 205 > 4 * 51
    EXPECT_TRUE(policy.pressurePass);
    EXPECT_FALSE(policy.enabled);
    window(policy, 205);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 128), 128);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 0), 0);
    EXPECT_FALSE(policy.enabled);
    EXPECT_EQ(window(policy), 16);
}

TEST(StashPolicyTest, RequiresSamplesAndStrictLatencyAdvantage)
{
    StashPolicy policy;
    for (int i = 0; i < 3; ++i) {
        policy.demand(false, 100);
        policy.demand(true, 99);
    }
    for (int i = 0; i < 512; ++i)
        policy.select(true);
    EXPECT_FALSE(policy.latencyPass);
    EXPECT_FALSE(policy.enabled);
    policy.demand(true, 99);
    for (int i = 0; i < 256; ++i)
        policy.select(true);
    EXPECT_FALSE(policy.latencyPass);
    policy.demand(false, 100);
    for (int i = 0; i < 512; ++i)
        policy.select(true);
    EXPECT_TRUE(policy.enabled);
    StashPolicy equal;
    window(equal, 256, 100, 100);
    window(equal, 256, 100, 100);
    EXPECT_FALSE(equal.latencyPass);
    EXPECT_FALSE(equal.enabled);
}

TEST(SdmTest, LeaderSetsDisjointAndStable)
{
    for (unsigned slice = 0; slice < 16; ++slice) {
        for (unsigned sets : {8, 16, 32, 64, 128}) {
            unsigned counts[3] = {};
            for (unsigned q = 0; q < 512; ++q) {
                const uint64_t addr = (q << 11) | (slice << 6);
                const unsigned rank = Sdm::rank(addr, slice);
                ASSERT_LT(rank, 512u);
                EXPECT_EQ(rank, Sdm::rank(addr | (1 << 10) | (1 << 20), slice));
                ++counts[Sdm::group(rank, sets)];
            }
            EXPECT_EQ(counts[Sdm::Group0], sets);
            EXPECT_EQ(counts[Sdm::Group1], sets);
            EXPECT_EQ(counts[Sdm::Follower], 512 - 2 * sets);
        }
    }
}

TEST(SdmTest, FixedPoliciesAndSwap)
{
    for (auto mode : {Sdm::AA, Sdm::AB, Sdm::BA}) {
        StashPolicy policy;
        for (unsigned i = 0; i < 512; ++i) {
            EXPECT_EQ(policy.selectSdm(mode, Sdm::Group0), mode == Sdm::BA);
            EXPECT_EQ(policy.selectSdm(mode, Sdm::Group1), mode == Sdm::AB);
            EXPECT_TRUE(policy.selectSdm(mode, Sdm::Follower));
        }
    }
}

TEST(SdmTest, NormalizedMissDifferenceAndWindowBoundaries)
{
    SdmMonitor m;
    // 8 misses in 80 reads versus 12 in 100 => H=2. With U=10,
    // R=1/6 lies in [1/7, 2/7), hence CBusy=2.
    for (int i = 0; i < 80; ++i)
        m.read(false, i < 8);
    for (int i = 0; i < 100; ++i)
        m.read(true, i < 12);
    m.fills = 20;
    m.useful = 10;
    EXPECT_FALSE(m.publish(181));
    EXPECT_EQ(m.busy, 0u);
    EXPECT_TRUE(m.publish(180));
    EXPECT_EQ(m.busy, 2u);
    EXPECT_EQ(m.encode(), 0u);
    EXPECT_FALSE(m.publish(1));
    EXPECT_EQ(m.busy, 2u);
    m.read(true, true);
    EXPECT_TRUE(m.publish(1));
    EXPECT_EQ(m.busy, 0u);
}

TEST(SdmTest, IdleTargetAndUnknownFeedback)
{
    SdmMonitor m;
    m.fills = 16;
    EXPECT_EQ(m.encode(), 0u);
    m.useful = 1;
    EXPECT_TRUE(m.publish(16));
    EXPECT_EQ(m.busy, 1u);
    m.fills = 2;
    m.read(true, true);
    EXPECT_EQ(m.encode(), 0u);
    m.read(false, false);
    EXPECT_EQ(m.encode(), 7u);
    m.read(false, true);
    m.read(true, false);
    EXPECT_EQ(m.encode(), 0u);
    m.useful = 6;
    m.read(true, false);
    EXPECT_EQ(m.encode(), 1u);
}

TEST(SdmTest, CompareHybridAndAblations)
{
    StashPolicy policy;
    policy.feedback(2);
    EXPECT_TRUE(policy.sdmVote(Sdm::SdmOnly));
    EXPECT_FALSE(policy.sdmVote(Sdm::Hybrid));
    for (unsigned i = 0; i < 4; ++i) {
        policy.demand(false, 100);
        policy.demand(true, 70);
    }
    // 3/14 < G/(G+C) = 30/130 < 2/7
    EXPECT_FALSE(policy.sdmVote(Sdm::Hybrid));
    EXPECT_TRUE(policy.sdmVote(Sdm::HybridV2));
    EXPECT_TRUE(policy.sdmVote(Sdm::LatencyOnly));
    policy.feedback(4);
    EXPECT_FALSE(policy.sdmVote(Sdm::SdmOnly));
    policy.feedback(0);
    EXPECT_FALSE(policy.sdmVote(Sdm::HybridV2));
    EXPECT_FALSE(policy.sdmVote(Sdm::SdmOnly));
    EXPECT_TRUE(policy.sdmVote(Sdm::LatencyOnly));
}

TEST(SdmTest, ForcedLeadersAndFeedbackExpiry)
{
    StashPolicy policy;
    for (unsigned w = 0; w < 4; ++w) {
        if (w < 2)
            policy.feedback(1);
        for (int i = 0; i < 254; ++i)
            EXPECT_EQ(policy.selectSdm(Sdm::SdmOnly, Sdm::Follower), w >= 2);
        EXPECT_FALSE(policy.selectSdm(Sdm::SdmOnly, Sdm::Group0));
        EXPECT_TRUE(policy.selectSdm(Sdm::SdmOnly, Sdm::Group1));
        EXPECT_TRUE(policy.atBoundary());
        EXPECT_EQ(policy.votedSystem(), w < 2);
        EXPECT_EQ(policy.enabled, w == 1 || w == 2);
    }
}

} // namespace gem5::ruby
