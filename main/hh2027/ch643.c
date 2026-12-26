// The CH643Q, modelled at the register level. See ch643.h.
//
// Modelled for real: the two flash mirrors and RAM, GPIO (so the buttons read
// the way buttons.c expects), the PFIC (so the row ISR fires), SysTick (so
// Delay_Ms and the main loop's elapsed_ms work), LEDPWM (whose row scan is
// what the matrix actually shows), the FPEC (store.c and persist.c write
// their own flash), EXTI (the standby wake), DMA1 channel 7 (fsusb.c's fast
// copy) and the debug module's two words (debug_output.c).
//
// ADC1 (so Vsense_Init's calibration and vsense_measure's EOC poll complete),
// Everything else is a register file: a read returns what was last written,
// so a peripheral nobody modelled behaves like a lazy one instead of faulting
// or hanging. ch643_stray_report() lists the addresses that fell through to
// the catch-all, which is how this list grew.
#include "ch643.h"
#include <string.h>
#include <stdarg.h>
#include <stdio.h>

// --- addresses (ch32fun/ch32fun/ch32x03xhw.h) -------------------------------

#define TIM2_BASE    0x40000000u
#define PWR_BASE     0x40007000u
#define AFIO_BASE    0x40010000u
#define EXTI_BASE    0x40010400u
#define GPIOA_BASE   0x40010800u
#define GPIOB_BASE   0x40010C00u
#define GPIOC_BASE   0x40011000u
#define GPIOD_BASE   0x40011400u
#define ADC1_BASE    0x40012400u
#define DMA1_BASE    0x40020000u
#define RCC_BASE     0x40021000u
#define FPEC_BASE    0x40022000u
#define USBFS_BASE   0x40023400u
// USBFS (USBFS_TypeDef offsets): BASE_CTRL 0, UDEV_CTRL 1, INT_EN 2,
// DEV_ADDR 3, INT_FG 6 (write-to-clear; read = INT_FG | INT_ST),
// INT_ST 7, RX_LEN 8 (u16), UEP*_DMA 0x10+4*ep, UEP*_TLEN 0x20+4*ep,
// UEP*_CTRL_H 0x22+4*ep. FG bits: BUS_RST 0x01, TRANSFER 0x02,
// SUSPEND 0x04. INT_ST bits: token 3<<12 (OUT 0, IN 2), ep 0xf<<8,
// TOG_OK 1<<14. INT_EN: BUS_RST 0x01, TRANSFER 0x02, SUSPEND 0x04.
#define USBFS_INT_FG_OFF   6u
#define USBFS_INT_ST_OFF   7u
#define USBFS_RX_LEN_OFF   8u
#define USBFS_INT_EN_OFF   2u
#define USBFS_BASE_CTRL_OFF 0u
#define USBFS_UDEV_CTRL_OFF 1u
#define USBFS_DEV_PU_EN    0x20u
#define USBFS_INT_BUSY     0x08u
#define USBFS_DMA_EN       0x01u
#define USBFS_PD_DIS      0x80u
#define USBFS_PORT_EN     0x01u
#define USBFS_UIF_BUS_RST  0x01u
#define USBFS_UIF_TRANSFER  0x02u
#define USBFS_UIF_SUSPEND  0x04u
#define USBFS_UIE_BUS_RST  0x01u
#define USBFS_UIE_TRANSFER  0x02u
#define USBFS_UIE_SUSPEND  0x04u
#define USBFS_TOKEN_IN     0x02u
#define USBFS_TOG_OK      (1u << 6)  // INT_ST byte: token bits 4-5, ep bits 0-3, TOG_OK bit 6
#define USBFS_UEP_T_RES_ACK 0u
#define USBFS_UEP_T_RES_MASK 0x03u
#define USBFS_RESET_SIE   0x04u
#define USBFS_CLR_ALL     0x02u
#define USBFS_EP_MAX      8
#define USBFS_EP_BUF_MAX  64
#define LEDPWM_BASE  0x40026800u
#define PFIC_BASE    0xE000E000u
#define SYSTICK_BASE 0xE000F000u
#define DMDATA0_ADDR 0xE0000380u

#define FLASH_STATR_BSY      0x01u
#define FLASH_STATR_EOP      0x20u
#define FLASH_STATR_WRPRTERR 0x10u
#define FLASH_STATR_BOOT_MODE 0x4000u
#define FLASH_CTLR_STRT      0x40u
#define FLASH_CTLR_LOCK      0x80u
#define FLASH_CTLR_FLOCK     0x8000u
#define FLASH_CTLR_FTPG      0x10000u
#define FLASH_CTLR_FTER      0x20000u
#define FLASH_CTLR_BUFRST    0x80000u
#define FLASH_CTLR_BUFLOAD   0x40000u
#define FLASH_KEY1           0x45670123u
#define FLASH_KEY2           0xCDEF89ABu
#define FLASH_PAGE_SIZE      256u

// TIM2, as infrared.c uses it
#define TIM_CEN 0x0001u
#define TIM_UIE 0x0001u
#define TIM_UIF 0x0001u

// ADC1 (ADC_TypeDef, ch32fun/ch32x03xhw.h): STATR, CTLR2, RDATAR
#define ADC_STATR_EOC         0x02u
#define ADC_CTLR2_CAL         0x04u
#define ADC_CTLR2_RSTCAL      0x08u
#define ADC_CTLR2_SWSTART     0x00400000u
#define ADC_VREFINT_RDATAR    1329u  // Vrefint channel at ~3.7 V supply: 1200*4096/1329

// PFIC->SCTLR
#define PFIC_SLEEPDEEP 2u
#define PFIC_SYSRST    31u

// mstatus.MIE, the master interrupt enable the PFIC checks before vectoring.
#define HH_MSTATUS_MIE 8u

// One row of the matrix: 256 color-PWM steps of 64 luminance-PWM cycles
// (LED_CYCLE_CFG = CLK_FREQ(1) | INTEN_CYC(2)); a frame is 16 rows. Only
// smoothness depends on this number, the main loop paces itself with Delay_Ms.
#define LEDPWM_ROW_CYCLES 16384u
#define LEDPWM_DMA_WORDS  (LED_MATRIX_COLS / 3)
#define LEDPWM_SWITCH_OE  16  // LEDPWM_SWITCH's pwm_oe bit

// --- the machine ------------------------------------------------------------

typedef struct {
    uint32_t cfglr, cfghr, cfgxr;  // pin modes: 0..7 CFGLR, 8..15 CFGHR, 16..23 CFGXR
    uint32_t outdr;                // output level, and the pull direction of an input
    uint32_t held_low;             // pins something external pulls low (a pressed button)
} gpio_t;

typedef struct {
    uint8_t reg[0x1C];
    bool    scanning;
} ledpwm_t;

typedef struct {
    uint8_t reg[0x58];  // ADC_TypeDef: STATR .. WDTR3
} adc_t;

// Every write to the LEDPWM window, newest last, with the guest PC that did
// it: the row scan is the only thing that should touch SWITCH/DMA, so this
// says which instruction is really behind an unexpected register value.
#define LEDPWM_LOG 32
typedef struct {
    ch643_reg_write at[LEDPWM_LOG];
    unsigned        seen;
    unsigned        next;  // where the next entry goes
} ledpwm_log_t;

typedef struct {
    uint32_t actlr, statr, ctlr, addr, obr, wpr, keyr, modekeyr, boot_modekeyr;
    uint32_t obkeyr;
    bool     unlocked;
    bool     erase_pending;  // FTER set, erase on STRT once ADDR is in place
} fpec_t;

typedef struct {
    uint32_t ienr[8], ipr[8];
    uint32_t sctlr, cfgr, ithresdr, gisr;
    uint32_t vtfaddr[4];
    uint8_t  vprior[256];
} pfic_t;

typedef struct {
    uint32_t intenr, evenr, rtenr, ftenr, swievr, intfr;
} exti_t;

typedef struct {
    uint32_t cfgr, cntr, paddr, maddr;
} dma7_t;

typedef struct {
    uint8_t  reg[0x64];
    uint64_t next_cycle;
    bool     running;  // CEN set and the update interrupt enabled: irq_poll counts periods
} tim2_t;

typedef struct {
    uint32_t ctlr, sr, cmpl, cmph;
} systick_t;

typedef struct {
    uint8_t  reg[0x200];        // stored register values (INT_FG/INT_ST/RX_LEN are virtual)
    uint16_t intfg;             // interrupt flags (low byte)
    uint16_t intst;             // INT_ST byte (high byte of combined INT_FG read)
    uint16_t rx_len;           // last bulk OUT length
    uint8_t  tx_buf[USBFS_EP_MAX][USBFS_EP_BUF_MAX];  // drained IN data per endpoint
    uint16_t tx_len[USBFS_EP_MAX];
    bool     tx_ready[USBFS_EP_MAX];
    // Derived state from BASE_CTRL / UDEV_CTRL / UEP*_MOD writes.
    bool     dev_pu_en, int_busy, dma_en;
    bool     port_en, pd_dis;
    bool     ep_rx_en[USBFS_EP_MAX], ep_tx_en[USBFS_EP_MAX];
} usbfs_t;

// Anything not modelled: a small write-then-read-back register file, so an
// unexpected peripheral access behaves like a slow one rather than faulting.
#define STRAY_SLOTS 64
typedef struct {
    uint32_t addr[STRAY_SLOTS];
    uint32_t value[STRAY_SLOTS];
    unsigned seen;
} stray_t;

static struct {
    uint8_t flash[CH643_FLASH_SIZE];
    uint8_t ram[CH643_RAM_SIZE];
    rv32_t  cpu;

    gpio_t       gpio[4];  // A, B, C, D
    adc_t        adc;
    ledpwm_t     ledpwm;
    ledpwm_log_t ledpwm_writes;
    fpec_t       fpec;
    pfic_t       pfic;
    exti_t       exti;
    dma7_t       dma7;
    tim2_t       tim2;
    systick_t    systick;
    stray_t      stray;

    usbfs_t      usbfs;
    uint8_t      regfile[0x1100];
    ch643_screen screen;
    uint64_t     next_row_cycle;

    uint8_t buttons;  // bit i = BTN(i+1) held down
    bool    needs_reset;
    bool    boot_mode;  // FLASH->STATR BOOT_MODE latched before SYSRST

    char     debug[512];
    unsigned debug_len;
    uint32_t dmdata1;
} m;

// The peripheral regions nobody models, as plain storage.
static const struct {
    uint32_t base;
    uint16_t size;
    uint16_t off;
} s_regfile[] = {
    {0x40000400, 0x400, 0x0000},  // TIM3
    {0x40007000, 0x40, 0x0400},   // PWR
    {0x40010000, 0x40, 0x0440},   // AFIO
    {0x40012400, 0x400, 0x0480},  // ADC1/TKey, TIM1, SPI1, USART1
    {0x40020000, 0x100, 0x0880},  // DMA1 and its channels (channel 7 is modelled)
    {0x40021000, 0x40, 0x0980},   // RCC
    {0x40023000, 0x100, 0x09c0},  // CRC
    {0x40023800, 0x40, 0x0cc0},   // EXTEN
    {0x40026000, 0x100, 0x0d00},  // OPA
    {0x40026400, 0x100, 0x0e00},  // AWU
    {0x40026c00, 0x200, 0x0f00},  // PIOC, USBPD
};

// --- little helpers ---------------------------------------------------------

static uint8_t* ram_at(uint32_t addr, unsigned len) {
    if (addr >= 0x20000000u && addr - 0x20000000u + len <= CH643_RAM_SIZE) return m.ram + (addr - 0x20000000u);
    return 0;
}

static uint32_t ram_read32(uint32_t addr) {
    const uint8_t* p = ram_at(addr, 4);
    if (!p) return 0;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t word_at(const uint8_t* p, uint32_t off, unsigned size) {
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++) v |= (uint32_t)p[off + i] << (8 * i);
    return v;
}

static void word_put(uint8_t* p, uint32_t off, unsigned size, uint32_t value) {
    for (unsigned i = 0; i < size; i++) p[off + i] = (uint8_t)(value >> (8 * i));
}

static uint32_t mask_for(unsigned size) {
    return size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
}

// --- GPIO -------------------------------------------------------------------

static unsigned gpio_mode(const gpio_t* g, unsigned pin) {
    if (pin < 8) return (g->cfglr >> (pin * 4)) & 0xF;
    if (pin < 16) return (g->cfghr >> ((pin - 8) * 4)) & 0xF;
    return (g->cfgxr >> ((pin - 16) * 4)) & 0xF;
}

// A pin whose mode bits [1:0] are not 00 is driven. An input reads its pull
// (OUTDR picks pull-up vs pull-down for GPIO_CFGLR_IN_PUPD) unless something
// external is holding it; a floating input reads low, which is what
// power.c's VBUS pin expects.
static uint32_t gpio_indr(const gpio_t* g) {
    uint32_t v = 0;
    for (unsigned pin = 0; pin < 24; pin++) {
        uint32_t bit  = 1u << pin;
        unsigned mode = gpio_mode(g, pin);
        if (mode & 3u) {
            if (g->outdr & bit) v |= bit;
        } else if (!(g->held_low & bit) && mode == 8u && (g->outdr & bit)) {
            v |= bit;
        }
    }
    return v;
}

static uint32_t gpio_read(unsigned port, uint32_t off, unsigned size) {
    const gpio_t* g = &m.gpio[port];
    uint32_t      word;
    switch (off & ~3u) {
        case 0x00:
            word = g->cfglr;
            break;
        case 0x04:
            word = g->cfghr;
            break;
        case 0x08:
            word = gpio_indr(g);
            break;
        case 0x0c:
            word = g->outdr;
            break;
        case 0x1c:
            word = g->cfgxr;
            break;
        default:
            word = 0;
            break;  // BSHR/BCR/LCKR/BSXR are write-only
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void gpio_write(unsigned port, uint32_t off, unsigned size, uint32_t value) {
    gpio_t* g = &m.gpio[port];
    if (size != 4) {  // the firmware only ever writes these whole
        uint32_t* field = 0;
        switch (off) {
            case 0x00:
                field = &g->cfglr;
                break;
            case 0x04:
                field = &g->cfghr;
                break;
            case 0x0c:
                field = &g->outdr;
                break;
            case 0x1c:
                field = &g->cfgxr;
                break;
            default:
                return;
        }
        uint32_t shift = (off & 3u) * 8;
        *field         = (*field & ~(mask_for(size) << shift)) | ((value & mask_for(size)) << shift);
        return;
    }
    switch (off) {
        case 0x00:
            g->cfglr = value;
            break;
        case 0x04:
            g->cfghr = value;
            break;
        case 0x0c:
            g->outdr = value;
            break;
        case 0x10:  // BSHR: set the low 16 pins, clear the high 16
        case 0x20:  // BSXR: the same for pins 16..23
            g->outdr |= value & 0xFFFFu;
            g->outdr &= ~(value >> 16);
            break;
        case 0x14:  // BCR: the pull direction, which OUTDR also carries
            g->outdr &= ~(value & 0xFFFFu);
            g->outdr |= value >> 16;
            break;
        case 0x1c:
            g->cfgxr = value;
            break;
        default:
            break;
    }
}


// --- ADC1 -------------------------------------------------------------------

// CTLR2's CAL/RSTCAL/SWSTART are momentary: hardware clears them as the
// operation completes. A plain read-back register file would spin forever
// in Vsense_Init's calibration polls and in vsense_measure's EOC poll.
// SWSTART completes instantly here: STATR gets EOC and RDATAR the
// Vrefint channel's reading at a nominal 3.7 V supply. Reading RDATAR
// clears EOC, as on hardware.
static uint32_t adc_read(uint32_t off, unsigned size) {
    uint32_t word = word_at(m.adc.reg, off & ~3u, 4);
    if ((off & ~3u) == 0x4c) {  // RDATAR
        word_put(m.adc.reg, 0, 4, word_at(m.adc.reg, 0, 4) & ~ADC_STATR_EOC);
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void adc_write(uint32_t off, unsigned size, uint32_t value) {
    word_put(m.adc.reg, off, size, value);
    if ((off & ~3u) != 0x08 || size != 4) return;  // CTLR2, whole
    uint32_t ctlr2 = word_at(m.adc.reg, 0x08, 4);
    if (ctlr2 & ADC_CTLR2_SWSTART) {
        word_put(m.adc.reg, 0, 4, word_at(m.adc.reg, 0, 4) | ADC_STATR_EOC);
        word_put(m.adc.reg, 0x4c, 4, ADC_VREFINT_RDATAR);
    }
    word_put(m.adc.reg, 0x08, 4, ctlr2 & ~(ADC_CTLR2_CAL | ADC_CTLR2_RSTCAL | ADC_CTLR2_SWSTART));
}

// --- LEDPWM -----------------------------------------------------------------

// The row LEDPWM is about to scan, read straight out of the DMA buffer it was
// just pointed at.
static void ledpwm_capture(unsigned row) {
    uint32_t addr = (uint32_t)m.ledpwm.reg[0x18] | ((uint32_t)m.ledpwm.reg[0x19] << 8);
    if (addr < CH643_RAM_SIZE) addr += 0x20000000u;  // the firmware stores (uint16_t)(uintptr_t)buf
    for (unsigned g = 0; g < LEDPWM_DMA_WORDS; g++) {
        uint32_t word              = ram_read32(addr + g * 4);
        // docs/LEDPWM_MATRIX.md: word g holds luminance, then the duty of
        // PA[g], PA[g+8] and PA[g+16] -- and a column *is* a PA pin.
        m.screen.duty[row][g]      = (uint8_t)(word >> 8);
        m.screen.duty[row][g + 8]  = (uint8_t)(word >> 16);
        m.screen.duty[row][g + 16] = (uint8_t)(word >> 24);
        m.screen.luminance[row]    = (uint8_t)word;
    }
    m.screen.rows_captured++;
}

static uint32_t ledpwm_read(uint32_t off, unsigned size) {
    // DISP_STAT: IF_INHIBIT is the row-done flag, INHIBIT_CTRL says it is safe
    // to reload COM_SEL/DMA, which it always is here.
    if (off == 0x10) return 0x10;
    uint32_t word = word_at(m.ledpwm.reg, off & ~3u, 4);
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void ledpwm_write(uint32_t off, unsigned size, uint32_t value) {
    word_put(m.ledpwm.reg, off, size, value);
    ledpwm_log_t* log  = &m.ledpwm_writes;
    log->at[log->next] = (ch643_reg_write){m.cpu.pc, (uint16_t)off, (uint8_t)size, value};
    log->next          = (log->next + 1) % LEDPWM_LOG;
    if (log->seen < LEDPWM_LOG) log->seen++;
    if (off != 0x00 || size != 4) return;
    if (value & (1u << LEDPWM_SWITCH_OE)) {
        unsigned row = value & 0x0Fu;  // s_com_sel_for_row is 0x10 | row
        if (row < LED_MATRIX_ROWS) ledpwm_capture(row);
        m.ledpwm.scanning = true;
        m.next_row_cycle  = m.cpu.cycles + LEDPWM_ROW_CYCLES;
    } else {  // LEDMatrix_Deinit writes SWITCH = 0
        m.ledpwm.scanning = false;
    }
}

// --- PFIC -------------------------------------------------------------------

static bool irq_enabled(unsigned irq) {
    return (m.pfic.ienr[irq >> 5] >> (irq & 31)) & 1u;
}

static void irq_pend(unsigned irq) {
    m.pfic.ipr[irq >> 5] |= 1u << (irq & 31);
}
static void irq_clear(unsigned irq) {
    m.pfic.ipr[irq >> 5] &= ~(1u << (irq & 31));
}

static uint32_t pfic_read(uint32_t off, unsigned size) {
    uint32_t word = 0;
    switch (off & ~3u) {
        case 0x00:
            word = 0;
            break;  // ISR: which IRQ is running (not modelled)
        case 0x20:
            word = m.pfic.ipr[(off >> 2) - 8];
            break;  // IPR: pending
        case 0x40:
            word = m.pfic.ithresdr;
            break;
        case 0x48:
            word = m.pfic.cfgr;
            break;
        case 0x4c:
            word = m.pfic.gisr;
            break;
        case 0x60:
            word = m.pfic.vtfaddr[((off - 0x60) >> 2)];
            break;
        case 0xd10:
            word = m.pfic.sctlr;
            break;
        default:
            break;  // IENR/IRER/IPSR/IPRR are write-only
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void pfic_write(uint32_t off, unsigned size, uint32_t value) {
    unsigned n;
    if (size < 4) value <<= (off & 3u) * 8;  // sub-word writes shift into the word
    if (off >= 0x100 && off < 0x120) {  // IENR: a write sets the enable bits
        n              = (off - 0x100) >> 2;
        m.pfic.ienr[n] |= value;
        return;
    }
    if (off >= 0x180 && off < 0x1a0) {  // IRER
        n               = (off - 0x180) >> 2;
        m.pfic.ienr[n] &= ~value;
        return;
    }
    if (off >= 0x200 && off < 0x220) {  // IPSR: set pending
        n              = (off - 0x200) >> 2;
        m.pfic.ipr[n] |= value;
        return;
    }
    if (off >= 0x280 && off < 0x2a0) {  // IPRR: clear pending
        n              = (off - 0x280) >> 2;
        m.pfic.ipr[n] &= ~value;
        return;
    }
    switch (off) {
        case 0x40:
            m.pfic.ithresdr = value;
            break;
        case 0x48:
            m.pfic.cfgr = value;
            break;
        case 0xd10:
            m.pfic.sctlr = value;
            if (value & (1u << PFIC_SYSRST)) m.needs_reset = true;  // jump_to_bootloader
            break;
        default:
            break;
    }
}

// --- FPEC (the badge's own flash: store.c and persist.c) ---------------------

// FPEC register reads, so a sub-word write can splice itself into the word.
static uint32_t fpec_read(uint32_t off, unsigned size) {
    uint32_t word;
    switch (off & ~3u) {
        case 0x00:
            word = m.fpec.actlr;
            break;
        case 0x0c:
            word = m.fpec.statr;
            break;
        case 0x10:
            word = m.fpec.ctlr;
            break;
        case 0x14:
            word = m.fpec.addr;
            break;
        case 0x1c:
            word = m.fpec.obr;
            break;
        case 0x20:
            word = m.fpec.wpr;
            break;
        default:
            word = 0;
            break;  // KEYR/OBKEYR/MODEKEYR/BOOT_MODEKEYR are write-only
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

// The firmware programs by writing the words straight into the flash mirror
// and committing them at STRT, and it always erases the page first, so the
// writes can land in the flash array as they happen.
static void fpec_write(uint32_t off, unsigned size, uint32_t value) {
    if (size != 4) {  // splice a sub-word write into the register it lives in
        uint32_t aligned = off & ~3u, shift = (off & 3u) * 8, mask = mask_for(size);
        fpec_write(aligned, 4, (fpec_read(aligned, 4) & ~(mask << shift)) | ((value & mask) << shift));
        return;
    }
    switch (off) {
        case 0x00:
            m.fpec.actlr = value;
            break;
        case 0x04:  // KEYR: the two magic keys unlock the program/erase logic
            m.fpec.keyr = value;
            if (value == FLASH_KEY1 || value == FLASH_KEY2) m.fpec.unlocked = true;
            break;
        case 0x08:
            m.fpec.obkeyr = value;
            break;
        case 0x0c:  // STATR: writing EOP/WRPRTERR clears them
            m.fpec.statr &= ~(value & (FLASH_STATR_EOP | FLASH_STATR_WRPRTERR));
            if (value & FLASH_STATR_BOOT_MODE) {
                m.boot_mode = true;
            }
            break;
        case 0x10: {
            m.fpec.ctlr = value;
            if (value & FLASH_CTLR_FTER) m.fpec.erase_pending = true;  // ADDR comes next
            if (value & FLASH_CTLR_STRT) {
                if (m.fpec.erase_pending) {  // fast page erase, at the ADDR just set
                    m.fpec.erase_pending = false;
                    uint32_t page = m.fpec.addr & ~(FLASH_PAGE_SIZE - 1);
                    if (page >= 0x08000000u && page - 0x08000000u + FLASH_PAGE_SIZE <= CH643_FLASH_SIZE)
                        memset(m.flash + (page - 0x08000000u), 0xFF, FLASH_PAGE_SIZE);
                }
                m.fpec.statr |= FLASH_STATR_EOP;
            }
            if (value & FLASH_CTLR_LOCK) m.fpec.unlocked = false;
            break;
        }
        case 0x14:
            m.fpec.addr = value;
            break;
        case 0x1c:
            m.fpec.obr = value;
            break;
        case 0x20:
            m.fpec.wpr = value;
            break;
        case 0x24:
            m.fpec.modekeyr = value;
            break;
        case 0x28:
            m.fpec.boot_modekeyr = value;
            break;
        default:
            break;
    }
}

// --- DMA1 channel 7 (fsusb.c's DMA7FastCopy) --------------------------------

// CFGR = 0 first, then MADDR/PADDR/CNTR, then CFGR with EN set. DIR = 0 means
// "from memory to peripheral", and fsusb.c puts the source in MADDR and the
// destination in PADDR.
static void dma7_start(void) {
    uint32_t bytes = m.dma7.cntr * 4;
    if (!(m.dma7.cfgr & 1u) || !bytes) {
        m.dma7.cntr = 0;
        return;
    }
    uint32_t from = m.dma7.maddr, to = m.dma7.paddr;
    if (m.dma7.cfgr & 2u) {
        uint32_t t = from;
        from       = to;
        to         = t;
    }
    const uint8_t* src = ram_at(from, bytes);
    uint8_t*       dst = ram_at(to, bytes);
    if (src && dst && bytes <= CH643_RAM_SIZE) memmove(dst, src, bytes);
    m.dma7.cntr = 0;
}

static uint32_t dma7_read(uint32_t off, unsigned size) {
    uint32_t word = 0;
    switch (off) {
        case 0x00:
            word = m.dma7.cfgr;
            break;
        case 0x04:
            word = m.dma7.cntr;
            break;
        case 0x08:
            word = m.dma7.paddr;
            break;
        case 0x0c:
            word = m.dma7.maddr;
            break;
        default:
            break;
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void dma7_write(uint32_t off, unsigned size, uint32_t value) {
    uint32_t* field = 0;
    switch (off) {
        case 0x00:
            field = &m.dma7.cfgr;
            break;
        case 0x04:
            field = &m.dma7.cntr;
            break;
        case 0x08:
            field = &m.dma7.paddr;
            break;
        case 0x0c:
            field = &m.dma7.maddr;
            break;
        default:
            return;
    }
    *field = value;
    if (off == 0x00 && (value & 1u)) dma7_start();
    (void)size;
}

// --- TIM2 (infrared.c's carrier) --------------------------------------------

static uint32_t tim2_read(uint32_t off, unsigned size) {
    // Mostly 16-bit registers, but CH1CVR..CH4CVR (0x34..0x40) are 32-bit;
    // reading the whole aligned word covers both, the size mask does the rest.
    return (word_at(m.tim2.reg, off & ~3u, 4) >> ((off & 3u) * 8)) & mask_for(size);
}

static void tim2_write(uint32_t off, unsigned size, uint32_t value) {
    word_put(m.tim2.reg, off, size, value);
    uint16_t ctlr1     = m.tim2.reg[0x00] | (m.tim2.reg[0x01] << 8);
    uint16_t dmaintenr = m.tim2.reg[0x0C] | (m.tim2.reg[0x0D] << 8);
    bool     running   = (ctlr1 & TIM_CEN) && (dmaintenr & TIM_UIE);
    if (running) {
        uint32_t atrlr  = m.tim2.reg[0x2C] | (m.tim2.reg[0x2D] << 8);
        uint32_t psc    = m.tim2.reg[0x28] | (m.tim2.reg[0x29] << 8);
        uint64_t period = (uint64_t)(psc + 1) * (atrlr + 1);
        if (period < 16) period = 16;
        if (!m.tim2.running) m.tim2.next_cycle = m.cpu.cycles + period;
    }
    m.tim2.running = running;
    if (off == 0x10) m.tim2.reg[0x10] &= (uint8_t)~value;  // INTFR: write 1 to clear
    (void)size;
}

// --- SysTick ----------------------------------------------------------------

static uint32_t systick_read(uint32_t off, unsigned size) {
    uint32_t word;
    switch (off) {
        case 0x00:
            word = m.systick.ctlr;
            break;
        case 0x04:
            word = m.systick.sr;
            break;
        case 0x08:
            word = (uint32_t)m.cpu.cycles;
            break;  // CNTL
        case 0x0c:
            word = (uint32_t)(m.cpu.cycles >> 32);
            break;  // CNTH
        case 0x10:
            word = m.systick.cmpl;
            break;
        case 0x14:
            word = m.systick.cmph;
            break;
        default:
            word = 0;
            break;
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void systick_write(uint32_t off, unsigned size, uint32_t value) {
    switch (off) {
        case 0x00:
            m.systick.ctlr = value;
            break;
        case 0x04:
            m.systick.sr = value;
            break;
        case 0x10:
            m.systick.cmpl = value;
            break;
        case 0x14:
            m.systick.cmph = value;
            break;
        default:
            break;  // CNT is free-running: it is the core's cycle count
    }
    (void)size;
}

// --- EXTI (standby.c's wake, infrared.c's receiver) -------------------------

static uint32_t exti_read(uint32_t off, unsigned size) {
    uint32_t word;
    switch (off) {
        case 0x00:
            word = m.exti.intenr;
            break;
        case 0x04:
            word = m.exti.evenr;
            break;
        case 0x08:
            word = m.exti.rtenr;
            break;
        case 0x0c:
            word = m.exti.ftenr;
            break;
        case 0x10:
            word = m.exti.swievr;
            break;
        default:
            word = m.exti.intfr;
            break;  // 0x14 INTFR
    }
    return (word >> ((off & 3u) * 8)) & mask_for(size);
}

static void exti_write(uint32_t off, unsigned size, uint32_t value) {
    uint32_t* field = off == 0x00   ? &m.exti.intenr
                      : off == 0x04 ? &m.exti.evenr
                      : off == 0x08 ? &m.exti.rtenr
                      : off == 0x0c ? &m.exti.ftenr
                      : off == 0x10 ? &m.exti.swievr
                                    : &m.exti.intfr;
    if (off == 0x14) {  // INTFR: writing a 1 clears that line's flag
        if (size == 4)
            m.exti.intfr &= ~value;
        else
            m.exti.intfr &= ~(mask_for(size) << ((off & 3u) * 8));
        return;
    }
    if (size == 4)
        *field = value;
    else
        *field = (*field & ~(mask_for(size) << ((off & 3u) * 8))) | ((value & mask_for(size)) << ((off & 3u) * 8));
    if (off == 0x10 && (value & 0x3FFu)) m.exti.intfr |= value & 0x3FFu;  // SWIEVR: software event
}

// --- the debug module (debug_output.c) ---------------------------------------

static uint32_t dmd_read(uint32_t off, unsigned size) {
    (void)off;
    (void)size;
    return 0;  // never busy: debug_output_write would otherwise time out
}

static void dmd_write(uint32_t off, unsigned size, uint32_t value) {
    (void)size;
    if (off == 0x04) {
        m.dmdata1 = value;
        return;
    }
    unsigned n = (value & 0x7Fu);
    if (n < 4) return;
    n -= 4;  // the header byte said how many characters follow
    char     buf[8];
    unsigned got = 0;
    for (unsigned i = 1; i <= 3 && got < n; i++, got++) buf[got] = (char)((value >> (8 * i)) & 0xFF);
    for (unsigned i = 0; got < n && i < 4; i++, got++) buf[got] = (char)((m.dmdata1 >> (8 * i)) & 0xFF);
    for (unsigned i = 0; i < got && m.debug_len < sizeof m.debug; i++) m.debug[m.debug_len++] = buf[i];
}

// --- USBFS -----------------------------------------------------------------

// Endpoint DMA value -> guest RAM pointer (handles both full 0x2000xxxx
// addresses and RAM-base-relative offsets).
static uint8_t* usbfs_ep_buf(unsigned ep) {
    if (ep >= USBFS_EP_MAX) return 0;
    uint32_t dma = word_at(m.usbfs.reg, 0x10 + ep * 4, 4);
    uint32_t addr = dma >= 0x20000000u ? dma : 0x20000000u + dma;
    return ram_at(addr, 1);
}

static bool usbfs_int_enabled(uint16_t fg_bits) {
    uint8_t en = m.usbfs.reg[USBFS_INT_EN_OFF];
    if ((fg_bits & USBFS_UIF_TRANSFER) && (en & USBFS_UIE_TRANSFER)) return true;
    if ((fg_bits & USBFS_UIF_BUS_RST) && (en & USBFS_UIE_BUS_RST)) return true;
    if ((fg_bits & USBFS_UIF_SUSPEND) && (en & USBFS_UIE_SUSPEND)) return true;
    return false;
}

static uint32_t usbfs_read(uint32_t off, unsigned size) {
    if (off == USBFS_INT_FG_OFF && size >= 2)
        return (uint32_t)m.usbfs.intfg | ((uint32_t)m.usbfs.intst << 8);
    if (off == USBFS_INT_FG_OFF)
        return m.usbfs.intfg & mask_for(size);
    if (off == USBFS_INT_ST_OFF)
        return m.usbfs.intst & mask_for(size);
    if (off == USBFS_RX_LEN_OFF && size >= 2)
        return m.usbfs.rx_len;
    if (off == USBFS_RX_LEN_OFF)
        return m.usbfs.rx_len & mask_for(size);
    return word_at(m.usbfs.reg, off, size);
}

static void usbfs_write(uint32_t off, unsigned size, uint32_t value) {
    if (off == USBFS_INT_FG_OFF) {
        // Write-to-clear: 1 bits clear the corresponding flag/status bits.
        if (size >= 2) {
            m.usbfs.intfg &= ~(uint16_t)(value & 0xFFu);
            m.usbfs.intst &= ~((uint16_t)(value >> 8) & 0xFFu);
        } else {
            m.usbfs.intfg &= ~(uint16_t)(value & mask_for(size));
        }
        return;
    }
    if (off == USBFS_BASE_CTRL_OFF && (value & (USBFS_RESET_SIE | USBFS_CLR_ALL))) {
        m.usbfs.intfg = 0;
        m.usbfs.intst = 0;
        m.usbfs.rx_len = 0;
        // SIE reset drops pull-up / port / DMA and endpoint enables.
        m.usbfs.dev_pu_en = m.usbfs.int_busy = m.usbfs.dma_en = false;
        m.usbfs.port_en = m.usbfs.pd_dis = false;
        for (unsigned ep = 0; ep < USBFS_EP_MAX; ep++) {
            m.usbfs.ep_rx_en[ep] = m.usbfs.ep_tx_en[ep] = false;
            m.usbfs.tx_ready[ep] = false;
        }
    } else if (off == USBFS_BASE_CTRL_OFF) {
        m.usbfs.dev_pu_en = (value & USBFS_DEV_PU_EN) != 0;
        m.usbfs.int_busy  = (value & USBFS_INT_BUSY) != 0;
        m.usbfs.dma_en    = (value & USBFS_DMA_EN) != 0;
    } else if (off == USBFS_UDEV_CTRL_OFF) {
        m.usbfs.port_en = (value & USBFS_PORT_EN) != 0;
        m.usbfs.pd_dis  = (value & USBFS_PD_DIS) != 0;
    } else if (off >= 12u && off <= 15u && size == 1) {
        // UEP*_MOD: high bit pair = first endpoint, low bit pair = second;
        // offset 15 (UEP7) has only EP7, in the low bit pair.
        if (off == 15u) {
            m.usbfs.ep_rx_en[7] = (value & 0x08u) != 0;
            m.usbfs.ep_tx_en[7] = (value & 0x04u) != 0;
        } else {
            unsigned first = (off == 12u) ? 1u : (off == 13u) ? 3u : 6u;
            unsigned second = (off == 12u) ? 4u : (off == 13u) ? 2u : 5u;
            m.usbfs.ep_rx_en[first] = (value & 0x80u) != 0;
            m.usbfs.ep_tx_en[first] = (value & 0x40u) != 0;
            m.usbfs.ep_rx_en[second] = (value & 0x08u) != 0;
            m.usbfs.ep_tx_en[second] = (value & 0x04u) != 0;
        }
    }
    word_put(m.usbfs.reg, off, size, value);
    // USBFS_SendEndpoint: TLEN then TX_CTRL=ACK drains the endpoint buffer.
    if (size == 1 && off >= 0x22 && (off & 3u) == 2) {
        unsigned ep = (off - 0x22) / 4;
        if (ep < USBFS_EP_MAX && (value & USBFS_UEP_T_RES_MASK) == USBFS_UEP_T_RES_ACK) {
            uint16_t len = word_at(m.usbfs.reg, 0x20 + ep * 4, 2);
            uint8_t* buf = usbfs_ep_buf(ep);
            if (buf && len > 0 && len <= USBFS_EP_BUF_MAX) {
                memcpy(m.usbfs.tx_buf[ep], buf, len);
                m.usbfs.tx_len[ep] = len;
                m.usbfs.tx_ready[ep] = true;
                m.usbfs.intfg |= USBFS_UIF_TRANSFER;
                m.usbfs.intst = (uint16_t)(USBFS_TOKEN_IN << 4) | (uint16_t)ep | USBFS_TOG_OK;
                if (usbfs_int_enabled(USBFS_UIF_TRANSFER)) irq_pend(CH643_IRQ_USBFS);
            }
        }
    }
}

// --- the catch-all ----------------------------------------------------------

static uint32_t* stray_slot(uint32_t addr) {
    uint32_t key = (addr >> 2) % STRAY_SLOTS;
    for (unsigned i = 0; i < STRAY_SLOTS; i++) {
        unsigned s = (key + i) % STRAY_SLOTS;
        if (m.stray.addr[s] == addr) return &m.stray.value[s];
        if (!m.stray.addr[s]) {
            if (m.stray.seen < STRAY_SLOTS) m.stray.seen++;
            m.stray.addr[s] = addr;
            return &m.stray.value[s];
        }
    }
    return 0;
}

static uint8_t* regfile_at(uint32_t addr, unsigned size) {
    for (unsigned i = 0; i < sizeof s_regfile / sizeof s_regfile[0]; i++) {
        if (addr >= s_regfile[i].base && addr - s_regfile[i].base + size <= s_regfile[i].size)
            return m.regfile + s_regfile[i].off + (addr - s_regfile[i].base);
    }
    return 0;
}

// --- the peripheral window --------------------------------------------------

static uint32_t mmio_read(uint32_t addr, unsigned size) {
    uint32_t v;
    if (addr >= GPIOA_BASE && addr < GPIOA_BASE + 0x24)
        v = gpio_read(0, addr - GPIOA_BASE, size);
    else if (addr >= GPIOB_BASE && addr < GPIOB_BASE + 0x24)
        v = gpio_read(1, addr - GPIOB_BASE, size);
    else if (addr >= GPIOC_BASE && addr < GPIOC_BASE + 0x24)
        v = gpio_read(2, addr - GPIOC_BASE, size);
    else if (addr >= GPIOD_BASE && addr < GPIOD_BASE + 0x24)
        v = gpio_read(3, addr - GPIOD_BASE, size);
    else if (addr >= ADC1_BASE && addr < ADC1_BASE + 0x58)
        v = adc_read(addr - ADC1_BASE, size);
    else if (addr >= LEDPWM_BASE && addr < LEDPWM_BASE + 0x1C)
        v = ledpwm_read(addr - LEDPWM_BASE, size);
    else if (addr >= PFIC_BASE && addr < PFIC_BASE + 0xD14)
        v = pfic_read(addr - PFIC_BASE, size);
    else if (addr >= SYSTICK_BASE && addr < SYSTICK_BASE + 0x18)
        v = systick_read(addr - SYSTICK_BASE, size);
    else if (addr >= EXTI_BASE && addr < EXTI_BASE + 0x18) {
        v = exti_read(addr - EXTI_BASE, size);
    } else if (addr >= FPEC_BASE && addr < FPEC_BASE + 0x2C) {
        v = fpec_read(addr - FPEC_BASE, size);
    } else if (addr >= TIM2_BASE && addr < TIM2_BASE + 0x64)
        v = tim2_read(addr - TIM2_BASE, size);
    else if (addr >= USBFS_BASE && addr < USBFS_BASE + 0x200)
        v = usbfs_read(addr - USBFS_BASE, size);
    else if (addr >= DMA1_BASE + 0x80 && addr < DMA1_BASE + 0x94)
        v = dma7_read(addr - (DMA1_BASE + 0x80), size);
    else if (addr >= DMDATA0_ADDR && addr < DMDATA0_ADDR + 8)
        v = dmd_read(addr - DMDATA0_ADDR, size);
    else if (addr >= 0x40000000u && addr - 0x40000000u + size <= CH643_RAM_SIZE)
        // SRAM alias: USBFSD_UEP_BUF(N) = *(DMA_BASE+N*4) + 0x20000000,
        // so the guest writes endpoint buffers at 0x40000xxx. TIM2
        // (0x40000000, handled above) is the only peripheral in this range.
        v = word_at(m.ram, addr - 0x40000000u, size);
    else {
        uint8_t* p = regfile_at(addr, size);
        if (p) {
            v = 0;
            for (unsigned i = 0; i < size; i++) v |= (uint32_t)p[i] << (8 * i);
        } else {
            uint32_t* slot = stray_slot(addr & ~3u);
            v              = slot ? *slot : 0;
            if (size < 4) v = (v >> ((addr & 3u) * 8)) & mask_for(size);
        }
    }
    return v;
}

static void mmio_write(uint32_t addr, unsigned size, uint32_t value) {
    if (addr >= GPIOA_BASE && addr < GPIOA_BASE + 0x24)
        gpio_write(0, addr - GPIOA_BASE, size, value);
    else if (addr >= GPIOB_BASE && addr < GPIOB_BASE + 0x24)
        gpio_write(1, addr - GPIOB_BASE, size, value);
    else if (addr >= GPIOC_BASE && addr < GPIOC_BASE + 0x24)
        gpio_write(2, addr - GPIOC_BASE, size, value);
    else if (addr >= GPIOD_BASE && addr < GPIOD_BASE + 0x24)
        gpio_write(3, addr - GPIOD_BASE, size, value);
    else if (addr >= ADC1_BASE && addr < ADC1_BASE + 0x58)
        adc_write(addr - ADC1_BASE, size, value);
    else if (addr >= LEDPWM_BASE && addr < LEDPWM_BASE + 0x1C)
        ledpwm_write(addr - LEDPWM_BASE, size, value);
    else if (addr >= PFIC_BASE && addr < PFIC_BASE + 0xD14)
        pfic_write(addr - PFIC_BASE, size, value);
    else if (addr >= SYSTICK_BASE && addr < SYSTICK_BASE + 0x18)
        systick_write(addr - SYSTICK_BASE, size, value);
    else if (addr >= EXTI_BASE && addr < EXTI_BASE + 0x18) {
        exti_write(addr - EXTI_BASE, size, value);
    } else if (addr >= FPEC_BASE && addr < FPEC_BASE + 0x2C) {
        fpec_write(addr - FPEC_BASE, size, value);
    } else if (addr >= TIM2_BASE && addr < TIM2_BASE + 0x64) {
        tim2_write(addr - TIM2_BASE, size, value);
    } else if (addr >= USBFS_BASE && addr < USBFS_BASE + 0x200) {
        usbfs_write(addr - USBFS_BASE, size, value);
    } else if (addr >= DMA1_BASE + 0x80 && addr < DMA1_BASE + 0x94) {
        dma7_write(addr - (DMA1_BASE + 0x80), size, value);
    } else if (addr >= DMDATA0_ADDR && addr < DMDATA0_ADDR + 8) {
        dmd_write(addr - DMDATA0_ADDR, size, value);
    } else if (addr >= 0x40000000u && addr - 0x40000000u + size <= CH643_RAM_SIZE) {
        // SRAM alias (see mmio_read): endpoint buffers at 0x40000xxx.
        word_put(m.ram, addr - 0x40000000u, size, value);
    } else {
        uint8_t* p = regfile_at(addr, size);
        if (p) {
            word_put(p, 0, size, value);
        } else {
            uint32_t* slot = stray_slot(addr & ~3u);
            if (slot) *slot = value;
        }
    }
}

// --- interrupts ---------------------------------------------------------------

// The highest-priority thing that wants the core: the PFIC's own priority
// bytes decide, lowest number wins, and the CH643's default order is by
// number, so take the lowest enabled pending IRQ.
static int pick_irq(void) {
    for (unsigned irq = 0; irq < 256; irq++)
        if (irq_enabled(irq) && (m.pfic.ipr[irq >> 5] & (1u << (irq & 31)))) return (int)irq;
    return -1;
}

static uint32_t irq_poll(rv32_t* cpu) {
    // The row scan: one interrupt per row, in the inter-row blanking window.
    if (m.ledpwm.scanning && cpu->cycles >= m.next_row_cycle) {
        m.next_row_cycle += LEDPWM_ROW_CYCLES;
        irq_pend(CH643_IRQ_LEDPWM);
    }
    if (m.tim2.running) {
        while (cpu->cycles >= m.tim2.next_cycle) {
            m.tim2.next_cycle += (uint64_t)((m.tim2.reg[0x28] | (m.tim2.reg[0x29] << 8)) + 1) *
                                 ((m.tim2.reg[0x2C] | (m.tim2.reg[0x2D] << 8)) + 1);
            m.tim2.reg[0x10]  |= TIM_UIF;
            irq_pend(CH643_IRQ_TIM2);
        }
    }
    if (m.exti.intfr & m.exti.intenr) {
        uint32_t lines = m.exti.intfr & m.exti.intenr;
        if (lines & 0xFFu) irq_pend(CH643_IRQ_EXTI7_0);         // lines 0..7
        if (lines & 0xFF00u) irq_pend(CH643_IRQ_EXTI15_8);      // lines 8..15
        if (lines & 0x3FF0000u) irq_pend(CH643_IRQ_EXTI25_16);  // lines 16..25
    }

    if (m.usbfs.intfg && usbfs_int_enabled(m.usbfs.intfg)) irq_pend(CH643_IRQ_USBFS);
    int irq = (cpu->mstatus & HH_MSTATUS_MIE) ? pick_irq() : -1;
    if (irq >= 0) {
        irq_clear((unsigned)irq);
        return 0x80000000u | (uint32_t)irq;
    }

    // Ask again when the next row (or timer) is due, so the interpreter does
    // not pay for a callback on every instruction.
    uint64_t next = cpu->cycles + 4096;
    if (m.ledpwm.scanning && m.next_row_cycle < next) next = m.next_row_cycle;
    if (m.tim2.running && m.tim2.next_cycle < next) next = m.tim2.next_cycle;
    cpu->next_irq_cycle = next;
    return 0;
}

// Standby sleeps with __WFE(); a button's falling edge is an EXTI event, and
// anything pending is enough to make the sleep a nop.
bool ch643_wake_pending(void) {
    if (m.exti.intfr & m.exti.evenr) return true;
    for (unsigned word = 0; word < 8; word++)
        if (m.pfic.ipr[word] & m.pfic.ienr[word]) return true;
    return false;
}

static bool wfi_wakes(rv32_t* cpu) {
    (void)cpu;
    return ch643_wake_pending();
}

static void exception(rv32_t* cpu, uint32_t cause, uint32_t value) {
    (void)cpu;
    (void)cause;
    (void)value;
}

static const rv32_ops s_ops = {mmio_read, mmio_write, irq_poll, exception, wfi_wakes};

// --- buttons ------------------------------------------------------------------

// buttons.c: BTN1=PB20 BTN2=PC4 BTN3=PC5 BTN4=PB18, all active low.
typedef struct {
    uint8_t port;
    uint8_t pin;
} button_pin_t;
static const button_pin_t s_button_pin[CH643_BUTTONS] = {
    {1, 20},
    {2, 4},
    {2, 5},
    {1, 18},
};
static const uint32_t s_button_line[CH643_BUTTONS] = {1u << 20, 1u << 4, 1u << 5, 1u << 18};

void ch643_set_button(unsigned index, bool down) {
    if (index >= CH643_BUTTONS) return;
    bool was = (m.buttons >> index) & 1u;
    if (was == down) return;
    m.buttons               = (uint8_t)((m.buttons & ~(1u << index)) | (down ? 1u << index : 0));
    const button_pin_t* b   = &s_button_pin[index];
    uint32_t            bit = 1u << b->pin;
    if (down)
        m.gpio[b->port].held_low |= bit;
    else
        m.gpio[b->port].held_low &= ~bit;

    uint32_t line = s_button_line[index];
    if (down) {
        if (m.exti.ftenr & line) m.exti.intfr |= line;  // standby wakes on the falling edge
    } else {
        if (m.exti.rtenr & line) m.exti.intfr |= line;
    }
}

// --- the machine's own state --------------------------------------------------

void ch643_power_on(void) {
    memset(&m.cpu, 0, sizeof m.cpu);
    memset(&m.gpio, 0, sizeof m.gpio);
    memset(&m.adc, 0, sizeof m.adc);
    memset(&m.ledpwm, 0, sizeof m.ledpwm);
    memset(&m.ledpwm_writes, 0, sizeof m.ledpwm_writes);
    memset(&m.fpec, 0, sizeof m.fpec);
    memset(&m.pfic, 0, sizeof m.pfic);
    memset(&m.exti, 0, sizeof m.exti);
    memset(&m.dma7, 0, sizeof m.dma7);
    memset(&m.tim2, 0, sizeof m.tim2);
    memset(&m.systick, 0, sizeof m.systick);
    memset(&m.screen, 0, sizeof m.screen);
    memset(&m.stray, 0, sizeof m.stray);
    memset(&m.usbfs, 0, sizeof m.usbfs);
    memset(m.regfile, 0, sizeof m.regfile);
    m.next_row_cycle = 0;
    m.buttons        = 0;
    m.needs_reset    = false;
    m.boot_mode      = false;
    m.debug_len      = 0;
    m.dmdata1        = 0;

    m.cpu.pc              = 0;
    m.cpu.cycles_per_insn = 4;
    m.cpu.next_irq_cycle  = 1;
    m.cpu.ops             = &s_ops;
    m.cpu.windows[0]      = (rv32_window){0x00000000u, m.flash, CH643_FLASH_SIZE};
    m.cpu.windows[1]      = (rv32_window){0x08000000u, m.flash, CH643_FLASH_SIZE};
    m.cpu.windows[2]      = (rv32_window){0x20000000u, m.ram, CH643_RAM_SIZE};
    m.cpu.windows[3]      = (rv32_window){0, 0, 0};
}

void ch643_load_flash(const uint8_t* image, uint32_t len) {
    if (len > CH643_FLASH_SIZE) len = CH643_FLASH_SIZE;
    memcpy(m.flash, image, len);
}

uint8_t* ch643_flash(void) {
    return m.flash;
}

uint8_t* ch643_ram(void) {
    return m.ram;
}
const uint8_t* ch643_ledpwm_regs(void) {
    return m.ledpwm.reg;
}
uint64_t ch643_next_row_cycle(void) {
    return m.next_row_cycle;
}

const ch643_reg_write* ch643_ledpwm_writes(unsigned* count) {
    unsigned n = m.ledpwm_writes.seen;
    *count     = n;
    // The ring fills oldest-first; rotate so the caller reads oldest..newest.
    return &m.ledpwm_writes.at[(m.ledpwm_writes.next + LEDPWM_LOG - n) % LEDPWM_LOG];
}

rv32_t* ch643_cpu(void) {
    return &m.cpu;
}

rv32_stop ch643_run(uint64_t insns) {
    rv32_stop stop = rv32_run(&m.cpu, insns);
    return stop;
}

// Host side of the USBFS model: deliver a host bulk OUT packet into the
// guest's endpoint buffer and raise IRQ 45, as the hardware would.
bool ch643_usbfs_host_out(unsigned ep, const uint8_t* data, unsigned len) {
    if (ep >= USBFS_EP_MAX || len == 0 || len > USBFS_EP_BUF_MAX) return false;
    uint8_t* buf = usbfs_ep_buf(ep);
    if (!buf) return false;
    memcpy(buf, data, len);
    m.usbfs.rx_len = (uint16_t)len;
    m.usbfs.intfg |= USBFS_UIF_TRANSFER;
    m.usbfs.intst = (uint16_t)ep | USBFS_TOG_OK;  // token OUT = 0, INT_ST byte
    if (usbfs_int_enabled(USBFS_UIF_TRANSFER)) irq_pend(CH643_IRQ_USBFS);
    return true;
}

// Take a drained bulk IN packet (guest USBFS_SendEndpoint). Returns false
// if the endpoint has nothing pending.
unsigned ch643_usbfs_take_tx(unsigned ep, uint8_t* out, unsigned max) {
    if (ep >= USBFS_EP_MAX || !m.usbfs.tx_ready[ep] || m.usbfs.tx_len[ep] > max) return 0;
    memcpy(out, m.usbfs.tx_buf[ep], m.usbfs.tx_len[ep]);
    m.usbfs.tx_ready[ep] = false;
    return m.usbfs.tx_len[ep];
}

void ch643_usbfs_bus_reset(void) {
    m.usbfs.intfg |= USBFS_UIF_BUS_RST;
    m.usbfs.intst = 0;
    if (usbfs_int_enabled(USBFS_UIF_BUS_RST)) irq_pend(CH643_IRQ_USBFS);
}

bool ch643_needs_reset(void) {
    return m.needs_reset;
}

bool ch643_boot_mode(void) {
    return m.boot_mode;
}

const ch643_screen* ch643_screen_state(void) {
    return &m.screen;
}

unsigned ch643_debug_take(char* out, unsigned max) {
    unsigned n = m.debug_len < max ? m.debug_len : max;
    memcpy(out, m.debug, n);
    if (n == m.debug_len)
        m.debug_len = 0;
    else {
        memmove(m.debug, m.debug + n, m.debug_len - n);
        m.debug_len -= n;
    }
    return n;
}

unsigned ch643_stray_report(uint32_t* out, unsigned max) {
    unsigned n = m.stray.seen < max ? m.stray.seen : max;
    for (unsigned i = 0, k = 0; i < STRAY_SLOTS && k < n; i++)
        if (m.stray.addr[i]) out[k++] = m.stray.addr[i];
    return n;
}
