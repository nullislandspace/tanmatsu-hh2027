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

// Instructions per rv32_run call: long enough that the call overhead does not
// matter, short enough that a runaway loop stays interruptible.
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
static uint32_t     s_fixed_cpi;    // 0: the governor owns cycles_per_insn
static uint32_t     s_slice_insns;  // what the last badge_run_ms really ran
static bool         s_flash_seen;   // the badge's flash came from a file, not from nothing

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

static void apply_cpi(void) {
    uint32_t cpi = s_fixed_cpi ? s_fixed_cpi : s.cpi;
    if (cpi < CPI_MIN) cpi = CPI_MIN;
    if (cpi > CPI_MAX) cpi = CPI_MAX;
    s.cpi                        = cpi;
    ch643_cpu()->cycles_per_insn = cpi;
}

static void start_running(uint32_t cpi, uint32_t resets) {
    memset(&s, 0, sizeof s);
    s.cpi    = cpi;
    s.resets = resets;
    apply_cpi();
}

bool badge_boot(const uint8_t* image, uint32_t len, bool factory_test) {
    if (!image || !len || len > CH643_FLASH_SIZE) return false;
    ch643_power_on();
    if (!s_flash_seen) {  // a factory-fresh badge: erased flash, no store items
        memset(ch643_flash(), 0xFF, CH643_FLASH_SIZE);
        s_flash_seen = true;
    }
    memcpy(ch643_flash(), image, len);  // what a WCH-Link would flash at 0x08000000
    if (!factory_test && !persist_any_valid()) seed_persist();
    start_running(s.cpi ? s.cpi : CPI_DEFAULT, 0);
    return true;
}

// jump_to_bootloader's system reset: RAM and peripherals start over, flash
// keeps whatever store.c and persist.c wrote.
void badge_reset(void) {
    uint32_t cpi = s.cpi, resets = s.resets + 1;
    ch643_power_on();
    start_running(cpi, resets);
}

bool badge_run_ms(uint32_t virtual_ms) {
    rv32_t*  cpu        = ch643_cpu();
    uint64_t target     = cpu->cycles + (uint64_t)virtual_ms * BADGE_CYCLES_PER_MS;
    uint64_t first_insn = cpu->insns;
    s.standby           = false;  // last slice's verdict is not this slice's

    for (;;) {
        if (ch643_needs_reset()) {  // the boot ROM just waits for USB: start over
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
        ch643_run(RUN_SLICE_INSNS);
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
    uint64_t want = (wall_us * BADGE_CYCLES_PER_MS) / 1000u / s_slice_insns;
    if (want < CPI_MIN) want = CPI_MIN;
    if (want > CPI_MAX) want = CPI_MAX;
    s.cpi = (s.cpi * 3 + (uint32_t)want) / 4;  // a noisy frame should not yank it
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
