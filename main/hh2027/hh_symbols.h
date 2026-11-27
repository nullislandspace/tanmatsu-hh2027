// Guest symbols: the badge firmware's own RAM, as ledmatrix.elf laid it out.
//
// The panel reads these to label what it is drawing (which mode the badge is
// in, what name it is showing, how bright it is). Nothing here is a hook for
// changing the firmware: the emulator runs assets/ledmatrix.bin exactly as
// flashed, and these addresses are only ever read, never written.
//
// From `nm ledmatrix.elf` in the firmware checkout, for the image whose md5
// matches assets/ledmatrix.bin. If that ever changes, so do these.
#pragma once
#include <stdint.h>

// The RAM window (ch643.h's second memory window).
#define HH_RAM_BASE 0x20000000u

#define HH_SYM_G_RUNNING_ITEM      0x20000039u  // ledmatrix.c: store index of what runs
#define HH_SYM_G_APP_MODE          0x2000003au  // ledmatrix.c: APP_MODE_* below
#define HH_SYM_S_LUMINANCE         0x20000029u  // ch643_ledpwm.c: the luminance PWM duty
#define HH_SYM_S_GLOBAL_BRIGHTNESS 0x2000002au  // ch643_ledpwm.c: what buttons B and D set

// webusb_protocol.h
#define HH_APP_MODE_CUSTOM        1u
#define HH_APP_MODE_FLASH_PATTERN 2u
#define HH_APP_MODE_APP           3u
#define HH_APP_MODE_NAMETAG       4u

// persist.c's record_t in RAM (s_rec): name at 16, PERSIST_NAME_LEN = 32.
#define HH_SYM_S_REC    0x20000bd8u
#define HH_REC_NAME_OFF 16u
#define HH_REC_NAME_LEN 32u
