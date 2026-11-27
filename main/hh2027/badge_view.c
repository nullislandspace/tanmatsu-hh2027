// The screen the emulator shows. See badge_view.h.
//
// The badge is drawn the way it is physically: the board outline, and one dot
// per matrix cell at the cell's own place on the board (badge_layout.h), so a
// frame here looks like the badge on the desk rather than like a 16x24 grid.
//
// What a cell is worth comes from the row scan (docs/LEDPWM_MATRIX.md): the
// duty LEDPWM put on the cell's pin, gamma-corrected back into the value the
// firmware meant, then scaled by the luminance byte the same row carried --
// the global brightness, which dims everything without moving the duty.
#include "badge_view.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "badge_layout.h"
#include "hh_symbols.h"
#include "pax_fonts.h"
#include "pax_text.h"

#define COL_BG         0xFF07090Bu
#define COL_PANEL      0xFF111419u
#define COL_PANEL_EDGE 0xFF232830u
#define COL_OUTLINE    0xFF3C4552u  // one pixel wide, so a step brighter than the panel edge
#define COL_OFF        0xFF191D23u  // a cell the scan is not lighting, so the shape reads
#define COL_TEXT       0xFFC4CED8u
#define COL_DIM        0xFF737F8Cu
#define COL_ACCENT     0xFFFFB340u
#define COL_BTN        0xFF3A4350u
#define COL_BTN_ON     0xFFFFFFFFu

// An RGB LED's three slots share one place, so the panel draws it once, in the
// colour its three duties make. Built from hh_rgb_slots on the first frame.
static uint8_t s_rgb_slot[HH_SLOTS];  // slot -> RGB index + 1; 0: a mono LED
static bool    s_classified;

static void classify(void) {
    if (s_classified) return;
    memset(s_rgb_slot, 0, sizeof s_rgb_slot);
    for (unsigned i = 0; i < HH_RGB_LEDS; i++) {
        for (unsigned k = 0; k < 3; k++) s_rgb_slot[hh_rgb_slots[i * 3 + k]] = (uint8_t)(i + 1);
    }
    s_classified = true;
}

// The board, in 1/100 mm about the grid's centre, to pixels.
typedef struct {
    float scale;   // pixels per 1/100 mm
    float cx, cy;  // where the grid's centre lands
} view_t;

static view_t plan(int width, int height, int panel_w) {
    float       board_w = (float)(HH_BOARD_MAX_X - HH_BOARD_MIN_X);
    float       board_h = (float)(HH_BOARD_MAX_Y - HH_BOARD_MIN_Y);
    float       area_w  = (float)(width - panel_w);
    const float margin  = 6.0f;

    view_t v;
    v.scale = fminf((area_w - 2 * margin) / board_w, ((float)height - 2 * margin) / board_h);
    if (v.scale < 0.01f) v.scale = 0.01f;
    // The starfish is not quite symmetric about the grid's centre, so centre
    // what is drawn rather than the origin.
    v.cx = area_w / 2 - v.scale * (HH_BOARD_MIN_X + HH_BOARD_MAX_X) / 2;
    v.cy = (float)height / 2 - v.scale * (HH_BOARD_MIN_Y + HH_BOARD_MAX_Y) / 2;
    return v;
}

// How bright one cell is on screen, 0..255.
//
// luminance -> brightness: LEDMatrix_SetBrightness() turns brightness b into
// b / 4 of the luminance PWM's 64 steps, and writes 0xFF for "full", so the
// byte in the DMA word inverts to b = 4 * luminance (0xFF: 255).
// duty -> value: the firmware applied layout_gamma on the way out.
static unsigned cell_value(const ch643_screen* sc, unsigned row, unsigned col) {
    unsigned lum        = sc->luminance[row];
    unsigned brightness = lum >= 64u ? 255u : lum * 4u;
    if (brightness > 255u) brightness = 255u;
    unsigned value = (hh_inv_gamma[sc->duty[row][col]] * (unsigned)hh_gain_q8[brightness]) >> 8;
    return value > 255u ? 255u : value;
}

static pax_col_t mono_color(unsigned value) {
    // The mono LEDs are white; a hair warm, so they read differently from the
    // RGB ones next to them.
    unsigned blue = value * 9u / 10u;
    return 0xFF000000u | (value << 16) | (value << 8) | blue;
}

// A lit cell: a core the size of the LED, and a wider soft ring around a
// bright one, the way an LED on a board looks.
static void draw_led(pax_buf_t* fb, float x, float y, pax_col_t color, unsigned value, float radius) {
    if (value >= 96u) {
        float glow = radius * 2.4f;
        pax_draw_circle(fb, pax_col_lerp(70, COL_BG, color), x, y, glow);
    }
    pax_draw_circle(fb, color, x, y, radius);
}

static void draw_board(pax_buf_t* fb, const view_t* v, const ch643_screen* sc) {
    const float lit = v->scale * 55.0f;  // a 1 mm LED, more or less
    const float off = fmaxf(1.0f, v->scale * 22.0f);

    for (unsigned i = 0; i < HH_OUTLINE_POINTS; i++) {
        unsigned next = (i + 1) % HH_OUTLINE_POINTS;
        // pax_draw_line, not pax_draw_thick_line: a thick line is dispatched as
        // a quad without applying the buffer's orientation, so on a rotated
        // panel (the Tanmatsu's) it would come out turned 90 degrees from
        // everything else. pax-gfx outlines its own shapes with pax_draw_line.
        pax_draw_line(fb, COL_OUTLINE, v->cx + hh_outline[i * 2] * v->scale, v->cy + hh_outline[i * 2 + 1] * v->scale,
                      v->cx + hh_outline[next * 2] * v->scale, v->cy + hh_outline[next * 2 + 1] * v->scale);
    }

    for (unsigned slot = 0; slot < HH_SLOTS; slot++) {
        float    x   = v->cx + hh_xy[slot * 2] * v->scale;
        float    y   = v->cy + hh_xy[slot * 2 + 1] * v->scale;
        unsigned rgb = s_rgb_slot[slot];

        if (rgb) {
            // Only the red slot's position is drawn: all three share it.
            if (hh_rgb_slots[(rgb - 1) * 3] != slot) continue;
            unsigned row = slot / HH_COLS, col = slot % HH_COLS;
            unsigned r = cell_value(sc, row, col);
            unsigned g = cell_value(sc, hh_rgb_slots[(rgb - 1) * 3 + 1] / HH_COLS, col);
            unsigned b = cell_value(sc, hh_rgb_slots[(rgb - 1) * 3 + 2] / HH_COLS, col);
            if (!(r | g | b)) {
                pax_draw_circle(fb, COL_OFF, x, y, off);
                continue;
            }
            draw_led(fb, x, y, 0xFF000000u | (r << 16) | (g << 8) | b, r > g ? (r > b ? r : b) : (g > b ? g : b), lit);
            continue;
        }

        unsigned value = cell_value(sc, slot / HH_COLS, slot % HH_COLS);
        if (!value) {
            pax_draw_circle(fb, COL_OFF, x, y, off);
            continue;
        }
        draw_led(fb, x, y, mono_color(value), value, lit);
    }
}

// The four buttons, in ch643_set_button()'s order, lit while held. Named with
// the firmware's letters (apps/hhapp.h), which is what the panel's legend uses.
static void draw_buttons(pax_buf_t* fb, const view_t* v, unsigned pressed) {
    static const char name[4] = {'A', 'C', 'B', 'D'};
    const float       r       = fmaxf(3.0f, v->scale * 190.0f);

    for (unsigned i = 0; i < HH_BUTTONS; i++) {
        float x    = v->cx + hh_button_xy[i * 2] * v->scale;
        float y    = v->cy + hh_button_xy[i * 2 + 1] * v->scale;
        bool  down = (pressed >> i) & 1u;

        pax_draw_circle(fb, down ? COL_BTN_ON : COL_BTN, x, y, r);
        pax_outline_circle(fb, down ? COL_ACCENT : COL_PANEL_EDGE, x, y, r + 1.0f);
        char label[2] = {name[i], '\0'};
        pax_draw_text(fb, down ? 0xFF101418u : COL_DIM, pax_font_sky_mono, 11, x - 3, y - 5, label);
    }
}

static const char* mode_name(unsigned mode) {
    switch (mode) {
        case HH_APP_MODE_CUSTOM:
            return "custom";
        case HH_APP_MODE_FLASH_PATTERN:
            return "pattern";
        case HH_APP_MODE_APP:
            return "app";
        case HH_APP_MODE_NAMETAG:
            return "name tag";
        default:
            return "starting";
    }
}

static void draw_panel(pax_buf_t* fb, int x, int w, const badge_status* st, unsigned pressed) {
    int h = pax_buf_get_height(fb);
    pax_draw_round_rect(fb, COL_PANEL, (float)x + 4, 4, (float)(w - 8), (float)(h - 8), 6);
    pax_outline_round_rect(fb, COL_PANEL_EDGE, (float)x + 4, 4, (float)(w - 8), (float)(h - 8), 6);

    int       tx = x + 16;
    int       y  = 20;
    const int dy = 16;

    pax_draw_text(fb, COL_ACCENT, pax_font_marker, 20, tx, y, "HackerHotel 2027");
    y += 24;
    pax_draw_text(fb, COL_DIM, pax_font_sky_mono, 10, tx, y, "CH643Q badge, original ledmatrix.bin");
    y += 22;

    char     line[96];
    unsigned mode = badge_app_mode();
    unsigned item = badge_running_item();
    char     name[HH_REC_NAME_LEN + 1];
    badge_name(name, sizeof name);
    if (!name[0]) strcpy(name, "-");

    snprintf(line, sizeof line, "mode       %s", mode_name(mode));
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "name       %s", name);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "brightness %u", badge_brightness());
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    if (item == 0xFFu)
        snprintf(line, sizeof line, "item       -");
    else
        snprintf(line, sizeof line, "item       %u", item);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += 22;

    // Badge time is the core's own: cycles at 48 MHz. Rows per badge second
    // is what the matrix is really being refreshed at.
    double badge_ms   = (double)st->cycles / (BADGE_CYCLES_PER_MS / 1000.0);
    double rows_per_s = badge_ms > 0.0 ? (double)st->rows * 1000.0 / badge_ms : 0.0;
    snprintf(line, sizeof line, "rows/s     %.0f", rows_per_s);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "cpi        %" PRIu32, st->cpi);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "cycles     %.1f Mc", (double)st->cycles / 1e6);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "insns      %.1f M", (double)st->insns / 1e6);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;
    snprintf(line, sizeof line, "resets     %" PRIu32, st->resets);
    pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 12, tx, y, line);
    y += dy;

    if (st->faulted) {
        snprintf(line, sizeof line, "FAULT cause %" PRIu32 " @ %08" PRIx32, st->fault_cause, st->fault_pc);
        pax_draw_text(fb, 0xFFFF6152u, pax_font_sky_mono, 12, tx, y, line);
    } else if (st->standby) {
        pax_draw_text(fb, COL_DIM, pax_font_sky_mono, 12, tx, y, "standby (press a key)");
    } else {
        pax_draw_text(fb, COL_DIM, pax_font_sky_mono, 12, tx, y, "running");
    }
    y += 24;

    pax_draw_text(fb, COL_ACCENT, pax_font_marker, 14, tx, y, "Keys");
    y                         += 18;
    static const char* keys[]  = {
        "Return/Space  A  menu, select",     "Up / Left     C  previous",      "Down / Right  D  next",
        "Backspace     B  back, brightness", "F1            quit to launcher",
    };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        pax_draw_text(fb, COL_DIM, pax_font_sky_mono, 11, tx, y, keys[i]);
        y += 14;
    }

    if (pressed) {
        y += 8;
        snprintf(line, sizeof line, "held: %s%s%s%s", (pressed & 1u) ? "A " : "", (pressed & 2u) ? "C " : "",
                 (pressed & 4u) ? "B " : "", (pressed & 8u) ? "D " : "");
        pax_draw_text(fb, COL_TEXT, pax_font_sky_mono, 11, tx, y, line);
    }
}

void badge_view_draw(pax_buf_t* fb, const ch643_screen* screen, const badge_status* status, unsigned pressed) {
    int width   = pax_buf_get_width(fb);
    int height  = pax_buf_get_height(fb);
    int panel_w = width >= 700 ? 300 : (width >= 480 ? 240 : width / 2);

    classify();
    view_t v = plan(width, height, panel_w);

    pax_background(fb, COL_BG);
    draw_panel(fb, width - panel_w, panel_w, status, pressed);
    draw_board(fb, &v, screen);
    draw_buttons(fb, &v, pressed);
}
