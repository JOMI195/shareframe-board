#include "panel_power.h"
#include <stdio.h>
#include <unistd.h>

// One step is one tick of the 50 MHz PWM clock. Coarser steps or a slower clock open the
// board's switch too fast.
#define STEP_NS 20
#define STEPS 1024
#define STEP_US 100
#define PERIOD_NS (STEPS * STEP_NS)

static bool write_value(const char *chip, const char *name, unsigned value)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", chip, name);
    FILE *f = fopen(path, "w");
    if (!f)
        return false;
    const bool written = fprintf(f, "%u", value) > 0;
    return fclose(f) == 0 && written;
}

static unsigned read_value(const char *chip, const char *name)
{
    char path[128];
    unsigned value = 0;
    snprintf(path, sizeof(path), "%s/%s", chip, name);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    if (fscanf(f, "%u", &value) != 1)
        value = 0;
    fclose(f);
    return value;
}

static bool is_on(const char *chip)
{
    const unsigned period = read_value(chip, "pwm0/period");
    return read_value(chip, "pwm0/enable") == 1 && period > 0 && read_value(chip, "pwm0/duty_cycle") == period;
}

bool panel_power_on(const char *pwm_chip, void (*wait_us)(unsigned us))
{
    char channel[128];
    snprintf(channel, sizeof(channel), "%s/pwm0", pwm_chip);
    if (access(channel, F_OK) != 0 && !write_value(pwm_chip, "export", 0))
        return false;
    if (is_on(pwm_chip))
        return true;

    // The kernel refuses a period below the current duty cycle.
    if (!write_value(pwm_chip, "pwm0/duty_cycle", 0) || !write_value(pwm_chip, "pwm0/period", PERIOD_NS) ||
        !write_value(pwm_chip, "pwm0/enable", 1))
        return false;
    for (unsigned step = 1; step <= STEPS; step++)
    {
        if (!write_value(pwm_chip, "pwm0/duty_cycle", step * STEP_NS))
            return false;
        wait_us(STEP_US);
    }
    return true;
}
