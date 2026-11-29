// Measurement, not emulation: where this app's memory really ended up, and what
// the interpreter costs when its guest memory is in different kinds of RAM.
//
// The launcher loads app.so with one plain aligned_alloc() over all its
// segments (tanmatsu-graceloader components/kbelf/src/kbelfx.c), and ESP-IDF's
// default allocator sends anything bigger than SPIRAM_MALLOC_ALWAYSINTERNAL to
// PSRAM. So the interpreter's code, its 64 KB emulated flash and its 8 KB emulated
// RAM are all probably running out of PSRAM -- which is worth measuring instead of
// assuming, because the fix for a slow interpreter depends on which of them hurts.
//
// Nothing here is part of a frame, and nothing here is used by a frame. Both
// entry points are console verbs ("MEM", "BENCH") and print machine-readable
// records; see main/testkit/report.h.
#pragma once
#include <stdint.h>

// One address the MEM record should classify. main.c can only name the pointers
// it owns; hh_bench.c adds the interpreter's own code and the machine's flash
// and RAM by itself.
typedef struct {
    const char* what;
    const void* addr;
} hh_place;

// "MEM": clock, core, free heap, and for every address whether it is PSRAM and
// which cache (if any) covers it.
void hh_bench_memory(const hh_place* places, unsigned count);

// "BENCH": three guest loops of assembler-verified opcodes -- no memory at all,
// one hot word, and a walk through 64 KB -- each run three times, from the app's
// own .bss, from internal RAM and from PSRAM. Plus a plain read/write bandwidth
// pass over the same buffers, so the interpreter's numbers have a scale to read
// against. About two seconds in total, with the badge frozen while it runs.
void hh_bench_interp(void);
