// A second framebuffer, and the PPA copy that puts it on screen.
//
// Most of the screen does not change from frame to frame: the panel, the
// starfish outline, the dots for every cell the scan is not lighting, the
// buttons at rest and all the words. Rendering those every frame is what makes
// a frame slow. So they are rendered once into this buffer and each frame
// starts by having the PPA copy it over the screen in one go -- 768 KB of
// pixel movement done by hardware instead of by the CPU -- after which the
// frame only has to ink what actually moved.
//
// The copy is submitted asynchronously: `hh_layer_start` queues it and
// returns, so the interpreter can run while the PPA works, and
// `hh_layer_finish` waits for it before anything draws on top of the copy.
// That ordering is the whole point -- start it as early in the frame as
// possible, wait for it as late as possible.
//
// Both buffers are the same raw size and format, allocated 128-byte aligned
// in PSRAM, which is what the PPA asks for. If any of that is not available
// (no PSRAM, no PPA client, a format the PPA cannot copy), the layer says so
// once and the caller falls back to drawing everything by hand: a slower
// frame, never a broken one.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "hh_raster.h"

typedef struct {
    hh_fb_t fb;  // drawing target: same raw layout and logical space as the screen
    void*   pixels;
    size_t  size;    // bytes, rounded up to what the PPA wants
    bool    ok;      // allocated and usable
    bool    broken;  // the PPA said no once: do not keep asking
    bool    dirty;   // the CPU wrote into it since the last copy
} hh_layer_t;

// Mirror fb: same raw dimensions, same orientation, same byte order. Takes no
// ownership of anything in fb.
bool hh_layer_init(hh_layer_t* layer, hh_fb_t const* fb);
void hh_layer_free(hh_layer_t* layer);

// Queue a 1:1 copy of the layer over dst and return straight away. What the
// CPU wrote into the layer is written out of the cache first, and dst's stale
// cache lines are dropped before the copy starts -- otherwise the CPU would
// write last frame's pixels back over it, as random bits of last frame.
esp_err_t hh_layer_start(hh_layer_t* layer, hh_fb_t* dst);

// Wait for that copy. dst's stale cache lines were already dropped before the
// copy was submitted, so what is drawn here lands on the copy rather than on
// last frame's pixels. Returns ESP_ERR_TIMEOUT if the PPA never said done,
// ESP_ERR_INVALID_STATE if this layer has no copy outstanding.
esp_err_t hh_layer_finish(hh_layer_t* layer, hh_fb_t* dst);
