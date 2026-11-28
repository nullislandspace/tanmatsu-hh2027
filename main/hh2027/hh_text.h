// Hershey text, drawn with lines into the panel's RGB565 pixels (hh_raster.h).
//
// The panel says a lot of words and does it over and over, so it wants a font
// that is cheap to draw and does not need a bitmap ROM: Hershey's roman
// simplex is a handful of line segments per glyph (hh_glyphs.h), and a line
// segment is the cheapest thing there is to draw. The built-in pax fonts are
// bitmaps -- pax_draw_text blends every pixel of every glyph, through a
// 32-bit buffer, which is the single most expensive thing a frame used to do.
//
// `size` is the whole line box in pixels: 21 units of cap height, 7 of
// descender (hh_glyphs.h), so a glyph is 0.75 * size tall and `y` is the top
// of the line. Pen positions stay in floats so glyph advances do not drift,
// and the rounding to whole pixels happens at each stroke's endpoints.
//
// The colour is packed to RGB565 once per string, not once per stroke.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "hh_glyphs.h"
#include "hh_raster.h"

// Pixels per font unit for a given line size.
static inline float hh_text_scale(unsigned size) {
    return (float)size / (float)HH_LINE_HEIGHT;
}

// How far the pen moves for one codepoint, in font units.
static inline unsigned hh_advance(unsigned char c) {
    if (c < HH_GLYPH_FIRST || c > HH_GLYPH_LAST) return HH_TOFU_ADV;
    return hh_glyph_adv[c - HH_GLYPH_FIRST];
}

// How wide a string is, in pixels.
static inline float hh_text_width(char const* str, unsigned size) {
    float scale = hh_text_scale(size), width = 0.0f;
    for (char const* p = str; *p; p++) width += hh_advance((unsigned char)*p);
    return width * scale;
}

// One glyph's strokes. Font units have y growing up from the baseline; the
// screen has y growing down, so the font's cap line lands at the top of the
// line box and everything hangs from there.
static inline void hh_glyph_strokes(hh_fb_t* fb, uint16_t packed, float x, float y, float scale, const int8_t* pts,
                                    unsigned n) {
    float x0 = 0.0f, y0 = 0.0f;
    bool  pen = false;

    for (unsigned i = 0; i < n; i++) {
        int vx = pts[i * 2], vy = pts[i * 2 + 1];
        if (vx == -1 && vy == -1) {  // Hershey's pen-up marker
            pen = false;
            continue;
        }
        float x1 = x + (float)vx * scale;
        float y1 = y + (float)(HH_CAP_HEIGHT - vy) * scale;
        if (pen) hh_line(fb, (int)(x0 + 0.5f), (int)(y0 + 0.5f), (int)(x1 + 0.5f), (int)(y1 + 0.5f), packed);
        x0  = x1;
        y0  = y1;
        pen = true;
    }
}

// Draw a string with its line box starting at (x, y). Returns how wide it came
// out, in pixels, which is what a following column needs to line up against.
static inline float hh_text_draw(hh_fb_t* fb, hh_col_t color, float x, float y, char const* str, unsigned size) {
    float const    scale  = hh_text_scale(size);
    uint16_t const packed = hh_pack565(color, fb->reversed);
    float          pen_x  = x;

    for (char const* p = str; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < HH_GLYPH_FIRST || c > HH_GLYPH_LAST) {
            hh_glyph_strokes(fb, packed, pen_x, y, scale, hh_tofu_pts, sizeof hh_tofu_pts / 2);
            pen_x += (float)HH_TOFU_ADV * scale;
            continue;
        }
        unsigned i = c - HH_GLYPH_FIRST;
        hh_glyph_strokes(fb, packed, pen_x, y, scale, hh_glyph_pts + hh_glyph_off[i], hh_glyph_n[i]);
        pen_x += (float)hh_advance(c) * scale;
    }
    return pen_x - x;
}

// The same, right-aligned to x + width. Used where a column of numbers has to
// read as a column.
static inline float hh_text_draw_right(hh_fb_t* fb, hh_col_t color, float x, float y, char const* str, unsigned size) {
    float width = hh_text_width(str, size);
    return hh_text_draw(fb, color, x - width, y, str, size);
}
