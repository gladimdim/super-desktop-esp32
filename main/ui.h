#pragma once

#include <stdbool.h>

// Without touch, the BOOT button drives the UI: press = next, hold = select.
void ui_start(bool has_touch);
