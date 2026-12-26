// The badge as a thing you can run: load ledmatrix.bin into emulated flash,
// step the core in slices of badge time, and keep badge time and wall time
// together (badge_pace). Platform-free on purpose, so tools/host can run the
// same code the Tanmatsu app runs.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ch643.h"
#include "rv32.h"

// assets/ledmatrix.bin, the image a WCH-Link flashes at 0x08000000.
#define HH2027_IMAGE_NAME "ledmatrix.bin"
#define HH2027_IMAGE_SIZE 25248u

// Core cycles per badge millisecond: FUNCONF_SYSTEM_CORE_CLOCK is 48 MHz, so
// ch32fun's DELAY_MS_TIME is 48000 - the number the firmware divides by.
#define BADGE_CYCLES_PER_MS 48000u

typedef struct {
    uint64_t cycles;   // core cycles since power-on: what SysTick counts
    uint64_t insns;    // instructions interpreted since power-on
    uint32_t resets;   // times the badge asked for a system reset
    uint32_t cpi;      // core cycles charged per interpreted instruction
    bool     standby;  // parked in standby()'s WFE, waiting for a wake
    bool     faulted;  // the core tripped the firmware's own fault handler
    uint32_t fault_cause;
    uint32_t fault_pc;
    uint32_t rows;  // matrix rows LEDPWM has scanned
} badge_status;

// Load the firmware image into emulated flash and power the badge on. A blank
// badge runs its factory test, so by default a factory-passed persist record
// is seeded and the badge goes straight to the name tag, like a shipped one.
bool badge_boot(const uint8_t* image, uint32_t len, bool factory_test);
// Power cycle without touching flash: what jump_to_bootloader's reset means.
void badge_reset(void);
// True while the reset went to the boot ROM (BOOT_MODE latched): the guest
// is parked and the host-side ISP (usb_bridge) owns the USB bus.
bool badge_isp_active(void);

// Run the badge until its own clock advances `virtual_ms` milliseconds.
// Returns false when the badge parked itself in standby or asked for a reset.
bool badge_run_ms(uint32_t virtual_ms);

// Keep badge time and wall time together: `wall_us` is what the last
// badge_run_ms really cost. `fixed_cpi` pins cycles_per_insn instead, which is
// what the deterministic tests use. 0 hands control back to the governor.
void badge_pace(uint64_t wall_us, uint32_t fixed_cpi);

const badge_status* badge_get_status(void);
void                badge_button(unsigned index, bool down);  // BTN1..BTN4
unsigned            badge_log(char* out, unsigned max);       // debug_output.c's printf bytes
rv32_t*             badge_cpu(void);

// What the badge thinks it is doing, read out of its own RAM (hh_symbols.h).
// Panel decoration only: reads, never writes.
unsigned badge_app_mode(void);      // HH_APP_MODE_*
unsigned badge_running_item(void);  // store index, or 0xFF for nothing
unsigned badge_brightness(void);    // 0..255, what buttons B and D change
// The owner's name from the persist record, NUL-terminated into out.
void     badge_name(char* out, unsigned max);

// The badge's own flash (store.c items, persist.c records) between power
// cycles: save it raw, and load it back before booting.
bool badge_flash_save(const char* path);
bool badge_flash_load(const char* path);
