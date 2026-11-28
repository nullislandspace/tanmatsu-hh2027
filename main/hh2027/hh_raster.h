// Drawing straight into the panel's RGB565 pixels. This is the whole
// rasteriser: ~150 lines of `static inline` leaves, no pax-gfx calls.
//
// pax-gfx is the right library for a screen that reshapes itself. This one
// is not: a handful of rects, circles and lines, drawn 30 times a second.
// What pax-gfx charges for that is per-pixel function-pointer dispatch,
// float geometry through a 2D transform stack consulted per point, and 32
// bits per pixel (1.15 MB of framebuffer, and 1.15 MB of PPA copy, per
// frame). Writing halfwords directly knows at compile time that a pixel is
// one uint16_t and that a logical step is one fixed pointer step, which is
// about as cheap as drawing on this hardware gets. Modelled on
// SynthEngine3D's se_direct565.h, which does the same thing for the 3D
// games.
//
// Colours are ARGB8888 at the call sites -- that is what the badge's own LED
// duties add up to -- and get packed to RGB565 once per primitive, not once
// per pixel.
//
// Coordinates are *logical*: x right, y down, in the unrotated space the
// layout is designed against (800x480 on a Tanmatsu). hh_fb_t carries the
// mapping into the panel's raw layout (480x800 there) as a base index plus
// two pointer steps, so nothing in an inner loop branches or multiplies.
// That mapping is pax-gfx's own orientation maths without pax-gfx's
// off-by-one; since nothing else in this app touches pixels (not pax-gfx,
// not the PPA copy, which is a raw 1:1 copy, not the screenshot, which goes
// through hh_get), it only has to be self-consistent, and it is.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

// Two of our own types, because that is all a rasteriser needs: a 32-bit
// colour and one of four ways a panel can be mounted. Nothing here includes
// pax-gfx, and no app source calls a pax-gfx function -- see README
// ("Drawing").

// ARGB8888, the same layout the rest of the Tanmatsu world uses.
typedef uint32_t hh_col_t;

// How the panel is mounted relative to the logical drawing space below. Same
// four cases pax-gfx's orientation enum has; named here so the mapping from
// the display driver's BSP_DISPLAY_ROTATION_* is the app's own business.
typedef enum {
    HH_O_UPRIGHT,   // raw = logical
    HH_O_ROT_CW,    // raw is the logical space turned 90 degrees clockwise
    HH_O_ROT_HALF,  // ...180
    HH_O_ROT_CCW,   // ...270
} hh_orientation_t;

// ARGB8888 -> the panel's RGB565 halfword, in the panel's byte order.
// Truncating the low bits is what every 565 conversion on this hardware
// does; `reversed` is the panel's, not the host's.
static inline uint16_t hh_pack565(hh_col_t color, bool reversed) {
    uint32_t const r = (color >> 16) & 0xFFu, g = (color >> 8) & 0xFFu, b = color & 0xFFu;
    uint16_t const v = (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    return reversed ? (uint16_t)__builtin_bswap16(v) : v;
}

// ...and back again, expanding by bit-replication so 0x1F becomes 0xFF and a
// screenshot does not look 8% darker than the screen.
static inline hh_col_t hh_unpack565(uint16_t packed, bool reversed) {
    if (reversed) packed = (uint16_t)__builtin_bswap16(packed);
    uint32_t const r = (packed >> 11) & 0x1Fu, g = (packed >> 5) & 0x3Fu, b = packed & 0x1Fu;
    return 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
}

// Blend two ARGB8888 colours, `percent` of `to`. pax_col_lerp's job, done
// where it costs nothing: the one place this is used is a lit LED's glow,
// and it is computed once per LED, not once per pixel.
static inline hh_col_t hh_mix(hh_col_t from, hh_col_t to, unsigned percent) {
    unsigned const w = percent > 100u ? 100u : percent;
    unsigned const f = 100u - w;
    unsigned const r = ((((from >> 16) & 0xFFu) * f + ((to >> 16) & 0xFFu) * w) / 100u) & 0xFFu;
    unsigned const g = ((((from >> 8) & 0xFFu) * f + ((to >> 8) & 0xFFu) * w) / 100u) & 0xFFu;
    unsigned const b = (((from & 0xFFu) * f + (to & 0xFFu) * w) / 100u) & 0xFFu;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

typedef struct {
    uint16_t* px;  // the panel's pixels, raw
    int       raw_w, raw_h;
    int       w, h;            // logical, i.e. what everything below takes
    int       base;            // index of logical (0, 0)
    int       step_x, step_y;  // halfword steps for +1 logical x / y
    bool      reversed;        // the panel's byte order, for hh_pack565/hh_unpack565
} hh_fb_t;

// Raw layout -> logical space. `raw_w` x `raw_h` is how the pixels are
// stored; the orientation is how the panel is mounted relative to what the
// code wants to see. main.c picks it from the display driver's rotation.
//
//   UPRIGHT  raw = ( lx,       ly      )  base 0                    step (+1,      +raw_w)
//   ROT_CW   raw = ( raw_w-1-ly, lx   )  base raw_w-1              step (+raw_w,  -1)
//   ROT_HALF raw = ( raw_w-1-lx, raw_h-1-ly )  base (raw_h-1)*raw_w + raw_w-1  step (-1, -raw_w)
//   ROT_CCW  raw = ( ly,       raw_h-1-lx )  base (raw_h-1)*raw_w  step (-raw_w, +1)
//
// index = raw_y * raw_w + raw_x, so logical y runs along a row under ROT_CW
// and hh_vrun writes a contiguous stretch of memory.
static inline bool hh_fb_init(hh_fb_t* fb, void* pixels, int raw_w, int raw_h, hh_orientation_t orientation,
                              bool reversed) {
    if (pixels == NULL || raw_w <= 0 || raw_h <= 0) return false;

    fb->px       = (uint16_t*)pixels;
    fb->raw_w    = raw_w;
    fb->raw_h    = raw_h;
    fb->reversed = reversed;

    switch (orientation) {
        case HH_O_ROT_CW:
            fb->w      = raw_h;
            fb->h      = raw_w;
            fb->base   = raw_w - 1;
            fb->step_x = raw_w;
            fb->step_y = -1;
            break;
        case HH_O_ROT_HALF:
            fb->w      = raw_w;
            fb->h      = raw_h;
            fb->base   = (raw_h - 1) * raw_w + (raw_w - 1);
            fb->step_x = -1;
            fb->step_y = -raw_w;
            break;
        case HH_O_ROT_CCW:
            fb->w      = raw_h;
            fb->h      = raw_w;
            fb->base   = (raw_h - 1) * raw_w;
            fb->step_x = -raw_w;
            fb->step_y = 1;
            break;
        case HH_O_UPRIGHT:
        default:
            fb->w      = raw_w;
            fb->h      = raw_h;
            fb->base   = 0;
            fb->step_x = 1;
            fb->step_y = raw_w;
            break;
    }
    return true;
}

static inline int hh_index(hh_fb_t const* fb, int x, int y) {
    return fb->base + x * fb->step_x + y * fb->step_y;
}

static inline void hh_put(hh_fb_t* fb, int x, int y, uint16_t packed) {
    if ((unsigned)x < (unsigned)fb->w && (unsigned)y < (unsigned)fb->h) fb->px[hh_index(fb, x, y)] = packed;
}

// A whole screen of one colour. Two halfwords at a time where the buffer
// allows it; this runs once per template, not once per frame.
static inline void hh_clear(hh_fb_t* fb, uint16_t packed) {
    size_t const n = (size_t)fb->raw_w * (size_t)fb->raw_h;

    if (((uintptr_t)fb->px & 3u) == 0) {
        uint32_t* const word = (uint32_t*)fb->px;
        for (size_t i = 0; i < n / 2; i++) word[i] = ((uint32_t)packed << 16) | (uint32_t)packed;
        if (n & 1u) fb->px[n - 1] = packed;
        return;
    }
    for (size_t i = 0; i < n; i++) fb->px[i] = packed;
}

// One logical column, y0..y1 inclusive, clipped to the screen. Under
// ROT_CW that is a contiguous run of memory, which is why every filled
// shape here scans by x.
static inline void hh_vrun(hh_fb_t* fb, int x, int y0, int y1, uint16_t packed) {
    if (x < 0 || x >= fb->w) return;
    if (y0 < 0) y0 = 0;
    if (y1 >= fb->h) y1 = fb->h - 1;
    if (y0 > y1) return;

    uint16_t* p    = fb->px + hh_index(fb, x, y0);
    int const step = fb->step_y;
    int       n    = y1 - y0 + 1;
    while (n-- > 0) {
        *p  = packed;
        p  += step;
    }
}

static inline void hh_hrun(hh_fb_t* fb, int y, int x0, int x1, uint16_t packed) {
    if (y < 0 || y >= fb->h) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= fb->w) x1 = fb->w - 1;
    if (x0 > x1) return;

    uint16_t* p    = fb->px + hh_index(fb, x0, y);
    int const step = fb->step_x;
    int       n    = x1 - x0 + 1;
    while (n-- > 0) {
        *p  = packed;
        p  += step;
    }
}

// x, y, width, height in logical pixels. Clipped, like everything else.
static inline void hh_rect(hh_fb_t* fb, int x, int y, int w, int h, uint16_t packed) {
    if (x < 0) {
        w += x;
        x  = 0;
    }
    if (y < 0) {
        h += y;
        y  = 0;
    }
    if (x + w > fb->w) w = fb->w - x;
    if (y + h > fb->h) h = fb->h - y;
    if (w <= 0 || h <= 0) return;

    uint16_t* col    = fb->px + hh_index(fb, x, y);
    int const step_x = fb->step_x, step_y = fb->step_y;

    for (int i = 0; i < w; i++) {
        uint16_t* p = col;
        for (int j = 0; j < h; j++) {
            *p  = packed;
            p  += step_y;
        }
        col += step_x;
    }
}

static inline void hh_rect_outline(hh_fb_t* fb, int x, int y, int w, int h, uint16_t packed) {
    if (w <= 0 || h <= 0) return;
    hh_hrun(fb, y, x, x + w - 1, packed);
    hh_hrun(fb, y + h - 1, x, x + w - 1, packed);
    hh_vrun(fb, x, y, y + h - 1, packed);
    hh_vrun(fb, x + w - 1, y, y + h - 1, packed);
}

// Bresenham, integer endpoints, inclusive. One pointer carried through the
// loop: the only arithmetic per pixel is the error term and two adds.
static inline void hh_line(hh_fb_t* fb, int x0, int y0, int x1, int y1, uint16_t packed) {
    int       dx = abs(x1 - x0), dy = -abs(y1 - y0);  // dy negative by design
    int const sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int       err    = dx + dy;
    int const step_x = sx > 0 ? fb->step_x : -fb->step_x;
    int const step_y = sy > 0 ? fb->step_y : -fb->step_y;

    uint16_t* p = fb->px + hh_index(fb, x0, y0);
    int       x = x0, y = y0;

    for (;;) {
        if ((unsigned)x < (unsigned)fb->w && (unsigned)y < (unsigned)fb->h) *p = packed;
        if (x == x1 && y == y1) break;
        int const e2 = 2 * err;
        if (e2 >= dy) {  // step in x
            err += dy;
            x   += sx;
            p   += step_x;
        }
        if (e2 <= dx) {  // step in y
            err += dx;
            y   += sy;
            p   += step_y;
        }
    }
}

// Filled disc. One quarter scanned by x, each column a contiguous run; the
// radius shrinks as x grows, so it is O(r) column walks, not O(r^2) tests.
static inline void hh_circle(hh_fb_t* fb, int cx, int cy, int r, uint16_t packed) {
    if (r < 0 || cx + r < 0 || cx - r >= fb->w || cy + r < 0 || cy - r >= fb->h) return;

    int const rr = r * r;
    int       y  = r;
    for (int dx = 0; dx <= r; dx++) {
        while (dx * dx + y * y > rr) y--;
        hh_vrun(fb, cx + dx, cy - y, cy + y, packed);
        if (dx) hh_vrun(fb, cx - dx, cy - y, cy + y, packed);
    }
}

// Its rim, midpoint style, 8 points at a time.
static inline void hh_circle_outline(hh_fb_t* fb, int cx, int cy, int r, uint16_t packed) {
    if (r <= 0) {
        hh_put(fb, cx, cy, packed);
        return;
    }

    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        hh_put(fb, cx + x, cy + y, packed);
        hh_put(fb, cx - x, cy + y, packed);
        hh_put(fb, cx + x, cy - y, packed);
        hh_put(fb, cx - x, cy - y, packed);
        hh_put(fb, cx + y, cy + x, packed);
        hh_put(fb, cx - y, cy + x, packed);
        hh_put(fb, cx + y, cy - x, packed);
        hh_put(fb, cx - y, cy - x, packed);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

// A pixel back out, for the test kit's PNG writer.
static inline hh_col_t hh_get(hh_fb_t const* fb, int x, int y) {
    if ((unsigned)x >= (unsigned)fb->w || (unsigned)y >= (unsigned)fb->h) return 0xFF000000u;
    return hh_unpack565(fb->px[hh_index(fb, x, y)], fb->reversed);
}
