#pragma once
#include <stdbool.h>

// TinyUSB bridge presenting the guest badge as USB 1209:d643 on the
// Tanmatsu's single USB PHY. The caller must stop the debug console and
// select the device PHY (graceloader_usb_phy_select(1)) before
// usb_bridge_start(), and must select the debug PHY before restarting
// the debug console after usb_bridge_stop().
// Host bulk OUT packets are queued from the TinyUSB task and delivered
// to the guest by usb_bridge_pump() from the main loop; guest EP1
// packets drained by the guest are sent back the same way.
bool usb_bridge_start(void);
void usb_bridge_stop(void);
bool usb_bridge_active(void);
void usb_bridge_pump(void);
