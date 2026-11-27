// What the emulator puts on the Tanmatsu's screen: the badge as the badge
// would look on a desk, drawn from what LEDPWM last scanned, plus a panel
// saying what the emulated core is doing.
//
// It draws a frame; it never touches the emulator. `pressed` is a bitmask of
// the four buttons the host is holding (bit0 = BTN1), so the screen can show
// which of the badge's buttons a key press went to.
#pragma once
#include "badge.h"
#include "ch643.h"
#include "pax_gfx.h"

// Draw the whole screen into fb.
void badge_view_draw(pax_buf_t* fb, const ch643_screen* screen, const badge_status* status, unsigned pressed);
