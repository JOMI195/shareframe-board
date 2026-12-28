#include "panel_soft_start.h"

#define PULSES_PER_WIDTH 8
#define PAUSE_US 500

void panel_soft_start(void (*set_level)(int level), void (*wait_us)(unsigned us))
{
    static const unsigned widths_us[] = {1, 5, 15, 50, 150};

    for (unsigned w = 0; w < sizeof(widths_us) / sizeof(widths_us[0]); w++)
        for (int n = 0; n < PULSES_PER_WIDTH; n++)
        {
            set_level(1);
            wait_us(widths_us[w]);
            set_level(0);
            wait_us(PAUSE_US);
        }
    set_level(1);
}
