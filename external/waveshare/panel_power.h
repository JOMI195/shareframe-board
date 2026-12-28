#ifndef PANEL_POWER_H
#define PANEL_POWER_H

#include <stdbool.h>

// Raises the panel board's supply slowly through the PWM channel on its power pin: switched on
// at once, its capacitors pull the Pi's supply down far enough to reset it.
// Leaves a board that is already on alone. False when the channel is missing or refuses.
bool panel_power_on(const char *pwm_chip, void (*wait_us)(unsigned us));

#endif
