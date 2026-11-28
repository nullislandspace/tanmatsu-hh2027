// See ppa_layer.h.
#include "ppa_layer.h"
#include <string.h>
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static char const TAG[] = "hh2027";

// The PPA and the PSRAM cache both want this: the ESP32-P4's external-memory
// buffers have to be aligned to the L1/L2 cache line, and 128 is what
// PPA_DATA_BURST_LENGTH_128 moves at a time.
#define HH_ALIGN 128u

// Longest a frame will wait for a copy it queued. The PPA moves a 480x800
// RGB565 buffer in a couple of milliseconds; a timeout here means the copy was
// never going to arrive, so say so and fall back rather than stall the frame.
#define HH_PPA_WAIT_MS 100

static size_t round_up(size_t value, size_t align) {
    return (value + align - 1) & ~(align - 1);
}

bool hh_layer_init(hh_layer_t* layer, hh_fb_t const* fb) {
    memset(layer, 0, sizeof *layer);

    if (fb == NULL || fb->px == NULL || fb->raw_w <= 0 || fb->raw_h <= 0) return false;

    size_t const size = (size_t)fb->raw_w * (size_t)fb->raw_h * sizeof *fb->px;
    layer->size       = round_up(size, HH_ALIGN);
    layer->pixels     = heap_caps_aligned_alloc(HH_ALIGN, layer->size, MALLOC_CAP_SPIRAM);
    if (!layer->pixels) {
        ESP_LOGW(TAG, "no PSRAM for the %u byte back buffer", (unsigned)layer->size);
        return false;
    }

    // Same raw layout, same orientation, same byte order as the screen. The
    // two buffers then mean the same pixels in the same places, so the copy is
    // a copy and the caller draws into this one with the coordinates it uses
    // on the screen.
    layer->fb    = *fb;
    layer->fb.px = (uint16_t*)layer->pixels;

    layer->ok    = true;
    layer->dirty = true;
    return true;
}

void hh_layer_free(hh_layer_t* layer) {
    if (!layer->pixels) return;
    heap_caps_free(layer->pixels);
    layer->pixels = NULL;
    layer->fb.px  = NULL;
    layer->ok     = false;
}

// One SRM client for the whole app: a 1:1 copy is the only job it is given.
static ppa_client_handle_t s_client;
static bool                s_client_failed;
static SemaphoreHandle_t   s_done;
static bool                s_copy_pending;

// Completion callback. On hardware this runs in the PPA's ISR, so all it may
// do is give the semaphore and report whether that woke a task; everything
// else waits to happen in the task that called hh_layer_finish. In the
// emulator it is called synchronously from ppa_do_scale_rotate_mirror, which
// is the same thing as a copy that finished before anything looked.
static bool on_trans_done(ppa_client_handle_t client, ppa_event_data_t* event_data, void* user_data) {
    (void)client;
    (void)event_data;
    (void)user_data;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

static bool ensure_client(void) {
    if (s_client) return true;
    if (s_client_failed) return false;

    if (s_done == NULL) s_done = xSemaphoreCreateBinary();
    if (s_done == NULL) {
        s_client_failed = true;
        return false;
    }

    ppa_client_config_t const config = {
        .oper_type             = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,  // one copy outstanding at a time
        .data_burst_length     = PPA_DATA_BURST_LENGTH_128,
    };
    if (ppa_register_client(&config, &s_client) != ESP_OK || s_client == NULL) {
        s_client        = NULL;
        s_client_failed = true;
        ESP_LOGW(TAG, "no PPA SRM client; drawing by hand");
        return false;
    }

    // Without the callback there is no way to know a copy landed, and waiting
    // for one that never arrives costs a whole frame each time.
    ppa_event_callbacks_t const cbs = {.on_trans_done = on_trans_done};
    if (ppa_client_register_event_callbacks(s_client, &cbs) != ESP_OK) {
        s_client        = NULL;
        s_client_failed = true;
        ESP_LOGW(TAG, "PPA client has no completion callback; drawing by hand");
        return false;
    }
    return true;
}

esp_err_t hh_layer_start(hh_layer_t* layer, hh_fb_t* dst) {
    if (!layer->ok || layer->broken) return ESP_ERR_INVALID_STATE;
    if (dst == NULL || dst->px == NULL) return ESP_ERR_INVALID_ARG;
    if (dst->raw_w != layer->fb.raw_w || dst->raw_h != layer->fb.raw_h || dst->reversed != layer->fb.reversed) {
        ESP_LOGW(TAG, "back buffer and screen disagree: %dx%d vs %dx%d", layer->fb.raw_w, layer->fb.raw_h, dst->raw_w,
                 dst->raw_h);
        layer->broken = true;
        return ESP_ERR_INVALID_ARG;
    }
    if (s_copy_pending) return ESP_ERR_INVALID_STATE;
    if (!ensure_client()) {
        layer->broken = true;
        return ESP_ERR_NOT_SUPPORTED;
    }

    // What the CPU drew into the layer lives in the cache; the PPA reads
    // memory. Write it out first.
    if (layer->dirty) {
        esp_cache_msync(layer->pixels, layer->size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
        layer->dirty = false;
    }
    // And what the CPU drew into the screen last frame has to leave the cache
    // too -- or it gets written back later, over the copy, as random bits of
    // last frame. Nothing writes into dst between here and hh_layer_finish, so
    // this is the only invalidation the copy needs.
    esp_cache_msync(dst->px, layer->size,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);

    ppa_srm_oper_config_t op = {0};
    op.in.buffer             = layer->pixels;
    op.in.pic_w = op.in.block_w = (uint32_t)dst->raw_w;
    op.in.pic_h = op.in.block_h = (uint32_t)dst->raw_h;
    op.in.block_offset_x        = 0;
    op.in.block_offset_y        = 0;
    op.in.srm_cm                = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer               = dst->px;
    op.out.buffer_size          = (uint32_t)layer->size;
    op.out.pic_w                = (uint32_t)dst->raw_w;
    op.out.pic_h                = (uint32_t)dst->raw_h;
    op.out.block_offset_x       = 0;
    op.out.block_offset_y       = 0;
    op.out.srm_cm               = PPA_SRM_COLOR_MODE_RGB565;
    op.rotation_angle           = PPA_SRM_ROTATION_ANGLE_0;
    op.scale_x                  = 1.0f;
    op.scale_y                  = 1.0f;
    op.alpha_update_mode        = PPA_ALPHA_NO_CHANGE;
    // The point of the whole layer: go away and copy while the emulated core
    // runs, and tell us when you are done.
    op.mode                     = PPA_TRANS_MODE_NON_BLOCKING;

    if (ppa_do_scale_rotate_mirror(s_client, &op) != ESP_OK) {
        ESP_LOGW(TAG, "PPA copy failed; drawing by hand");
        layer->broken = true;
        return ESP_FAIL;
    }

    s_copy_pending = true;
    return ESP_OK;
}

esp_err_t hh_layer_finish(hh_layer_t* layer, hh_fb_t* dst) {
    (void)layer;
    (void)dst;

    if (!s_copy_pending) return ESP_ERR_INVALID_STATE;
    s_copy_pending = false;

    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(HH_PPA_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "PPA copy did not finish; drawing by hand");
        layer->broken = true;
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
