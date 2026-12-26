// The CH643Q as ledmatrix.bin sees it: guest memory, the peripherals the
// badge firmware actually touches, and the LEDPWM row scan that lights the
// matrix. The interpreter's peripheral callbacks get no self pointer, so
// this module holds one machine (see badge.c for loading and slicing).
//
// Register layouts come from the firmware checkout's
// ch32fun/ch32fun/ch32x03xhw.h and ch643_ledpwm_registers.h: the CH643
// shares the CH32X03x's memory map, PFIC and FPEC.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "rv32.h"

#define CH643_FLASH_SIZE 0x10000u   // 62K of it; 0x00000000 and 0x08000000 are the same array
#define CH643_RAM_SIZE   0x5000u    // 20K: firmware 8K (_eusrstack = 0x20002000) + app RAM 0x20002000..0x20005000
#define CH643_CORE_HZ    48000000u  // HSI, no PLL (funconfig.h's HSI_VALUE)

// PFIC interrupt numbers (ch32x03xhw.h's IRQn_Type)
#define CH643_IRQ_LEDPWM    19  // LEDPWM_IRQn == RCC_IRQn: one row of the matrix done
#define CH643_IRQ_TIM2      38  // the infrared carrier
#define CH643_IRQ_EXTI25_16 41  // the infrared receiver
#define CH643_IRQ_USBFS     45
// EXTI is split into three IRQs by line number: 0..7, 8..15 and 16..25.
#define CH643_IRQ_EXTI7_0   20
#define CH643_IRQ_EXTI15_8  40

#define LED_MATRIX_ROWS 16
#define LED_MATRIX_COLS 24
#define CH643_BUTTONS   4  // BTN1=PB20 BTN2=PC4 BTN3=PC5 BTN4=PB18 (buttons.c)

// What the row scan loaded, straight out of the DMA words LEDPWM auto-loads:
// per-row PWM duties (already gamma'd by the firmware) and the luminance
// byte that dims the whole row.
typedef struct {
    uint8_t  duty[LED_MATRIX_ROWS][LED_MATRIX_COLS];
    uint8_t  luminance[LED_MATRIX_ROWS];
    uint32_t rows_captured;
} ch643_screen;

// Power on: RAM and peripherals reset, flash is left as it is, pc = 0.
void     ch643_power_on(void);
// The badge's own flash image, loaded at 0x00000000 (the two mirrors are one
// array, so this also fills 0x08000000.. where store.c and persist.c live).
void     ch643_load_flash(const uint8_t* image, uint32_t len);
uint8_t* ch643_flash(void);  // the flash array, for saving and seeding

rv32_t*   ch643_cpu(void);
rv32_stop ch643_run(uint64_t insns);
bool      ch643_needs_reset(void);  // jump_to_bootloader asked for a system reset
// True when FLASH->STATR was written with BOOT_MODE before the reset: the
// reset goes to the boot ROM (host-side ISP), not to user flash.
bool      ch643_boot_mode(void);
// Something the parked core would wake for: an EXTI event or an enabled,
// pending interrupt. Used to decide whether standby()'s WFE can return.
bool      ch643_wake_pending(void);

void                ch643_set_button(unsigned index, bool down);
const ch643_screen* ch643_screen_state(void);

// Host-side debugging: the raw RAM and LEDPWM register windows, so a tool can
// check what the firmware wrote against what the row scan captured.
uint8_t*       ch643_ram(void);
const uint8_t* ch643_ledpwm_regs(void);
uint64_t       ch643_next_row_cycle(void);

// One write to a modelled peripheral, tagged with the guest PC that did it.
typedef struct {
    uint32_t pc;
    uint16_t off;
    uint8_t  size;
    uint32_t value;
} ch643_reg_write;
// The most recent LEDPWM writes, oldest first; *count gets how many.
const ch643_reg_write* ch643_ledpwm_writes(unsigned* count);

// Bytes the firmware sent to the debug module (debug_output.c). Copies out
// what has arrived and clears it; returns the length.
unsigned ch643_debug_take(char* out, unsigned max);

// USBFS host side: deliver a host bulk OUT packet into the guest's endpoint
// buffer and raise IRQ 45, as the hardware would.
bool ch643_usbfs_host_out(unsigned ep, const uint8_t* data, unsigned len);
// Take a drained bulk IN packet (guest USBFS_SendEndpoint). False if empty.
// Returns the packet length, 0 if empty.
unsigned ch643_usbfs_take_tx(unsigned ep, uint8_t* out, unsigned max);
// Raise the USB bus-reset interrupt flag (host bus reset).
void ch643_usbfs_bus_reset(void);

// Peripheral addresses that fell through to the catch-all register file.
// Copies out at most `max` of them and returns how many.
unsigned ch643_stray_report(uint32_t* out, unsigned max);
