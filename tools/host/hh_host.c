// Host harness: runs the badge exactly as the Tanmatsu app does, on a plain
// desktop, so the machine model can be checked without a device.
//
//   cc -I main/hh2027 tools/host/hh_host.c main/hh2027/*.c -o work/hh_host
//   work/hh_host --seconds 5 --frames frame           (writes frameNNNN.pgm)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "badge.h"
#include "ch643.h"

static const char* s_out_dir = "work";

static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

// Physical brightness of one LED: the row's luminance byte scales the
// per-column PWM duty. `hh_inv_gamma` does this on the Tanmatsu; here the
// raw duty is good enough to see whether the row scan is being captured.
static int led_value(const ch643_screen* sc, unsigned row, unsigned col) {
    unsigned lum = sc->luminance[row] > 64u ? 64u : sc->luminance[row];
    return (int)((unsigned)sc->duty[row][col] * lum / 64u) * 255 / 255;
}

static void write_pgm(const char* dir, unsigned frame, const ch643_screen* sc) {
    char path[512];
    snprintf(path, sizeof path, "%s/frame%04u.pgm", dir, frame);
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
    fprintf(f, "P5\n%d %d\n255\n", LED_MATRIX_COLS, LED_MATRIX_ROWS);
    for (unsigned r = 0; r < LED_MATRIX_ROWS; r++)
        for (unsigned c = 0; c < LED_MATRIX_COLS; c++) fputc(led_value(sc, r, c), f);
    fclose(f);
}

static void draw_ascii(const ch643_screen* sc) {
    static const char* ramp = " .:-=+*#%@";
    for (unsigned r = 0; r < LED_MATRIX_ROWS; r++) {
        putchar('|');
        for (unsigned c = 0; c < LED_MATRIX_COLS; c++) {
            int v = led_value(sc, r, c);
            putchar(ramp[v * 9 / 255]);
        }
        printf("|  L=%u\n", sc->luminance[r]);
    }
}

static void flush_log(void) {
    char buf[512];
    unsigned n;
    while ((n = badge_log(buf, sizeof buf - 1)) != 0) {
        buf[n] = '\0';
        fwrite(buf, 1, n, stdout);
        if (buf[n - 1] != '\n') putchar('\n');
    }
}

// What the firmware's own row buffer looks like, straight out of emulated
// RAM: the addresses are from ledmatrix.map.
#define DMA_BUF     0x20000470u  // ch643_ledpwm.c's s_row_dma_buf
#define SHOWN       0x20000490u  // s_brightness: what the row scan reads
#define DRAWN       0x20000ce6u  // s_draw: what LEDMatrix_SetPixel writes
#define LUMINANCE   0x20000005u  // s_luminance: the luminance PWM duty
#define GLOB_BRIGHT 0x20000006u  // s_global_brightness
#define NEXT_ROW    0x20000056u  // s_next_row: the row the ISR will load next
#define LAST_ROW    0x20000057u  // s_last_loaded_row
#define S_REC       0x2000118cu  // persist.c's record_t in RAM
#define RAM_AT(a)   (ch643_ram() + ((a) - 0x20000000u))

static void dump_state(void) {
    char name[40];
    badge_name(name, sizeof name);
    printf("[dump] app_mode=%u running_item=%u brightness=%u name='%s'\n", badge_app_mode(), badge_running_item(), badge_brightness(), name);
    const uint8_t* reg = ch643_ledpwm_regs();
    const ch643_screen* sc = ch643_screen_state();
    printf("[dump] captured luminance:");
    for (unsigned r = 0; r < LED_MATRIX_ROWS; r++) printf(" %02x", sc->luminance[r]);
    printf("\n[dump] captured duty row0:");
    for (unsigned c = 0; c < LED_MATRIX_COLS; c++) printf(" %02x", sc->duty[0][c]);
    printf("\n");
    printf("[dump] LEDPWM:");
    for (unsigned i = 0; i < 0x1c; i++) printf(" %02x", reg[i]);
    printf("\n[dump] SWITCH=%08x DMA=%04x next_row=%llu\n",
           (unsigned)(reg[0] | (reg[1] << 8) | (reg[2] << 16) | (reg[3] << 24)),
           (unsigned)(reg[0x18] | (reg[0x19] << 8)),
           (unsigned long long)ch643_next_row_cycle());
    printf("[dump] s_luminance=%02x s_global_brightness=%02x\n", RAM_AT(LUMINANCE)[0],
           RAM_AT(GLOB_BRIGHT)[0]);
    printf("[dump] s_next_row=%u s_last_loaded_row=%u\n", RAM_AT(NEXT_ROW)[0], RAM_AT(LAST_ROW)[0]);
    const uint8_t* rec = ch643_flash() + 0xF400;
    printf("[dump] persist rec0:");
    for (unsigned i = 0; i < 16; i++) printf(" %02x", rec[i]);
    printf("\n");
    const uint8_t* ram = RAM_AT(S_REC);
    printf("[dump] persist s_rec:");
    for (unsigned i = 0; i < 16; i++) printf(" %02x", ram[i]);
    printf("\n");
    printf("[dump] s_row_dma_buf:");
    for (unsigned g = 0; g < 8; g++) {
        const uint8_t* p = RAM_AT(DMA_BUF) + g * 4;
        printf(" %02x%02x%02x%02x", p[3], p[2], p[1], p[0]);
    }
    printf("\n");
    for (unsigned r = 0; r < 4; r++) {
        printf("[dump] shown%u:", r);
        for (unsigned c = 0; c < LED_MATRIX_COLS; c++) printf(" %02x", RAM_AT(SHOWN)[r * 24 + c]);
        printf("\n[dump] draw%u:", r);
        for (unsigned c = 0; c < LED_MATRIX_COLS; c++) printf(" %02x", RAM_AT(DRAWN)[r * 24 + c]);
        printf("\n");
    }
}

static void dump_ledpwm_writes(unsigned count) {
    unsigned n = 0;
    const ch643_reg_write* w = ch643_ledpwm_writes(&n);
    printf("[writes] %u LEDPWM write(s), most recent %u:\n", n, count < n ? count : n);
    for (unsigned i = n > count ? n - count : 0; i < n; i++)
        printf("  pc=%04x off=%02x size=%u value=%08x\n", w[i].pc, w[i].off, w[i].size, w[i].value);
}

static void report_strays(void) {
    uint32_t addrs[64];
    unsigned n = ch643_stray_report(addrs, 64);
    if (!n) return;
    printf("[stray] %u unmodelled peripheral address(es):", n);
    for (unsigned i = 0; i < n; i++) printf(" %08x", addrs[i]);
    printf("\n");
}

int main(int argc, char** argv) {
    const char* image_path = "assets/ledmatrix.bin";
    const char* flash_path = NULL;
    double seconds = 3.0;
    unsigned frame_every_ms = 0;
    unsigned ascii_every_ms = 0;
    uint32_t fixed_cpi = 0;
    bool factory_test = false;
    int press_button = -1, press_at_ms = -1;
    unsigned dump_every_ms = 0;
    unsigned writes_count = 0;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--image") && v) image_path = v, i++;
        else if (!strcmp(a, "--flash") && v) flash_path = v, i++;
        else if (!strcmp(a, "--out") && v) s_out_dir = v, i++;
        else if (!strcmp(a, "--seconds") && v) seconds = atof(v), i++;
        else if (!strcmp(a, "--frames") && v) frame_every_ms = (unsigned)atoi(v), i++;
        else if (!strcmp(a, "--ascii") && v) ascii_every_ms = (unsigned)atoi(v), i++;
        else if (!strcmp(a, "--cpi") && v) fixed_cpi = (uint32_t)atoi(v), i++;
        else if (!strcmp(a, "--factory")) factory_test = true;
        else if (!strcmp(a, "--press") && v) {
            press_button = atoi(v);
            press_at_ms = (int)seconds * 1000 / 2;
        } else if (!strcmp(a, "--dump") && v) {
            dump_every_ms = (unsigned)atoi(v);
            if (!dump_every_ms) dump_every_ms = 1000;
            i++;
        } else if (!strcmp(a, "--writes") && v) {
            writes_count = (unsigned)atoi(v);
            if (!writes_count) writes_count = 16;
            i++;
        } else {
            fprintf(stderr,
                    "usage: %s [--image f] [--flash f] [--out dir] [--seconds s]\n"
                    "          [--frames ms] [--ascii ms] [--cpi n] [--factory]\n"
                    "          [--press 1..4] [--dump ms] [--writes n]\n",
                    argv[0]);
            return 2;
        }
    }

    long size;
    uint8_t* image = NULL;
    FILE* f = fopen(image_path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", image_path); return 1; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    image = malloc((size_t)size);
    if (!image || fread(image, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "cannot read %s\n", image_path);
        return 1;
    }
    fclose(f);

    if (flash_path) {
        if (!badge_flash_load(flash_path)) { fprintf(stderr, "cannot load %s\n", flash_path); return 1; }
        printf("[host] resumed flash %s\n", flash_path);
    }

    if (!badge_boot(image, (uint32_t)size, factory_test)) { fprintf(stderr, "badge_boot failed\n"); return 1; }
    free(image);
    printf("[boot] flash rec0: ");
    for (unsigned i = 0; i < 16; i++) printf(" %02x", ch643_flash()[0xF400 + i]);
    printf("\n[boot] app_mode=%u\n", badge_app_mode());
    if (fixed_cpi) badge_pace(0, fixed_cpi);

    printf("[host] image %s (%ld bytes) factory=%d target=%.2fs badge time\n",
           image_path, size, factory_test, seconds);

    unsigned long long wall0 = (unsigned long long)now_us();
    unsigned ms_run = 0, next_frame = 0, next_ascii = 0, next_press = (unsigned)(press_at_ms < 0 ? 0 : press_at_ms);
    unsigned next_dump = 0;
    bool alive = true;

    while (ms_run < (unsigned)(seconds * 1000.0) && alive) {
        if (press_button > 0 && ms_run == next_press) {
            badge_button((unsigned)press_button, true);
            printf("[host] BTN%d down at %ums\n", press_button, ms_run);
        }
        unsigned step = 16;
        long t0 = now_us();
        alive = badge_run_ms(step);
        long spent = now_us() - t0;
        ms_run += step;
        badge_pace((uint64_t)spent, fixed_cpi);

        if (press_button > 0 && ms_run == next_press + 200) badge_button((unsigned)press_button, false);

        flush_log();
        if (frame_every_ms && ms_run >= next_frame) { write_pgm(s_out_dir, ms_run / frame_every_ms, ch643_screen_state()); next_frame += frame_every_ms; }
        if (ascii_every_ms && ms_run >= next_ascii) { draw_ascii(ch643_screen_state()); printf("--- %ums\n", ms_run); next_ascii += ascii_every_ms; }
        if (dump_every_ms && ms_run >= next_dump) { dump_state(); next_dump += dump_every_ms; }
    }

    flush_log();
    report_strays();
    if (dump_every_ms) dump_state();
    if (writes_count) dump_ledpwm_writes(writes_count);

    const badge_status* st = badge_get_status();
    printf("[host] cycles=%llu insns=%llu cpi=%u standby=%d faulted=%d cause=%x epc=%x rows=%u resets=%u\n",
           (unsigned long long)st->cycles, (unsigned long long)st->insns, st->cpi, st->standby,
           st->faulted, st->fault_cause, st->fault_pc, st->rows, st->resets);
    printf("[host] badge time %ums ran in %lldms wall\n", ms_run,
           (long long)((unsigned long long)now_us() - wall0) / 1000LL);
    if (!alive) printf("[host] badge parked or faulted at %ums\n", ms_run);

    if (badge_flash_save("work/flash.bin")) printf("[host] flash saved to work/flash.bin\n");
    return st->faulted ? 3 : 0;
}
