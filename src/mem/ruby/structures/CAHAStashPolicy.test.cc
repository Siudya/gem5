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

} // namespace gem5::ruby
