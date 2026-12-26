// What the emulator puts on the Tanmatsu's screen: the badge as the badge
// would look on a desk, drawn from what LEDPWM last scanned, plus a panel
// saying what the emulated core is doing.
//
// It draws a frame; it never touches the emulator. `pressed` is a bitmask of
// the four buttons the host is holding (bit0 = BTN1), so the screen can show
// which of the badge's buttons a key press went to.
#pragma once
#include <stdbool.h>
#include "badge.h"
#include "ch643.h"
#include "hh_raster.h"

// Lay the screen out for fb and render the static picture into the back
// buffer. Call it once, after fb's size, orientation and byte order are final.
void badge_view_init(hh_fb_t const* fb);

// Say which interface the USB PHY currently serves, so the panel can show it.
void badge_view_set_usb_bridge(bool active);

// Start a frame: queue the PPA copy that puts the static picture over the
// whole of fb, and nothing else. Call it as early in the frame as possible --
// the copy runs while the emulated core runs.
void badge_view_blank(hh_fb_t* fb, const badge_status* status);

// Finish the frame: wait for that copy, then ink what moved -- the cells this
// scan lit and any button being held. If the copy is not available this redraws
// the whole picture by hand instead.
void badge_view_draw(hh_fb_t* fb, const ch643_screen* screen, unsigned pressed);
