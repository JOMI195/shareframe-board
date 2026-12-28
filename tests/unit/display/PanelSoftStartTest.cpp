#include <gtest/gtest.h>
#include <vector>

extern "C" {
#include "panel_soft_start.h"
}

namespace
{
struct Step
{
    int level;
    unsigned us;
};
std::vector<Step> steps;

void setLevel(const int level) { steps.push_back({level, 0}); }
void wait(const unsigned us) { steps.back().us += us; }
}

TEST(PanelSoftStartTest, PowerArrivesInShortGrowingPulsesAndThenStaysOn)
{
    steps.clear();
    panel_soft_start(setLevel, wait);

    ASSERT_GT(steps.size(), 10u);
    unsigned total = 0;
    unsigned lastOn = 0;
    for (size_t i = 0; i + 1 < steps.size(); ++i)
    {
        total += steps[i].us;
        EXPECT_EQ(steps[i].level, i % 2 == 0 ? 1 : 0);
        if (steps[i].level == 1)
        {
            EXPECT_GE(steps[i].us, lastOn);
            lastOn = steps[i].us;
        }
        else
            EXPECT_GE(steps[i].us, 400u) << "the switch needs time to close between two pulses";
    }
    EXPECT_LE(steps.front().us, 5u) << "the first pulse meets empty capacitors";
    EXPECT_EQ(steps.back().level, 1);
    EXPECT_LT(total, 100'000u);
}
