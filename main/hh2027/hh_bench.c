// Measuring the emulator instead of guessing about it. See hh_bench.h for why.
//
// The three guest loops are written as raw instruction words, each one checked
// against the real assembler (riscv32-esp-elf-gcc -c -mno-relax, objdump -d), so
// what is timed is a known amount of work rather than whatever the badge happens
// to be doing at the moment. Running them against three buffers -- the app's own
// .bss (the same placement the live machine has), internal RAM, PSRAM -- says how
// much of the interpreter's time is the memory rather than the decode.
#include "hh_bench.h"
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ch643.h"
#include "esp_clk.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "hal/cache_hal.h"
#include "hal/cache_types.h"
#include "portmacro.h"
#include "report.h"
#include "rv32.h"

static char const TAG[] = "hh.bench";

// One run is this many instructions: long enough that the timer's own resolution
// and the loop's start-up are noise, short enough that ~9 runs freeze the badge
// for a couple of seconds instead of ten. A multiple of every loop's period.
#define BENCH_INSNS 240000u

// The bench's guest memory: this many bytes of code at 0x00000000, then this many
// bytes of data at 0x00004000. 64 KB of data is deliberately bigger than the P4's
// data cache, so a walk through it is a walk through misses.
#define BENCH_CODE 64u
#define BENCH_DATA 0x10000u
#define GUEST_DATA 0x00004000u

// The walk stores every BENCH_STRIDE bytes, 1024 trips, then a reset and an
// unconditional jump back: 4 instructions per trip and 2 for the wrap.
#define BENCH_STRIDE 64u
#define WALK_TRIPS   (BENCH_DATA / BENCH_STRIDE)
#define WALK_INSNS   (WALK_TRIPS * 4u + 2u)

// Assembler-verified, in running order. The registers are the ones the assembler
// prints (x1=ra x2=sp x3=gp x10=a0 x11=a1 x12=a2) and every branch is backward,
// assembled from a label, so the offsets are the ones binutils itself chose.
//
// calc: no memory at all -- fetch, decode, two register ops, branch.
static const uint32_t s_calc[] = {0x00108093u, 0x00110133u, 0xFE009CE3u};
// load: one hot word, written and read every trip. Cached, so what this costs is
// the interpreter's own load/store handling, not the memory.
static const uint32_t s_load[] = {0x00108093u, 0x00152023u, 0x00052183u, 0xFE009AE3u};
// walk: a store into a fresh cache line every trip. This is the one that feels
// PSRAM.
static const uint32_t s_walk[] = {0x00108093u, 0x00152023u, 0x04050513u, 0xFEB54AE3u, 0x00060513u, 0xFE0006E3u};

typedef struct {
    const char*     name;
    const uint32_t* code;
    unsigned        words;       // instructions in the loop
    unsigned        period;      // instructions in one trip round it
    unsigned        per_period;  // how many of them are the x1 increment
} hh_loop;

static const hh_loop s_loops[] = {
    {"calc", s_calc, 3, 3, 1},
    {"load", s_load, 4, 4, 1},
    {"walk", s_walk, 6, WALK_INSNS, WALK_TRIPS},
};

typedef struct {
    const char* name;
    uint8_t*    buf;
    bool        ready;
} hh_mem;

// "bss": the app's own memory, which is where the live machine's flash and RAM
// are too. Static on purpose -- it has to sit in the same segment they do.
static uint8_t  s_static[BENCH_CODE + BENCH_DATA] __attribute__((aligned(64)));
static uint8_t* s_internal;
static uint8_t* s_psram;

// No peripherals on purpose: a bench access outside the two windows is a bug in
// the bench, and mem_load/mem_store report that as a fault instead of quietly
// reading something.
static const rv32_ops s_ops = {0, 0, 0, 0, 0};

// x1 after `insns` instructions: a trip runs the increment once every
// period/per_period instructions, plus whatever part of an unfinished trip the
// tail leaves. Checked against the same three loops run through this interpreter
// on a PC before anything went onto the device.
static uint32_t expect_x1(hh_loop const* loop, uint64_t insns) {
    unsigned const stride = loop->period / loop->per_period;
    uint64_t const full   = insns / loop->period;
    uint64_t const rem    = insns % loop->period;
    uint64_t       want   = full * loop->per_period;
    if (rem != 0) {
        uint64_t const tail  = (rem + stride - 1) / stride;
        want                += tail > loop->per_period ? loop->per_period : tail;
    }
    return (uint32_t)want;
}

// Where an address actually is: PSRAM or not, executable, and whether a cache
// claims it. That last one matters more than it looks -- the P4's PSRAM is
// cached, so "it lives in PSRAM" does not by itself say how slow a miss is.
static void place_row(char* out, size_t left, char const* what, void const* addr) {
    uint32_t       level = 0, id = 0;
    bool const     cached = cache_hal_vaddr_to_cache_level_id((uint32_t)(uintptr_t)addr, 4, &level, &id);
    uint32_t const dline  = cached ? cache_hal_get_cache_line_size(level, CACHE_TYPE_DATA) : 0;
    uint32_t const iline  = cached ? cache_hal_get_cache_line_size(level, CACHE_TYPE_INSTRUCTION) : 0;
    int const      don    = cached ? (int)cache_hal_is_cache_enabled(level, CACHE_TYPE_DATA) : 0;

    snprintf(out, left,
             "{\"what\":\"%s\",\"p\":\"%08" PRIx32 "\",\"psram\":%d,\"exec\":%d,\"cached\":%d,\"level\":%" PRIu32
             ",\"id\":%" PRIu32 ",\"dline\":%" PRIu32 ",\"iline\":%" PRIu32 ",\"dcache_on\":%d}",
             what, (uint32_t)(uintptr_t)addr, (int)esp_ptr_external_ram(addr), (int)esp_ptr_executable(addr),
             (int)cached, level, id, dline, iline, don);
}

void hh_bench_memory(const hh_place* places, unsigned count) {
    char json[REPORT_JSON_MAX];
    char row[256];

    int len = snprintf(json, sizeof json,
                       "{\"cpu_hz\":%" PRIu32 ",\"xtal_hz\":%" PRIu32
                       ",\"core\":%d,"
                       "\"free_int\":%" PRIu32 ",\"big_int\":%" PRIu32 ",\"free_ps\":%" PRIu32 ",\"big_ps\":%" PRIu32
                       ",\"places\":[",
                       (uint32_t)esp_clk_cpu_freq(), (uint32_t)esp_clk_xtal_freq(), (int)xPortGetCoreID(),
                       (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                       (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                       (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
                       (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (len < 0 || (size_t)len >= sizeof json) return;

    // The interpreter's own code and the machine it runs, first: those two are
    // what the answer depends on. The caller adds what only it knows.
    hh_place const own[] = {
        {"interp", (void const*)(uintptr_t)rv32_run},
        {"benchfn", (void const*)(uintptr_t)hh_bench_interp},
        {"bssbuf", s_static},
        {"flash", ch643_flash()},
        {"ram", ch643_ram()},
    };
    unsigned const own_n = sizeof own / sizeof own[0];

    for (unsigned i = 0; i < own_n + count; i++) {
        hh_place const p = i < own_n ? own[i] : places[i - own_n];
        place_row(row, sizeof row, p.what, p.addr);
        size_t const used = (size_t)len;
        if (used + strlen(row) + 2 >= sizeof json) {
            ESP_LOGW(TAG, "MEM record is full after %u places", i);
            break;
        }
        len += snprintf(json + used, sizeof json - used, "%s%s", i ? "," : "", row);
    }

    size_t const used = (size_t)len;
    if (used + 2 >= sizeof json) return;
    snprintf(json + used, sizeof json - used, "]}");
    report_emit("MEM", json);
}

// One loop against one memory. Everything about the machine has the shape the
// live one has: two windows, code in the first, data in the second, one cycle
// charged per instruction, and nothing that can interrupt.
static void run_loop(hh_loop const* loop, hh_mem const* mem) {
    if (!mem->ready) {
        report_emitf("BENCH", "{\"loop\":\"%s\",\"mem\":\"%s\",\"ready\":0}", loop->name, mem->name);
        return;
    }

    rv32_t cpu;
    memset(&cpu, 0, sizeof cpu);
    memcpy(mem->buf, loop->code, loop->words * sizeof(uint32_t));
    memset(mem->buf + BENCH_CODE, 0, BENCH_DATA);

    cpu.windows[0]      = (rv32_window){0x00000000u, mem->buf, BENCH_CODE};
    cpu.windows[1]      = (rv32_window){GUEST_DATA, mem->buf + BENCH_CODE, BENCH_DATA};
    cpu.ops             = &s_ops;
    cpu.cycles_per_insn = 1;
    cpu.next_irq_cycle  = UINT64_MAX;               // no peripherals here: never asked
    cpu.x[10]           = GUEST_DATA;               // the walking address
    cpu.x[11]           = GUEST_DATA + BENCH_DATA;  // ...where it stops
    cpu.x[12]           = GUEST_DATA;               // ...and where it restarts

    int64_t const   t0   = esp_timer_get_time();
    rv32_stop const stop = rv32_run(&cpu, BENCH_INSNS);
    int64_t const   us   = esp_timer_get_time() - t0;

    uint32_t const want = expect_x1(loop, BENCH_INSNS);
    bool const     ok   = stop == RV32_RUN && !cpu.faulted && cpu.insns == BENCH_INSNS && cpu.x[1] == want;
    if (!ok)
        ESP_LOGW(TAG, "%s/%s: stop=%d faulted=%d cause=%" PRIu32 " pc=%08" PRIx32 " x1=%" PRIu32 " want=%" PRIu32,
                 loop->name, mem->name, stop, cpu.faulted, cpu.fault_cause, cpu.pc, cpu.x[1], want);

    // core_cy10 is what one guest instruction costs in core cycles, times ten to
    // keep the fraction, at the clock MEM reports.
    int64_t const cy10 = us > 0 ? us * (int64_t)esp_clk_cpu_freq() / 10 / (int64_t)BENCH_INSNS : 0;
    report_emitf(
        "BENCH",
        "{\"loop\":\"%s\",\"mem\":\"%s\",\"ready\":1,\"insns\":%" PRIu32
        ",\"us\":%lld,\"ips\":%lld,"
        "\"core_cy10\":%lld,\"x1\":%" PRIu32 ",\"want\":%" PRIu32 ",\"ok\":%d,\"psram\":%d,\"p\":\"%08" PRIu32 "\"}",
        loop->name, mem->name, (uint32_t)BENCH_INSNS, (long long)us, us > 0 ? (long long)BENCH_INSNS * 1000000 / us : 0,
        (long long)cy10, cpu.x[1], want, (int)ok, (int)esp_ptr_external_ram(mem->buf), (uint32_t)(uintptr_t)mem->buf);
}

// The same buffers read and written by plain C instead of by the interpreter: the
// scale the loop numbers are read against. Rates are megabytes a second, because
// bytes per microsecond is exactly that.
static void run_bandwidth(hh_mem const* mem) {
    if (!mem->ready) return;

    uint32_t* const   data = (uint32_t*)(void*)(mem->buf + BENCH_CODE);
    volatile uint32_t sink = 0;

    int64_t t0 = esp_timer_get_time();
    for (unsigned i = 0; i < BENCH_DATA / 4u; i++) sink += data[i];
    int64_t const read_us = esp_timer_get_time() - t0;

    t0 = esp_timer_get_time();
    for (unsigned i = 0; i < BENCH_DATA / 4u; i++) data[i] = i ^ 0x5a5a5a5au;
    int64_t const write_us = esp_timer_get_time() - t0;

    report_emitf("BENCH",
                 "{\"loop\":\"bandwidth\",\"mem\":\"%s\",\"ready\":1,\"bytes\":%" PRIu32
                 ",\"read_us\":%lld,\"write_us\":%lld,"
                 "\"read_mbs\":%lld,\"write_mbs\":%lld,\"sink\":%" PRIu32 "}",
                 mem->name, (uint32_t)BENCH_DATA, (long long)read_us, (long long)write_us,
                 read_us > 0 ? (long long)BENCH_DATA / read_us : 0, write_us > 0 ? (long long)BENCH_DATA / write_us : 0,
                 sink);
}

void hh_bench_interp(void) {
    hh_mem mem[] = {
        {"bss", s_static, true},
        {"internal", s_internal, false},
        {"psram", s_psram, false},
    };

    // Taken only for the bench and handed straight back: 64 KB of internal RAM is
    // not something an app wants to hold on to.
    s_internal   = heap_caps_aligned_alloc(64, sizeof s_static, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_psram      = heap_caps_aligned_alloc(64, sizeof s_static, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mem[1].buf   = s_internal;
    mem[1].ready = s_internal != NULL;
    mem[2].buf   = s_psram;
    mem[2].ready = s_psram != NULL;
    if (!s_internal) ESP_LOGW(TAG, "no %u bytes of internal RAM for the bench", (unsigned)sizeof s_static);
    if (!s_psram) ESP_LOGW(TAG, "no %u bytes of PSRAM for the bench", (unsigned)sizeof s_static);

    // bss first, then internal, then PSRAM, for every loop. Reversing the order
    // would say whether the caches still hold what the previous run put in them;
    // for a first look at the numbers the fixed order is the readable one.
    for (unsigned m = 0; m < sizeof mem / sizeof mem[0]; m++) {
        for (unsigned l = 0; l < sizeof s_loops / sizeof s_loops[0]; l++) run_loop(&s_loops[l], &mem[m]);
        run_bandwidth(&mem[m]);
    }

    heap_caps_free(s_internal);
    heap_caps_free(s_psram);
    s_internal = s_psram = NULL;
}
