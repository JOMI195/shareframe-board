#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

extern "C" {
#include "panel_power.h"
}

namespace fs = std::filesystem;

namespace
{
std::string chip;
std::vector<unsigned> duties;
unsigned waitedUs;

unsigned value(const std::string& name)
{
    unsigned v = 0;
    std::ifstream(chip + "/pwm0/" + name) >> v;
    return v;
}

void set(const std::string& name, const unsigned v) { std::ofstream(chip + "/pwm0/" + name) << v; }

void wait(const unsigned us)
{
    duties.push_back(value("duty_cycle"));
    waitedUs += us;
}

class PanelPowerTest : public testing::Test
{
protected:
    void SetUp() override
    {
        chip = (fs::temp_directory_path() / ("panel-power-" + std::to_string(::getpid()))).string();
        fs::create_directories(chip + "/pwm0");
        for (const auto* name : {"duty_cycle", "period", "enable"})
            set(name, 0);
        duties.clear();
        waitedUs = 0;
    }

    void TearDown() override { fs::remove_all(chip); }
};
}

TEST_F(PanelPowerTest, PowerRisesInSmallEvenStepsAndThenStaysOn)
{
    ASSERT_TRUE(panel_power_on(chip.c_str(), wait));

    ASSERT_GE(duties.size(), 1000u);
    const unsigned period = value("period");
    unsigned last = 0;
    for (const unsigned duty : duties)
    {
        ASSERT_GT(duty, last);
        ASSERT_LE(duty - last, period / 1000) << "a bigger step opens the switch too fast";
        last = duty;
    }
    EXPECT_EQ(value("duty_cycle"), period);
    EXPECT_EQ(value("enable"), 1u);
    EXPECT_GE(waitedUs, 100'000u);
    EXPECT_LE(waitedUs, 500'000u);
}

TEST_F(PanelPowerTest, ABoardThatIsAlreadyOnIsLeftAlone)
{
    ASSERT_TRUE(panel_power_on(chip.c_str(), wait));
    duties.clear();

    EXPECT_TRUE(panel_power_on(chip.c_str(), wait));
    EXPECT_TRUE(duties.empty());
}

TEST_F(PanelPowerTest, ARampThatWasCutShortStartsOver)
{
    set("period", 20480);
    set("duty_cycle", 4000);
    set("enable", 1);

    ASSERT_TRUE(panel_power_on(chip.c_str(), wait));
    EXPECT_LT(duties.front(), 100u);
    EXPECT_EQ(value("duty_cycle"), value("period"));
}

TEST_F(PanelPowerTest, AMissingChannelIsReported)
{
    EXPECT_FALSE(panel_power_on((chip + "/none").c_str(), wait));
    EXPECT_TRUE(duties.empty());
}
