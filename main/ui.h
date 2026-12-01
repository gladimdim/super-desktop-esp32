#pragma once

#include <stdbool.h>

// Starts the LVGL UI and SUPER DESKTOP client.
// Without touch, the BOOT button drives all screens:
//   list:        1x = next row, 2x = quick replies / open setup, hold = talk / select setup
//   detail:      1x = next reply, 2x = back, hold = send
//   setup:       1x = next PC/action, 2x = back, hold = select
//   pair / wifi: 2x or hold = cancel
// Holding BOOT while powering on opens the Setup screen directly.
void ui_start(bool has_touch);
