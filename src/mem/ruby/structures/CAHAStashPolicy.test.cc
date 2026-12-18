#include <gtest/gtest.h>

#include "mem/ruby/structures/CAHAStashPolicy.hh"

namespace gem5::ruby
{

TEST(StashReuseTest, CountsOnlyResolvedOutcomes)
{
    StashReuse feedback;
    for (int i = 0; i < 63; ++i)
        feedback.observe(i < 15);
    EXPECT_EQ(feedback.hint, StashReuse::Unknown);
    feedback.observe(true);
    EXPECT_EQ(feedback.hint, StashReuse::High);
    for (int i = 0; i < 64; ++i)
        feedback.observe(i < 15);
    EXPECT_EQ(feedback.hint, StashReuse::Low);
}

static unsigned
window(StashPolicy &policy, unsigned ddr = 200, unsigned dct = 100,
       unsigned rtt = 80, bool pull = true, int hint = StashReuse::High)
{
    unsigned offers = 0;
    for (unsigned i = 0; i < 256; ++i) {
        policy.demand(false, ddr);
        policy.demand(true, dct);
        if (policy.select()) {
            ++offers;
            policy.response(pull, rtt, hint);
        }
    }
    EXPECT_TRUE(policy.atBoundary());
    return offers;
}

TEST(StashPolicyTest, ProbeSwitchAndRecover)
{
    StashPolicy policy;
    EXPECT_EQ(window(policy), 16);
    EXPECT_FALSE(policy.enabled);
    EXPECT_EQ(window(policy), 16);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 80), 256);
    EXPECT_TRUE(policy.enabled);
    EXPECT_EQ(window(policy, 80), 256);
    EXPECT_FALSE(policy.enabled);
    EXPECT_EQ(window(policy), 16);
    EXPECT_EQ(window(policy), 16);
    EXPECT_TRUE(policy.enabled);
}

TEST(StashPolicyTest, RequiresBothPathsReusesAndAcceptances)
{
    StashPolicy noDct, lowReuse, refused, congested;
    for (int i = 0; i < 1024; ++i) {
        noDct.demand(false, 200);
        if (noDct.select())
            noDct.response(true, 40, StashReuse::High);
    }
    EXPECT_FALSE(noDct.enabled);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(window(lowReuse, 200, 100, 40, true, StashReuse::Low), 16);
        EXPECT_EQ(window(refused, 200, 100, 40, false), 16);
        EXPECT_EQ(window(congested, 200, 180, 160), 16);
    }
}

} // namespace gem5::ruby
