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
//
// A frame is two passes, because almost none of this screen changes:
//
//   1. the PPA copies the back buffer (ppa_layer.h) over the whole screen.
//      That buffer holds everything static -- the panel, the board outline, a
//      dark dot for every cell the scan is not lighting, the buttons at rest
//      and all the words -- rendered once, at startup, and re-rendered in
//      pieces only when the words change.
//   2. the CPU inks what moved: the cells this frame's scan lit, and a button
//      while it is held.
//
// The words are the one static-looking thing that is not quite static -- the
// counters move -- so they live in the back buffer too and get repainted there
// a few times a second, which is far cheaper than repainting them every frame.
// If the back buffer or the PPA is unavailable the first pass becomes a
// hand-drawn redraw of the same picture: a slower frame, never a wrong one.
#include "badge_view.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "badge_layout.h"
#include "esp_timer.h"
#include "hh_symbols.h"
#include "hh_text.h"
#include "ppa_layer.h"

#define COL_BG         0xFF07090Bu
#define COL_PANEL      0xFF111419u
#define COL_PANEL_EDGE 0xFF232830u
#define COL_OUTLINE    0xFF3C4552u  // one pixel wide, so a step brighter than the panel edge
#define COL_OFF        0xFF191D23u  // a cell the scan is not lighting, so the shape reads
#define COL_TEXT       0xFFC4CED8u
#define COL_DIM        0xFF737F8Cu
#define COL_ACCENT     0xFFFFB340u
#define COL_FAULT      0xFFFF6152u
#define COL_BTN        0xFF3A4350u
#define COL_BTN_ON     0xFFFFFFFFu

// How often the panel re-reads the emulated core and, if the answer moved,
// repaints its lines in the back buffer. The counters crawl; nobody can read
// them faster, and repainting them 30 times a second is most of the old cost.
#define PANEL_TEXT_US 200000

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

// --- the panel -------------------------------------------------------------

// Where everything on the panel goes, in pixels. Text sizes come from a single
// factor -- how the panel's width and the screen's height compare to the
// Tanmatsu's 300x480 -- so the same layout reads the same on a smaller panel.
typedef struct {
    int x, w;  // the panel's left edge and width
    int tx;    // the text column

    int title_size, sub_size, sub2_size, status_size, head_size, key_size;
    int title_y, sub_y, sub2_y, head_y;

    int status_y;  // the first label/value line
    int status_dy;
    int state_y;  // the running / standby / FAULT line
    int block_y;  // what to repaint when the status lines change
    int block_h;
    int value_dx;  // label column -> value column

    int key_y;  // the key legend
    int key_dy;
    int key_dx;  // key name -> the badge's own button letter
    int letter_dx;
    int held_y;  // "held: A C", drawn per frame rather than kept in the buffer
} panel_t;

// The panel's status lines as text. Kept as text so a frame can ask "did any
// of this change?" and skip the repaint when it did not.
typedef struct {
    char     mode[24];
    char     name[HH_REC_NAME_LEN + 1];
    char     brightness[8];
    char     item[16];
    char     rows[16];
    char     cpi[12];
    char     cycles[20];
    char     insns[20];
    char     resets[16];
    char     usb[24];
    char     state[64];
    hh_col_t state_col;
} panel_text_t;

static char const* const KEY_NAMES[]   = {"Return/Space", "Up / Left", "Down / Right", "Backspace", "F1", "F2"};
static char const* const KEY_LETTERS[] = {"A", "C", "D", "B", "", ""};
static char const* const KEY_ACTIONS[] = {"menu, select", "previous", "next", "back, brightness", "quit to launcher", "toggle USB bridge"};
#define KEY_LINES ((unsigned)(sizeof KEY_NAMES / sizeof KEY_NAMES[0]))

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

static int fsz(int base, float factor) {
    int size = (int)((float)base * factor + 0.5f);
    return size < 6 ? 6 : size;
}

static void layout(panel_t* p, view_t* v, int width, int height, int panel_w) {
    *v    = plan(width, height, panel_w);
    p->x  = width - panel_w;
    p->w  = panel_w;
    p->tx = p->x + 16;

    float factor = fminf((float)panel_w / 300.0f, (float)height / 480.0f);
    if (factor > 1.0f) factor = 1.0f;
    if (factor < 0.55f) factor = 0.55f;

    p->title_size  = fsz(18, factor);
    p->sub_size    = fsz(14, factor);
    p->sub2_size   = fsz(12, factor);
    p->status_size = fsz(14, factor);
    p->head_size   = fsz(16, factor);
    p->key_size    = fsz(13, factor);

    // Two columns: every label the same width, every value starting at the
    // same x. Hershey is proportional, so the offset comes from the widest
    // label rather than from counting characters.
    p->value_dx = (int)(hh_text_width("brightness", p->status_size)) + 8;

    int widest_name = 0, widest_letter = 0;
    for (unsigned i = 0; i < KEY_LINES; i++) {
        int w_name   = (int)hh_text_width(KEY_NAMES[i], p->key_size);
        int w_letter = (int)hh_text_width(KEY_LETTERS[i], p->key_size);
        if (w_name > widest_name) widest_name = w_name;
        if (w_letter > widest_letter) widest_letter = w_letter;
    }
    p->key_dx    = widest_name + 10;
    p->letter_dx = widest_letter + 10;

    int y       = 18;
    p->title_y  = y;
    y          += p->title_size + 6;
    p->sub_y    = y;
    y          += p->sub_size + 4;
    p->sub2_y   = y;
    y          += p->sub2_size + 12;

    p->status_y   = y;
    p->status_dy  = p->status_size + 6;
    y            += 10 * p->status_dy;
    p->state_y    = y;
    y            += p->status_size + 20;

    p->block_y = p->status_y - 6;
    p->block_h = p->state_y + p->status_size + 6 - p->block_y;

    p->head_y  = y;
    y         += p->head_size + 8;
    p->key_y   = y;
    p->key_dy  = p->key_size + 6;
    p->held_y  = y + (int)KEY_LINES * p->key_dy + 12;
}

static bool s_usb_bridge;

// What the core is doing, turned into words. Cheap enough to do every time the
// panel looks; what costs is drawing them.
static void build_text(panel_text_t* out, badge_status const* st) {
    unsigned mode = badge_app_mode();
    unsigned item = badge_running_item();

    snprintf(out->mode, sizeof out->mode, "%s", mode_name(mode));
    badge_name(out->name, sizeof out->name);
    if (!out->name[0]) strcpy(out->name, "-");
    snprintf(out->brightness, sizeof out->brightness, "%u", badge_brightness());
    if (item == 0xFFu)
        snprintf(out->item, sizeof out->item, "-");
    else
        snprintf(out->item, sizeof out->item, "%u", item);

    // Badge time is the core's own: cycles at 48 MHz. Rows per badge second is
    // what the matrix is really being refreshed at.
    double badge_ms   = (double)st->cycles / (BADGE_CYCLES_PER_MS / 1000.0);
    double rows_per_s = badge_ms > 0.0 ? (double)st->rows * 1000.0 / badge_ms : 0.0;
    snprintf(out->rows, sizeof out->rows, "%.0f", rows_per_s);
    snprintf(out->cpi, sizeof out->cpi, "%" PRIu32, st->cpi);
    snprintf(out->cycles, sizeof out->cycles, "%.1f Mc", (double)st->cycles / 1e6);
    snprintf(out->insns, sizeof out->insns, "%.1f M", (double)st->insns / 1e6);
    snprintf(out->resets, sizeof out->resets, "%" PRIu32, st->resets);
    snprintf(out->usb, sizeof out->usb, "%s", s_usb_bridge ? "badge 1209:d643" : "debug console");

    if (st->faulted) {
        snprintf(out->state, sizeof out->state, "FAULT cause %" PRIu32 " @ %08" PRIx32, st->fault_cause, st->fault_pc);
        out->state_col = COL_FAULT;
    } else if (st->standby) {
        snprintf(out->state, sizeof out->state, "standby (press a key)");
        out->state_col = COL_DIM;
    } else {
        snprintf(out->state, sizeof out->state, "running");
        out->state_col = COL_DIM;
    }
}

static void draw_status_block(hh_fb_t* dst, panel_t const* p, panel_text_t const* t) {
    static char const* const labels[10] = {"mode", "name",   "brightness", "item",  "rows/s",
                                           "cpi",  "cycles", "insns",      "resets", "usb"};
    char const* values[10] = {t->mode, t->name, t->brightness, t->item, t->rows, t->cpi, t->cycles, t->insns, t->resets, t->usb};

    int y = p->status_y;
    for (unsigned i = 0; i < 10; i++) {
        hh_text_draw(dst, COL_DIM, p->tx, y, labels[i], p->status_size);
        hh_text_draw(dst, COL_TEXT, p->tx + p->value_dx, y, values[i], p->status_size);
        y += p->status_dy;
    }
    hh_text_draw(dst, t->state_col, p->tx, p->state_y, t->state, p->status_size);
}

static void draw_keys(hh_fb_t* dst, panel_t const* p) {
    hh_text_draw(dst, COL_ACCENT, p->tx, p->head_y, "Keys", p->head_size);
    int y = p->key_y;
    for (unsigned i = 0; i < KEY_LINES; i++) {
        hh_text_draw(dst, COL_TEXT, p->tx, y, KEY_NAMES[i], p->key_size);
        if (KEY_LETTERS[i][0]) hh_text_draw(dst, COL_ACCENT, p->tx + p->key_dx, y, KEY_LETTERS[i], p->key_size);
        hh_text_draw(dst, COL_DIM, p->tx + p->key_dx + p->letter_dx, y, KEY_ACTIONS[i], p->key_size);
        y += p->key_dy;
    }
}

// --- the board -------------------------------------------------------------

// A circle, logical floats in, whole pixels out. Packing the colour here keeps
// the packing out of the shape loops in hh_raster.h.
static void fill_circle(hh_fb_t* fb, float x, float y, float r, hh_col_t color) {
    hh_circle(fb, (int)(x + 0.5f), (int)(y + 0.5f), (int)(r + 0.5f), hh_pack565(color, fb->reversed));
}

static void ring_circle(hh_fb_t* fb, float x, float y, float r, hh_col_t color) {
    hh_circle_outline(fb, (int)(x + 0.5f), (int)(y + 0.5f), (int)(r + 0.5f), hh_pack565(color, fb->reversed));
}

// The gain each row's luminance byte implies, worked out once per frame rather
// than once per cell: all 24 cells in a row share it.
static uint16_t s_gain[HH_ROWS];

static void row_gains(ch643_screen const* sc) {
    for (unsigned row = 0; row < HH_ROWS; row++) {
        unsigned lum        = sc->luminance[row];
        // LEDMatrix_SetBrightness() turns brightness b into b / 4 of the
        // luminance PWM's 64 steps, and writes 0xFF for "full", so the byte in
        // the DMA word inverts to b = 4 * luminance (0xFF: 255).
        unsigned brightness = lum >= 64u ? 255u : lum * 4u;
        if (brightness > 255u) brightness = 255u;
        s_gain[row] = hh_gain_q8[brightness];
    }
}

// How bright one cell is on screen, 0..255. The duty is what the firmware
// applied layout_gamma to on the way out.
static unsigned cell_value(ch643_screen const* sc, unsigned row, unsigned col) {
    unsigned value = (hh_inv_gamma[sc->duty[row][col]] * (unsigned)s_gain[row]) >> 8;
    return value > 255u ? 255u : value;
}

static hh_col_t mono_color(unsigned value) {
    // The mono LEDs are white; a hair warm, so they read differently from the
    // RGB ones next to them.
    unsigned blue = value * 9u / 10u;
    return 0xFF000000u | (value << 16) | (value << 8) | blue;
}

// A lit cell: a core the size of the LED, and a wider soft ring around a
// bright one, the way an LED on a board looks.
static void draw_led(hh_fb_t* fb, float x, float y, hh_col_t color, unsigned value, float radius) {
    if (value >= 96u) {
        float glow = radius * 2.4f;
        fill_circle(fb, x, y, glow, hh_mix(COL_BG, color, 70));
    }
    fill_circle(fb, x, y, radius, color);
}

// The starfish outline and a dark dot for every cell, which is the part of the
// board that never changes. Drawn into the back buffer.
static void draw_board_static(hh_fb_t* dst, view_t const* v) {
    const float    off = fmaxf(1.0f, v->scale * 22.0f);
    uint16_t const ink = hh_pack565(COL_OUTLINE, dst->reversed);

    for (unsigned i = 0; i < HH_OUTLINE_POINTS; i++) {
        unsigned next = (i + 1) % HH_OUTLINE_POINTS;
        hh_line(dst, (int)(v->cx + hh_outline[i * 2] * v->scale + 0.5f),
                (int)(v->cy + hh_outline[i * 2 + 1] * v->scale + 0.5f),
                (int)(v->cx + hh_outline[next * 2] * v->scale + 0.5f),
                (int)(v->cy + hh_outline[next * 2 + 1] * v->scale + 0.5f), ink);
    }
    for (unsigned slot = 0; slot < HH_SLOTS; slot++) {
        unsigned rgb = s_rgb_slot[slot];
        if (rgb && hh_rgb_slots[(rgb - 1) * 3] != slot) continue;  // an RGB LED's three slots are one dot
        fill_circle(dst, v->cx + hh_xy[slot * 2] * v->scale, v->cy + hh_xy[slot * 2 + 1] * v->scale, off, COL_OFF);
    }
}

// The cells this frame's scan is lighting. Everything else is already on screen
// as the dark dot the back buffer carries.
static void draw_board_cells(hh_fb_t* fb, view_t const* v, ch643_screen const* sc) {
    const float lit = v->scale * 55.0f;  // a 1 mm LED, more or less

    row_gains(sc);

    for (unsigned slot = 0; slot < HH_SLOTS; slot++) {
        unsigned rgb = s_rgb_slot[slot];
        if (rgb && hh_rgb_slots[(rgb - 1) * 3] != slot) continue;

        unsigned row = slot / HH_COLS, col = slot % HH_COLS;
        float    x = v->cx + hh_xy[slot * 2] * v->scale;
        float    y = v->cy + hh_xy[slot * 2 + 1] * v->scale;

        if (!rgb) {
            unsigned value = cell_value(sc, row, col);
            if (!value) continue;
            draw_led(fb, x, y, mono_color(value), value, lit);
            continue;
        }

        // All three slots of an RGB LED share a place, so it is drawn once, in
        // the colour its three duties make.
        unsigned r = cell_value(sc, row, col);
        unsigned g = cell_value(sc, hh_rgb_slots[(rgb - 1) * 3 + 1] / HH_COLS, col);
        unsigned b = cell_value(sc, hh_rgb_slots[(rgb - 1) * 3 + 2] / HH_COLS, col);
        if (!(r | g | b)) continue;
        draw_led(fb, x, y, 0xFF000000u | (r << 16) | (g << 8) | b, r > g ? (r > b ? r : b) : (g > b ? g : b), lit);
    }
}

// The four buttons, in ch643_set_button()'s order. At rest they are part of the
// back buffer; only a held one is drawn per frame.
static void draw_button(hh_fb_t* dst, view_t const* v, unsigned index, bool down) {
    static char const name[4]  = {'A', 'C', 'B', 'D'};  // the firmware's letters (apps/hhapp.h)
    const float       r        = fmaxf(3.0f, v->scale * 190.0f);
    float             x        = v->cx + hh_button_xy[index * 2] * v->scale;
    float             y        = v->cy + hh_button_xy[index * 2 + 1] * v->scale;
    char              label[2] = {name[index], '\0'};

    fill_circle(dst, x, y, r, down ? COL_BTN_ON : COL_BTN);
    ring_circle(dst, x, y, r + 1.0f, down ? COL_ACCENT : COL_PANEL_EDGE);
    // Right-aligned on the button, so the letter sits on its centre whatever
    // width it has.
    hh_text_draw_right(dst, down ? 0xFF101418u : COL_DIM, x + 4.0f, y - 4.0f, label, 11);
}

static void draw_buttons(hh_fb_t* dst, view_t const* v, unsigned pressed) {
    for (unsigned i = 0; i < HH_BUTTONS; i++) draw_button(dst, v, i, (pressed >> i) & 1u);
}

// --- the whole picture -----------------------------------------------------

static hh_layer_t   s_layer;
static panel_t      s_panel;
static view_t       s_view;
static panel_text_t s_text;
static int          s_laid_w, s_laid_h;  // the screen size s_panel and the back buffer are for
static bool         s_laid;              // ...and they are valid
static int64_t      s_next_text;

// Everything that does not change from frame to frame.
static void draw_static(hh_fb_t* dst, int width, int height) {
    panel_t const* p   = &s_panel;
    bool const     rev = dst->reversed;

    hh_clear(dst, hh_pack565(COL_BG, rev));
    hh_rect(dst, p->x + 4, 4, p->w - 8, height - 8, hh_pack565(COL_PANEL, rev));
    hh_rect_outline(dst, p->x + 4, 4, p->w - 8, height - 8, hh_pack565(COL_PANEL_EDGE, rev));

    hh_text_draw(dst, COL_ACCENT, p->tx, p->title_y, "HackerHotel 2027", p->title_size);
    hh_text_draw(dst, COL_DIM, p->tx, p->sub_y, "CH643Q starfish badge", p->sub_size);
    hh_text_draw(dst, COL_DIM, p->tx, p->sub2_y, "original ledmatrix.bin, as flashed", p->sub2_size);

    draw_status_block(dst, p, &s_text);
    draw_keys(dst, p);

    draw_board_static(dst, &s_view);
    draw_buttons(dst, &s_view, 0);
}

static void build(void) {
    draw_static(&s_layer.fb, s_layer.fb.w, s_layer.fb.h);
    s_layer.dirty = true;
}

// Re-read the core, and repaint the panel's status lines where they live -- in
// the back buffer, so the cost is paid a few times a second instead of every
// frame.
static void refresh_text(badge_status const* st) {
    int64_t now = esp_timer_get_time();
    if (now < s_next_text) return;
    s_next_text = now + PANEL_TEXT_US;

    panel_text_t next;
    build_text(&next, st);
    if (memcmp(&next, &s_text, sizeof next) == 0) return;
    s_text = next;

    if (!s_layer.ok) return;  // the hand-drawn path draws the words anyway
    hh_rect(&s_layer.fb, s_panel.x + 6, s_panel.block_y, s_panel.w - 12, s_panel.block_h,
            hh_pack565(COL_PANEL, s_layer.fb.reversed));
    draw_status_block(&s_layer.fb, &s_panel, &s_text);
    s_layer.dirty = true;
}

// What a held button looks like, said again in words. Only ever on the screen
// frame: the next copy from the back buffer wipes it.
static void draw_held(hh_fb_t* fb, unsigned pressed) {
    char line[48];
    snprintf(line, sizeof line, "held: %s%s%s%s", (pressed & 1u) ? "A " : "", (pressed & 2u) ? "C " : "",
             (pressed & 4u) ? "B " : "", (pressed & 8u) ? "D " : "");
    hh_text_draw(fb, COL_TEXT, s_panel.tx, s_panel.held_y, line, s_panel.key_size);
}

// Lay out for the screen in front of us, and rebuild the back buffer if it is
// not the screen the back buffer was built for. One try per screen size, so a
// machine with no PSRAM does not spend every frame failing to allocate one.
static void ensure_layout(hh_fb_t const* fb, badge_status const* status) {
    int const width   = fb->w;
    int const height  = fb->h;
    int const panel_w = width >= 700 ? 300 : (width >= 480 ? 240 : width / 2);

    if (s_laid && width == s_laid_w && height == s_laid_h) return;

    hh_layer_free(&s_layer);
    classify();
    layout(&s_panel, &s_view, width, height, panel_w);
    build_text(&s_text, status);
    if (hh_layer_init(&s_layer, fb)) build();
    s_laid   = true;
    s_laid_w = width;
    s_laid_h = height;
}

void badge_view_set_usb_bridge(bool active) { s_usb_bridge = active; }

void badge_view_init(hh_fb_t const* fb) {
    ensure_layout(fb, badge_get_status());
}

void badge_view_blank(hh_fb_t* fb, const badge_status* status) {
    ensure_layout(fb, status);
    refresh_text(status);
    // Go now; hh_layer_finish is what waits. A refusal here is not an error to
    // report, it is the signal for badge_view_draw to draw the frame by hand.
    hh_layer_start(&s_layer, fb);
}

void badge_view_draw(hh_fb_t* fb, const ch643_screen* screen, unsigned pressed) {
    // The static picture, or -- if there is no back buffer or the PPA said no
    // -- the same picture drawn again by hand.
    if (hh_layer_finish(&s_layer, fb) != ESP_OK) draw_static(fb, fb->w, fb->h);

    draw_board_cells(fb, &s_view, screen);
    for (unsigned i = 0; i < HH_BUTTONS; i++) {
        if ((pressed >> i) & 1u) draw_button(fb, &s_view, i, true);
    }
    if (pressed) draw_held(fb, pressed);
}
