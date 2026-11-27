// Instruction-level trace of the badge, for finding out what the firmware
// actually does. Runs one instruction at a time and prints "pc encoding",
// which tools/host/hh_dis.py lines up against the firmware's own disassembly.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "badge.h"
#include "ch643.h"

static uint32_t read_at(const uint8_t* flash, uint32_t pc, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint32_t)flash[pc + i] << (8 * i);
    return v;
}

int main(int argc, char** argv) {
    const char* image_path = "assets/ledmatrix.bin";
    unsigned long n = 20000;
    unsigned long skip = 0;
    uint32_t watch = 0;  // stop when pc reaches this
    bool show_log = true;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--image") && v) image_path = v, i++;
        else if (!strcmp(a, "--n") && v) n = strtoul(v, NULL, 0), i++;
        else if (!strcmp(a, "--skip") && v) skip = strtoul(v, NULL, 0), i++;
        else if (!strcmp(a, "--watch") && v) watch = (uint32_t)strtoul(v, NULL, 0), i++;
        else if (!strcmp(a, "--nolog")) show_log = false;
        else { fprintf(stderr, "usage: %s [--image f] [--n n] [--skip n] [--watch hex] [--nolog]\n", argv[0]); return 2; }
    }

    FILE* f = fopen(image_path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", image_path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* image = malloc((size_t)size);
    if (!image || fread(image, 1, (size_t)size, f) != (size_t)size) return 1;
    fclose(f);
    if (!badge_boot(image, (uint32_t)size, false)) return 1;
    free(image);

    rv32_t* cpu = badge_cpu();
    const uint8_t* flash = ch643_flash();
    char log[512];

    for (unsigned long i = 0; i < n; i++) {
        if (cpu->halted) { printf("HALT pc=%08x cycles=%llu\n", cpu->pc, (unsigned long long)cpu->cycles); break; }
        if (cpu->faulted) { printf("FAULT cause=%u pc=%08x mtval=%08x\n", cpu->fault_cause, cpu->pc, cpu->fault_value); break; }
        if (watch && cpu->pc == watch) { printf("WATCH pc=%08x at insn %lu cycles=%llu\n", cpu->pc, i, (unsigned long long)cpu->cycles); break; }

        if (show_log) {
            unsigned got = badge_log(log, sizeof log - 1);
            if (got) { log[got] = '\0'; fwrite(log, 1, got, stdout); }
        }

        uint32_t pc = cpu->pc;
        if (pc < (uint32_t)CH643_FLASH_SIZE) {
            uint32_t half = read_at(flash, pc, 2);
            if ((half & 3u) != 3u)
                printf("%08x c:%04x", pc, half & 0xffffu);
            else
                printf("%08x w:%08x", pc, read_at(flash, pc, 4));
            printf(" a0=%08x a1=%08x a4=%08x a5=%08x a6=%08x a7=%08x sp=%08x s0=%08x ra=%08x mstatus=%08x"
                   " mcause=%08x\n",
                   cpu->x[10], cpu->x[11], cpu->x[14], cpu->x[15], cpu->x[16], cpu->x[17], cpu->x[2],
                   cpu->x[8], cpu->x[1], cpu->mstatus, cpu->mcause);
        } else {
            printf("%08x ????  (outside flash)\n", pc);
        }

        if (i >= skip) ch643_run(1);
        else if (ch643_run(1) == RV32_HALT) { /* keep polling */ }
    }
    return 0;
}
