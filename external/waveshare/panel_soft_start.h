#ifndef PANEL_SOFT_START_H
#define PANEL_SOFT_START_H

// Charges the panel board in short pulses, switching it on in one go pulls the supply down.
void panel_soft_start(void (*set_level)(int level), void (*wait_us)(unsigned us));

#endif
