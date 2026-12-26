// The badge level of the emulator: put ledmatrix.bin in emulated flash, run it
// in slices of badge time, and keep badge time and wall time together. See
// badge.h.
#include "badge.h"
#include <stdio.h>
#include <string.h>
#include "hh_symbols.h"

// One interpreted instruction is charged this many core cycles, which is how
// fast the emulated core runs relative to the interpreter. badge_pace finds
// the number that makes a badge second take about a real second.
#define CPI_MIN     1u
#define CPI_MAX     64u
#define CPI_DEFAULT 8u

// The most instructions one rv32_run call may take. The frame's budget is
// normally smaller than this (see badge_run_ms); the cap is there for the
// extreme cases, so a runaway loop stays interruptible and a cpi of 1 cannot
// turn one frame into one enormous call.
#define RUN_SLICE_INSNS 65536u

// persist.c: two 512-byte records at PERSIST_FLASH_BASE (0x0800F400), so at
// flash[] offsets 0xF400 and 0xF600.
#define PERSIST_OFFSET         0xF400u
#define PERSIST_RECORD_SIZE    512u
#define PERSIST_MAGIC          0x31504848u  // "HHP1"
#define PERSIST_SEQ            1u
#define PERSIST_PAYLOAD_OFF    12u  // offsetof(record_t, boot_item): where the CRC starts
#define PERSIST_FACTORY_OFF    15u
#define PERSIST_FACTORY_PASSED 0xA5u
#define PERSIST_STORE_NONE     0xFFu
#define FLASH_PAGE             256u

static badge_status s;
static uint32_t     s_cpi_q4;       // the governor's cpi, in 1/16ths (see badge_pace)
static uint32_t     s_fixed_cpi;    // 0: the governor owns cycles_per_insn
static uint32_t     s_slice_insns;  // what the last badge_run_ms really ran
static bool         s_flash_seen;   // the badge's flash came from a file, not from nothing
static bool         s_isp;         // parked in boot-ROM (ISP) mode

static uint32_t get32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// persist.c's crc32, over the record's bytes after the crc field.
static uint32_t crc32(const uint8_t* p, unsigned n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

static bool persist_valid_at(const uint8_t* rec) {
    if (get32(rec) != PERSIST_MAGIC) return false;
    return get32(rec + 8) == crc32(rec + PERSIST_PAYLOAD_OFF, PERSIST_RECORD_SIZE - PERSIST_PAYLOAD_OFF);
}

static bool persist_any_valid(void) {
    const uint8_t* flash = ch643_flash();
    return persist_valid_at(flash + PERSIST_OFFSET) || persist_valid_at(flash + PERSIST_OFFSET + PERSIST_RECORD_SIZE);
}

// A record saying this badge already passed its factory test, so main() goes
// straight to the name tag the way a badge that shipped does.
static void seed_persist(void) {
    uint8_t rec[PERSIST_RECORD_SIZE];
    memset(rec, 0, sizeof rec);
    put32(rec, PERSIST_MAGIC);
    put32(rec + 4, PERSIST_SEQ);
    rec[PERSIST_PAYLOAD_OFF] = PERSIST_STORE_NONE;  // no store item to boot
    rec[PERSIST_FACTORY_OFF] = PERSIST_FACTORY_PASSED;
    put32(rec + 8, crc32(rec + PERSIST_PAYLOAD_OFF, sizeof rec - PERSIST_PAYLOAD_OFF));
    memcpy(ch643_flash() + PERSIST_OFFSET, rec, sizeof rec);
}

// The smoothed value lives in 1/16ths because cycles_per_insn, and with it the
// number of instructions a frame may interpret, is a whole number. Smoothing an
// integer cpi gets stuck: a target of 24.7 arrives as 24 and
//     (23 * 3 + 24) / 4 == 23
// so the governor sits at 23 forever, which is 1.5 fps and 7% of badge time on
// a chip that has both. Keeping the fraction and rounding it once, here, lets
// the applied value alternate 24 / 25 around the point the frames really need.
static void apply_cpi(void) {
    uint32_t q4 = s_fixed_cpi ? s_fixed_cpi * 16u : s_cpi_q4;
    if (q4 < CPI_MIN * 16u) q4 = CPI_MIN * 16u;
    if (q4 > CPI_MAX * 16u) q4 = CPI_MAX * 16u;
    uint32_t const cpi           = (q4 + 8u) / 16u;  // the nearest whole cycles_per_insn
    s.cpi                        = cpi;
    ch643_cpu()->cycles_per_insn = cpi;
}

static void start_running(uint32_t cpi, uint32_t resets) {
    memset(&s, 0, sizeof s);
    s.cpi         = cpi;
    s.resets      = resets;
    s_cpi_q4      = cpi * 16u;
    s_slice_insns = 0;
    apply_cpi();
}

bool badge_boot(const uint8_t* image, uint32_t len, bool factory_test) {
    if (!s_flash_seen && (!image || !len || len > CH643_FLASH_SIZE)) return false;
    ch643_power_on();
    if (!s_flash_seen) {  // no saved flash file: build the 64 KB image from the
        // firmware code (erased flash, code at 0x08000000, persist seed)
        memset(ch643_flash(), 0xFF, CH643_FLASH_SIZE);
        s_flash_seen = true;
        memcpy(ch643_flash(), image, len);
        if (!factory_test && !persist_any_valid()) seed_persist();
    }
    // A restored badge.flash is the flash as it was: code, store and persist
    // as saved, so a firmware update done over USB stays in place.
    start_running(s.cpi ? s.cpi : CPI_DEFAULT, 0);
    return true;
}

// jump_to_bootloader's system reset: RAM and peripherals start over, flash
// keeps whatever store.c and persist.c wrote.
void badge_reset(void) {
    s_isp = false;
    uint32_t cpi = s.cpi, resets = s.resets + 1;
    ch643_power_on();
    start_running(cpi, resets);
}

bool badge_isp_active(void) {
    return s_isp;
}

bool badge_run_ms(uint32_t virtual_ms) {
    if (s_isp) return false;  // parked: host-side ISP owns the bus
    rv32_t*  cpu        = ch643_cpu();
    uint64_t target     = cpu->cycles + (uint64_t)virtual_ms * BADGE_CYCLES_PER_MS;
    uint64_t first_insn = cpu->insns;
    s.standby           = false;  // last slice's verdict is not this slice's

    for (;;) {
        if (ch643_needs_reset()) {  // the boot ROM just waits for USB: start over
            if (ch643_boot_mode()) {
                // Reset into the boot ROM: park the guest, host-side ISP
                // (usb_bridge) takes over the USB bus until ISP_END/timeout.
                uint32_t cpi = s.cpi, resets = s.resets + 1;
                ch643_power_on();
                start_running(cpi, resets);
                s_isp = true;
                break;
            }
            badge_reset();
            target     = cpu->cycles + (uint64_t)virtual_ms * BADGE_CYCLES_PER_MS;
            first_insn = cpu->insns;
            continue;
        }
        if (cpu->halted) {
            if (!ch643_wake_pending()) {  // standby(): only a wake event ends the slice
                s.standby = true;
                break;
            }
            cpu->halted = false;  // the event is already there, so standby's WFE returns
        }
        if (cpu->cycles >= target) break;
        // Spend exactly the badge time that is left, not a fixed chunk of
        // instructions. rv32_run charges cycles_per_insn for every instruction
        // and nothing else charges cycles, so dividing the cycles still owed by
        // that rate lands on the target instead of overshooting it by a whole
        // chunk. Overshooting matters twice over: a frame gives the badge 1.5x
        // the 33 ms it asked for, and badge_pace, which steers badge time and
        // wall time together, then settles on a frame that costs twice what it
        // should -- 15 fps on a chip that is good for 30.
        uint64_t const left   = target - cpu->cycles;
        uint64_t const cpi    = cpu->cycles_per_insn ? cpu->cycles_per_insn : 1;
        uint64_t const budget = left / cpi + 1;
        ch643_run(budget < RUN_SLICE_INSNS ? budget : RUN_SLICE_INSNS);
        if (cpu->faulted) {  // the firmware's own fault handler is spinning now
            s.faulted     = true;
            s.fault_cause = cpu->fault_cause;
            s.fault_pc    = cpu->mepc;
            break;
        }
    }

    s.insns       = cpu->insns;
    s.cycles      = cpu->cycles;
    s.rows        = ch643_screen_state()->rows_captured;
    s_slice_insns = (uint32_t)(cpu->insns - first_insn);
    return !s.standby && !s.faulted;
}

void badge_pace(uint64_t wall_us, uint32_t fixed_cpi) {
    s_fixed_cpi = fixed_cpi;
    if (fixed_cpi || !wall_us || !s_slice_insns) {
        apply_cpi();
        return;
    }
    // Badge time and wall time agree when the badge used 48 cycles per wall
    // microsecond, so that many cycles over what we really ran is the CPI.
    // Scaled by 16 first and rounded, so 24.72 stays 395 rather than 24.
    uint64_t want_q4 = (wall_us * BADGE_CYCLES_PER_MS * 16u + s_slice_insns / 2u) / 1000u / s_slice_insns;
    if (want_q4 < CPI_MIN * 16u) want_q4 = CPI_MIN * 16u;
    if (want_q4 > CPI_MAX * 16u) want_q4 = CPI_MAX * 16u;
    s_cpi_q4 = (s_cpi_q4 * 3u + (uint32_t)want_q4 + 2u) / 4u;  // a noisy frame should not yank it
    apply_cpi();
}

const badge_status* badge_get_status(void) {
    return &s;
}

void badge_button(unsigned index, bool down) {
    ch643_set_button(index, down);
}

unsigned badge_log(char* out, unsigned max) {
    return ch643_debug_take(out, max);
}

rv32_t* badge_cpu(void) {
    return ch643_cpu();
}

// The badge's own RAM, at the addresses ledmatrix.elf gave them.
static uint8_t* guest(unsigned addr) {
    return ch643_ram() + (addr - HH_RAM_BASE);
}

unsigned badge_app_mode(void) {
    return guest(HH_SYM_G_APP_MODE)[0];
}
unsigned badge_running_item(void) {
    return guest(HH_SYM_G_RUNNING_ITEM)[0];
}
unsigned badge_brightness(void) {
    return guest(HH_SYM_S_GLOBAL_BRIGHTNESS)[0];
}

void badge_name(char* out, unsigned max) {
    if (!out || !max) return;
    const uint8_t* name = guest(HH_SYM_S_REC + HH_REC_NAME_OFF);
    unsigned       n    = 0;
    while (n < HH_REC_NAME_LEN && name[n] && n + 1 < max) {
        out[n] = (char)name[n];
        n++;
    }
    out[n] = '\0';
}

bool badge_flash_save(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(ch643_flash(), 1, CH643_FLASH_SIZE, f) == CH643_FLASH_SIZE;
    fclose(f);
    return ok;
}

bool badge_flash_load(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    size_t got = fread(ch643_flash(), 1, CH643_FLASH_SIZE, f);
    fclose(f);
    if (got < HH2027_IMAGE_SIZE) return false;  // not a badge flash image
    if (got < CH643_FLASH_SIZE) memset(ch643_flash() + got, 0xFF, CH643_FLASH_SIZE - got);
    s_flash_seen = true;
    return true;
}
