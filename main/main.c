// HackerHotel 2027, emulated.
//
// The badge is a CH643Q with a starfish-shaped 16x24 LED matrix and four
// buttons. This app does not reimplement what that badge does. It runs the
// badge's own firmware -- assets/ledmatrix.bin, the same bytes a WCH-Link
// flashes -- on the RV32 interpreter in main/hh2027/ against a model of the
// chip's peripherals. Its main loop, its menu, its apps, its name tag and its
// persist records are all in the image and run out of it.
//
// What this file owns is the boundary between the badge and the Tanmatsu: the
// image going in, the keys, one frame of badge time per frame on screen, the
// badge's own flash kept between runs, and quitting back to the launcher.
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "badge.h"
#include "badge_view.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "ch643.h"
#include "driver/gpio.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gl_input.h"
#include "graceloader.h"
#include "hal/lcd_types.h"
#include "hh_raster.h"
#include "hh_text.h"
#include "usb_bridge.h"
#include "nvs_flash.h"
#include "portmacro.h"

#ifdef HH_TESTKIT
#include "debugcon.h"
#include "hh_bench.h"
#include "hh_symbols.h"
#include "report.h"
#include "screenshot.h"
#endif

static char const TAG[] = "hh2027";

// One frame of the screen is one frame of badge time: 33 ms is what the badge
// itself asks the matrix for, and the pace governor in badge.c then moves the
// interpreter's cycles-per-instruction until 33 ms of badge time costs about
// 33 ms of wall time. That is what keeps the emulated badge on its own clock
// instead of running as fast as the interpreter can feed it. A fixed slice,
// rather than "whatever the last frame really took", is also what stops a
// stalled frame (an SD write) from making the next one chase lost badge time.
#define BADGE_FRAME_MS  33u
// The badge's store.c and persist.c write into emulated flash. Mirror it to
// the card often enough that quitting to the launcher does not lose what the
// badge saved, but not every frame: this is a 64 KB file.
#define FLASH_SAVE_US   10000000
#define FLASH_FILE_NAME "badge.flash"

// The display driver's own framebuffers, flipped between like the pages of a
// book (see present()). Three, so a frame never waits for the panel to let go
// of one: the panel is reading one, one is queued for the next refresh, and
// the third is what this frame draws into. 768 KB each in RGB565.
#define HH_FB_COUNT 3
// Pixel buffers the PPA and the panel read by DMA have to be aligned to the
// cache line, and 128 is what the PPA moves at a time.
#define PIX_ALIGN   128u

static size_t                     display_h_res        = 0;
static size_t                     display_v_res        = 0;
static bsp_display_color_format_t display_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB;
static bsp_display_endianness_t   display_data_endian  = BSP_DISPLAY_ENDIAN_LITTLE;
static esp_lcd_panel_handle_t     s_panel;
static hh_fb_t                    s_fb[HH_FB_COUNT];
static void*                      s_fb_px[HH_FB_COUNT];
static size_t                     s_fb_bytes = 0;  // one buffer: raw_w * raw_h * 2
static int                        s_scan;          // the buffer the panel is reading
static int                        s_next;          // ...and the one it will read next
static int                        s_draw;          // ...and the one this frame draws into
static bool                       s_flip;          // flipping between the driver's buffers
static QueueHandle_t              input_event_queue = NULL;

// ledmatrix.bin, read once off the card. Static rather than malloc'd: the
// interpreter's own RAM (8 KB), its flash (64 KB) and this are the emulator's
// whole footprint, and none of it wants to fail at the wrong moment.
static uint8_t  s_image[HH2027_IMAGE_SIZE];
static char     s_app_dir[128];  // graceloader's install basepath: where its files are
static unsigned s_pressed;       // bit i: BTN(i+1) held. ch643.c has no getter for this.
static int64_t  s_next_flash_save;
static bool     s_quit;

// The panel says which buffer it has picked up. The driver switches to the
// buffer last passed to draw_bitmap() when it restarts its refresh, so
// "refresh done" means "I am reading what we last handed over".
//
// This runs in the display's interrupt, and graceloader skips it while the
// cache is disabled (a flash write). That only delays the bookkeeping by a
// refresh: the drawing buffer is chosen from the buffers that are *not* in the
// panel's hands, and the panel keeps whatever it has selected until the next
// draw_bitmap, so a stale record can cost a frame but cannot put the CPU and
// the panel in the same buffer. Nothing waits here, so there is nothing to
// wake and no semaphore to give.
static bool on_refresh_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t* edata, void* user_ctx) {
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_scan = s_next;
    return false;
}

// The buffer to draw into: neither the one the panel is reading nor the one it
// will read next. With three buffers there is always one. If the panel is the
// slower one, it goes on reading the same buffer and this keeps picking the
// third one -- the frames in between are skipped rather than torn.
static void choose_draw_buffer(void) {
    for (int i = 0; i < HH_FB_COUNT; i++) {
        if (i != s_scan && i != s_next) {
            s_draw = i;
            return;
        }
    }
    s_draw = (s_scan + 1) % HH_FB_COUNT;  // unreachable with three buffers
}

// Hand the finished frame to the panel.
static void present(void) {
    hh_fb_t* const back = &s_fb[s_draw];

    // Write the frame out of the cache and drop it from the cache. The
    // dropping matters: the PPA fills this same buffer by DMA two frames
    // later, behind the cache's back, and a line still held from this frame
    // would then carry this frame's pixels -- and a partial CPU write into it
    // (one Hershey glyph) would write them back over the new copy.
    esp_cache_msync(back->px, s_fb_bytes,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);

    if (s_flip) {
        // Page flip: draw_bitmap copies nothing, it selects this buffer for the
        // next refresh. Say so before the call, so a refresh that lands inside
        // it is recorded against the buffer it actually switched to.
        s_next = s_draw;
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, (int)display_h_res, (int)display_v_res, back->px);
        choose_draw_buffer();
    } else {
        bsp_display_blit(0, 0, display_h_res, display_v_res, back->px);
    }
}

// Where a frame's wall time goes, so "it runs slow" is a measurement and not a
// guess: the back-buffer copy queued, the interpreter, the badge's own log
// bytes, the raster (which includes waiting for that copy), and the hand-off to
// the panel. Averaged over recent frames -- one noisy frame should not yank the
// numbers -- and printed by STATUS. The 50 ms sleep that stands by a parked
// badge is not part of a frame and is not counted.
static int64_t s_us_blank, s_us_interp, s_us_log, s_us_draw, s_us_present, s_us_frame;

static void ema_us(int64_t* avg, int64_t sample) {
    *avg += (sample - *avg) / 4;
}

// How much interpretation a frame actually got, and what that says about the
// interpreter: `cpi` is cycles_per_insn, and one badge frame is 1.58M badge
// cycles, so a frame runs 1.58M/cpi instructions. insns_per_s is the same
// thing as raw speed -- the governor's fixed point is cpi = 48 / insns_per_us,
// so 1M instructions a second means cpi 48, and 48M means the badge's 48 MHz
// core is fully fed at cpi 1. Compare it against the host build, which runs
// the same interpreter at about 96M instructions a second.
static int64_t s_insns_frame, s_insns_per_s;

static void record_insns(uint64_t insns, int64_t interp_us) {
    s_insns_frame += ((int64_t)insns - s_insns_frame) / 4;
    if (insns && interp_us > 0) {
        int64_t const rate  = (int64_t)insns * 1000000 / interp_us;
        s_insns_per_s      += (rate - s_insns_per_s) / 4;
    }
}

static void record_frame_cost(int64_t blank_us, int64_t interp_us, int64_t log_us, int64_t draw_us,
                              int64_t present_us) {
    ema_us(&s_us_blank, blank_us);
    ema_us(&s_us_log, log_us);
    ema_us(&s_us_draw, draw_us);
    ema_us(&s_us_present, present_us);
    if (interp_us > 0) {  // a test console's SHOT frame has no badge time in it
        ema_us(&s_us_interp, interp_us);
        ema_us(&s_us_frame, blank_us + interp_us + log_us + draw_us + present_us);
    }
}

// One screen worth of work: blank from the back buffer, ink what the badge
// moved, hand it to the panel. Shared by the main loop and the test console so
// a WAIT+SHOT pair sees the frame the wait actually ran to.
static void render_frame(void) {
    hh_fb_t* const back = &s_fb[s_draw];
    int64_t const  t0   = esp_timer_get_time();
    badge_view_blank(back, badge_get_status());
    int64_t const t1 = esp_timer_get_time();
    badge_view_draw(back, ch643_screen_state(), s_pressed);
    int64_t const t2 = esp_timer_get_time();
    present();
    record_frame_cost(t1 - t0, 0, 0, t2 - t1, esp_timer_get_time() - t2);
}

// --- the badge's own flash, kept on the card -------------------------------

static void flash_path(char* out, unsigned max) {
    snprintf(out, max, "%s/" FLASH_FILE_NAME, s_app_dir);
}

static void save_flash(char const* why) {
    char path[192];
    flash_path(path, sizeof path);
    if (!badge_flash_save(path))
        ESP_LOGW(TAG, "could not save the badge's flash to %s (%s)", path, why);
    else
        ESP_LOGI(TAG, "saved the badge's flash (%s)", why);
}

// --- the firmware image ----------------------------------------------------

// ledmatrix.bin beside app.so, which is where both `make install` and the
// emulator's staging put it. Nothing here modifies what it reads: the image
// goes into emulated flash unchanged, at the address the boot ROM maps there.
static bool load_firmware(void) {
    char path[192];
    snprintf(path, sizeof path, "%s/" HH2027_IMAGE_NAME, s_app_dir);

    FILE* f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "no firmware at %s", path);
        return false;
    }
    // Size first: an image bigger than the model's flash is a mistake, not a
    // new badge revision, and reading it in anyway would truncate it silently.
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size < 0 || (unsigned long)size > sizeof s_image) {
        fclose(f);
        ESP_LOGE(TAG, "%s is %s -- expected at most %u bytes", path, size < 0 ? "unreadable" : "too large",
                 (unsigned)sizeof s_image);
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        ESP_LOGE(TAG, "could not read %s", path);
        return false;
    }

    size_t got = fread(s_image, 1, (size_t)size, f);
    fclose(f);

    if (got != (size_t)size || !got) {
        ESP_LOGE(TAG, "%s is %s -- expected %u bytes", path, got ? "short" : "empty", (unsigned)sizeof s_image);
        return false;
    }
    if (got != HH2027_IMAGE_SIZE)
        ESP_LOGW(TAG, "%s is %u bytes, not the %u this app was checked against", path, (unsigned)got,
                 (unsigned)HH2027_IMAGE_SIZE);

    ESP_LOGI(TAG, "loaded %s (%u bytes)", path, (unsigned)got);
    return true;
}

// --- buttons ---------------------------------------------------------------

// The four buttons in buttons.c's order, under the letters on the board
// (apps/hhapp.h): BTN1 SW1 A, BTN2 SW3 C, BTN3 SW2 B, BTN4 SW4 D.
// menu.c's default layout (MENU_KEYS_HORIZONTAL) makes A select, C previous,
// D next and B back; in the apps B and D raise and lower brightness, and A,
// B, C and D are the game controls.
#define BTN_A 0
#define BTN_C 1
#define BTN_B 2
#define BTN_D 3

static int button_for_key(bsp_input_navigation_key_t key) {
    switch (key) {
        case BSP_INPUT_NAVIGATION_KEY_RETURN:
        case BSP_INPUT_NAVIGATION_KEY_SELECT:
        case BSP_INPUT_NAVIGATION_KEY_SPACE_M:
            return BTN_A;
        case BSP_INPUT_NAVIGATION_KEY_LEFT:
        case BSP_INPUT_NAVIGATION_KEY_UP:
            return BTN_C;
        case BSP_INPUT_NAVIGATION_KEY_BACKSPACE:
        case BSP_INPUT_NAVIGATION_KEY_ESC:
            return BTN_B;
        case BSP_INPUT_NAVIGATION_KEY_RIGHT:
        case BSP_INPUT_NAVIGATION_KEY_DOWN:
            return BTN_D;
        case BSP_INPUT_NAVIGATION_KEY_GAMEPAD_A:
            return BTN_A;
        case BSP_INPUT_NAVIGATION_KEY_GAMEPAD_X:
            return BTN_C;
        case BSP_INPUT_NAVIGATION_KEY_GAMEPAD_B:
            return BTN_B;
        case BSP_INPUT_NAVIGATION_KEY_GAMEPAD_Y:
            return BTN_D;
        default:
            return -1;
    }
}

static void press_button(unsigned index, bool down) {
    if (index >= CH643_BUTTONS) return;
    badge_button(index, down);
    if (down)
        s_pressed |= 1u << index;
    else
        s_pressed &= ~(1u << index);
}

static void toggle_usb_mode(void);

static void handle_event(bsp_input_event_t const* event) {
    switch (event->type) {
        case INPUT_EVENT_TYPE_NAVIGATION: {
            bsp_input_navigation_key_t key = event->args_navigation.key;
            if (key == BSP_INPUT_NAVIGATION_KEY_F1) {
                s_quit = true;
                return;
            }
            if (key == BSP_INPUT_NAVIGATION_KEY_F2 && event->args_navigation.state != 0) {
                toggle_usb_mode();
                return;
            }
            int index = button_for_key(key);
            if (index >= 0) press_button((unsigned)index, event->args_navigation.state != 0);
            break;
        }
        case INPUT_EVENT_TYPE_ACTION:
            if (event->args_action.type == BSP_INPUT_ACTION_TYPE_POWER_BUTTON) s_quit = true;
            break;
        default:
            break;
    }
}

static void pump_input(void) {
    bsp_input_event_t event;
    while (xQueueReceive(input_event_queue, &event, 0) == pdTRUE) {
        handle_event(&event);
        if (s_quit) return;
    }
}

// --- the firmware's own console output -------------------------------------

// debug_output.c's printf bytes, which is how the badge says what it is doing
// (and how it complains). Passed through, not parsed.
static void pump_badge_log(void) {
    char line[256];
    for (;;) {
        unsigned n = badge_log(line, sizeof line - 1);
        if (!n) break;
        line[n] = '\0';
        ESP_LOGI(TAG, "badge: %s", line);
        if (n < sizeof line - 1) break;
    }
}

// --- debug console (main/testkit/, see README) -----------------------------

#ifdef HH_TESTKIT
// The listener's queue holds four lines, and a WAIT spends tens of frames in
// badge time without looking at it, so a script longer than that overflows the
// queue and loses commands -- including its own EXIT. So everything the
// listener has queued is moved here the moment it appears, and run from here
// in order: a long WAIT cannot starve the list because the list is this
// file's, not the queue's.
#define CONSOLE_LINES 16
static char     s_console[CONSOLE_LINES][DEBUGCON_LINE_MAX];
static unsigned s_console_head;
static unsigned s_console_count;

static void console_drain(void) {
    char line[DEBUGCON_LINE_MAX];
    while (debugcon_poll(line)) {
        if (s_console_count == CONSOLE_LINES) {
            ESP_LOGE(TAG, "console list full (%u), dropped: %s", s_console_count, line);
            break;
        }
        snprintf(s_console[(s_console_head + s_console_count) % CONSOLE_LINES], DEBUGCON_LINE_MAX, "%s", line);
        s_console_count++;
    }
}

static bool console_next(char* out, unsigned max) {
    if (!s_console_count) return false;
    snprintf(out, max, "%s", s_console[s_console_head]);
    s_console_head = (s_console_head + 1) % CONSOLE_LINES;
    s_console_count--;
    return true;
}

static char const* console_state(void) {
    static char state[24];
    switch (badge_app_mode()) {
        case HH_APP_MODE_CUSTOM:
            snprintf(state, sizeof state, "custom");
            break;
        case HH_APP_MODE_FLASH_PATTERN:
            snprintf(state, sizeof state, "pattern");
            break;
        case HH_APP_MODE_APP:
            snprintf(state, sizeof state, "app%u", badge_running_item());
            break;
        case HH_APP_MODE_NAMETAG:
            snprintf(state, sizeof state, "nametag");
            break;
        default:
            snprintf(state, sizeof state, "boot%u", badge_app_mode());
            break;
    }
    return state;
}

// Run badge time in frame-sized slices, paced like a normal frame, so a test
// can wait out a marquee or an animation and then take its shot.
static void console_wait(uint32_t badge_ms) {
    while (badge_ms && !s_quit) {
        uint32_t slice         = badge_ms > BADGE_FRAME_MS ? BADGE_FRAME_MS : badge_ms;
        badge_ms              -= slice;
        int64_t const t0       = esp_timer_get_time();
        bool          running  = badge_run_ms(slice);
        badge_pace(esp_timer_get_time() - t0, 0);
        pump_badge_log();
        if (!running) break;  // standby or a fault: waiting will not change that
        console_drain();      // the listener keeps queuing while we wait
    }
    render_frame();
}

static void console_status(void) {
    badge_status const* st = badge_get_status();
    char                name[HH_REC_NAME_LEN + 1];
    badge_name(name, sizeof name);
    int const frame_us = (int)s_us_frame;
    int const fps      = frame_us > 0 ? (int)(1000000 / frame_us) : 0;
    report_emitf("STATUS",
                 "{\"mode\":%u,\"state\":\"%s\",\"item\":%u,\"brightness\":%u,\"name\":\"%s\","
                 "\"cycles\":%llu,\"insns\":%llu,\"rows\":%" PRIu32 ",\"cpi\":%" PRIu32 ",\"resets\":%" PRIu32
                 ",\"standby\":%d,\"faulted\":%d,"
                 "\"cause\":%" PRIu32 ",\"pc\":\"%08" PRIx32
                 "\","
                 "\"frame_us\":%d,\"fps\":%d,\"blank_us\":%d,\"interp_us\":%d,"
                 "\"log_us\":%d,\"draw_us\":%d,\"present_us\":%d,"
                 "\"insns_frame\":%lld,\"insns_per_s\":%lld}",
                 badge_app_mode(), console_state(), badge_running_item(), badge_brightness(), name,
                 (unsigned long long)st->cycles, (unsigned long long)st->insns, st->rows, st->cpi, st->resets,
                 st->standby ? 1 : 0, st->faulted ? 1 : 0, st->fault_cause, st->fault_pc, frame_us, fps,
                 (int)s_us_blank, (int)s_us_interp, (int)s_us_log, (int)s_us_draw, (int)s_us_present,
                 (long long)s_insns_frame, (long long)s_insns_per_s);
}

// screenshot_capture_to() takes a path and does not create the directory, so
// the shot directory is made once here: every component of it, because
// /sd/hh2027/test is two levels below the card root the launcher mounted.
static void mkdir_parents(char const* path) {
    char copy[192];
    snprintf(copy, sizeof copy, "%s", path);
    for (char* p = copy + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(copy, 0777);
            *p = '/';
        }
    }
    mkdir(copy, 0777);
}

// Take the single USB PHY for the badge bridge (1209:d643): stop the
// debug console first, then select the device PHY, then install TinyUSB.
// On any failure, give the PHY back and restart the debug console.
static void switch_to_bridge(void) {
    if (usb_bridge_active()) return;
    debugcon_stop();
    if (!graceloader_usb_phy_select(1)) {
        ESP_LOGW(TAG, "usb_phy_select(1) failed, staying on debug console");
        debugcon_restart();
        return;
    }
    if (!usb_bridge_start()) {
        ESP_LOGW(TAG, "usb_bridge_start failed, returning to debug console");
        graceloader_usb_phy_select(0);
        debugcon_restart();
        return;
    }
    ESP_LOGI(TAG, "USB bridge active: badge as 1209:d643");
}

static void switch_to_debug(void);

// F2: switch between the debug console and the badge USB bridge.
static void toggle_usb_mode(void) {
    if (usb_bridge_active())
        switch_to_debug();
    else
        switch_to_bridge();
    badge_view_set_usb_bridge(usb_bridge_active());
}

// Give the PHY back to the debug console.
static void switch_to_debug(void) {
    if (!usb_bridge_active()) return;
    usb_bridge_stop();
    if (badge_isp_active()) badge_reset();  // leave boot-ROM park, back to user flash
    if (!graceloader_usb_phy_select(0)) {
        ESP_LOGW(TAG, "usb_phy_select(0) failed");
        return;
    }
    debugcon_restart();
    ESP_LOGI(TAG, "back on debug console");
}

// The test kit knows PING/RUN/EXIT/BADGELINK; these are this app's own. It
// only queues a line it recognises, so it asks here before calling
// console_line() with it.
static bool console_handles(char const* line) {
    static char const* const verbs[] = {"SHOT", "WAIT", "KEY", "CPI", "STATUS", "RESET", "SAVE", "MEM", "BENCH", "USBBRIDGE", "USBDEBUG"};
    for (unsigned i = 0; i < sizeof verbs / sizeof verbs[0]; i++) {
        size_t len = strlen(verbs[i]);
        if (strncmp(line, verbs[i], len) == 0 && (line[len] == '\0' || line[len] == ' ')) return true;
    }
    return false;
}

// Draws the current badge state and writes it out as a PNG, right here. It is
// not deferred to a later turn of the main loop: a piped script sends SHOT and
// EXIT in the same breath, and the loop is gone before it would get to a
// deferred capture.
static void take_shot(char const* name) {
    char shot[192];
    snprintf(shot, sizeof shot, "%s/%s.png", SCREENSHOT_DIR, name);
    render_frame();
    if (screenshot_capture_to(&s_fb[s_draw], shot))
        report_emitf("SHOT", "%s", shot);
    else
        ESP_LOGW(TAG, "screenshot %s failed: check that the card is mounted", shot);
}

// Returns false when the command asked the app to leave.
static bool console_line(char const* line) {
    char verb[32];
    char arg[64];
    int  fields = sscanf(line, "%31s %63[^\n]", verb, arg);
    if (fields < 1) return true;

    if (strcmp(verb, "EXIT") == 0 || strcmp(verb, "BADGELINK") == 0) {
        s_quit = true;
        return false;
    } else if (strcmp(verb, "SHOT") == 0) {
        take_shot(fields > 1 ? arg : "shot");
    } else if (strcmp(verb, "WAIT") == 0) {
        unsigned ms = 0;
        if (fields > 1) sscanf(arg, "%u", &ms);
        console_wait(ms);
    } else if (strcmp(verb, "KEY") == 0) {
        unsigned index = 0, down = 0;
        if (fields > 1 && sscanf(arg, "%u %u", &index, &down) == 2 && index >= 1 && index <= CH643_BUTTONS)
            press_button(index - 1, down != 0);
        else
            ESP_LOGW(TAG, "KEY wants '<1..4> <0|1>', got '%s'", arg);
    } else if (strcmp(verb, "CPI") == 0) {
        unsigned cpi = 0;
        if (fields > 1) sscanf(arg, "%u", &cpi);
        badge_pace(0, cpi);  // 0 hands control back to the governor
        ESP_LOGI(TAG, "cycles per instruction pinned at %u", cpi);
    } else if (strcmp(verb, "STATUS") == 0) {
        console_status();
    } else if (strcmp(verb, "RESET") == 0) {
        badge_reset();
        ESP_LOGI(TAG, "badge power-cycled");
    } else if (strcmp(verb, "SAVE") == 0) {
        save_flash("console");
    } else if (strcmp(verb, "MEM") == 0) {
        // Where this app's memory ended up. The two pointers only main.c knows:
        // the panel's own framebuffer and the firmware image.
        hh_place const places[] = {{"fb0", s_fb_px[0]}, {"image", s_image}};
        hh_bench_memory(places, sizeof places / sizeof places[0]);
    } else if (strcmp(verb, "BENCH") == 0) {
        // Blocks the loop for a couple of seconds: the badge stands still while
        // the interpreter is being timed against three kinds of memory.
        hh_bench_interp();
    } else if (strcmp(verb, "USBBRIDGE") == 0) {
        switch_to_bridge();
        badge_view_set_usb_bridge(usb_bridge_active());
    } else if (strcmp(verb, "USBDEBUG") == 0) {
        switch_to_debug();
        badge_view_set_usb_bridge(usb_bridge_active());
    } else {
        ESP_LOGW(TAG, "unknown command '%s'", verb);
    }
    return true;
}

static void pump_console(void) {
    char line[DEBUGCON_LINE_MAX];
    console_drain();
    while (console_next(line, sizeof line)) {
        if (!console_line(line)) return;
        console_drain();
        // Idle -- and only then -- is when the READY banner may come back.
        // While the script has lines still waiting it stays off, so the
        // records are not buried under READY.
        debugcon_set_busy(s_console_count != 0);
    }
}
#endif  // HH_TESTKIT

// --- boot ------------------------------------------------------------------

static void draw_boot_error(char const* line1, char const* line2) {
    hh_fb_t* const dst = &s_fb[s_draw];
    hh_clear(dst, hh_pack565(0xFF07090Bu, dst->reversed));
    int const x = 16, y = 20;
    hh_text_draw(dst, 0xFFFFB340u, x, y, "HackerHotel 2027", 22);
    hh_text_draw(dst, 0xFFC4CED8u, x, y + 34, line1, 14);
    if (line2) hh_text_draw(dst, 0xFF737F8Cu, x, y + 54, line2, 14);
    present();
}

// Wrap pixels in the logical drawing space badge_view.c lays out against: the
// panel is 480x800 raw and mounted landscape, so the buffers stay raw and the
// orientation carries the turn, which makes drawing happen in an 800x480 space.
static void init_fb(int i, void* pixels, hh_orientation_t orientation, bool reversed) {
    if (!hh_fb_init(&s_fb[i], pixels, (int)display_h_res, (int)display_v_res, orientation, reversed))
        ESP_LOGE(TAG, "could not set up framebuffer %d", i);
}

// The panel's rotation as the rasteriser's orientation. The buffers stay raw
// (480x800 on a Tanmatsu) and the turn lives in the mapping, so badge_view.c
// can lay out against an 800x480 logical space.
static hh_orientation_t orientation_for_display(void) {
    switch (bsp_display_get_default_rotation()) {
        case BSP_DISPLAY_ROTATION_90:
            return HH_O_ROT_CCW;
        case BSP_DISPLAY_ROTATION_180:
            return HH_O_ROT_HALF;
        case BSP_DISPLAY_ROTATION_270:
            return HH_O_ROT_CW;
        case BSP_DISPLAY_ROTATION_0:
        default:
            return HH_O_UPRIGHT;
    }
}

// The buffers everything draws into. The display driver's own are what a page
// flip needs: the panel reads one of them directly, so a frame costs no copy at
// all. If they are not there, one buffer of our own and a copy out per frame is
// the same picture with one 768 KB memcpy added.
static bool init_display_buffers(void) {
    s_fb_bytes = display_h_res * display_v_res * 2u;  // RGB565: two bytes a pixel
    if (s_fb_bytes == 0) return false;

    hh_orientation_t const orientation = orientation_for_display();
    bool const             reversed    = display_data_endian == BSP_DISPLAY_ENDIAN_BIG;

    esp_err_t res = bsp_display_get_panel(&s_panel);
    if (res == ESP_OK)
        res = esp_lcd_dpi_panel_get_frame_buffer(s_panel, HH_FB_COUNT, &s_fb_px[0], &s_fb_px[1], &s_fb_px[2]);

    s_flip = (res == ESP_OK && s_fb_px[0] && s_fb_px[1] && s_fb_px[2]);
    if (!s_flip) {
        ESP_LOGW(TAG, "no framebuffers from the display driver; copying the screen out every frame");
        s_panel    = NULL;
        s_fb_px[0] = heap_caps_aligned_alloc(PIX_ALIGN, s_fb_bytes, MALLOC_CAP_SPIRAM);
        if (s_fb_px[0] == NULL) {
            ESP_LOGE(TAG, "no PSRAM for a %u byte framebuffer", (unsigned)s_fb_bytes);
            return false;
        }
        memset(s_fb_px[0], 0, s_fb_bytes);
    }

    for (int i = 0; i < HH_FB_COUNT; i++) {
        if (s_fb_px[i]) init_fb(i, s_fb_px[i], orientation, reversed);
    }
    if (!s_flip) s_fb_px[1] = s_fb_px[2] = NULL;

    // The driver shows the first buffer after initialisation, and s_next says
    // the same, so the first frame draws into the second one.
    s_scan = s_next = s_draw = 0;
    if (s_flip) choose_draw_buffer();
    return true;
}

void app_main(void) {
    gpio_install_isr_service(0);

    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        res = nvs_flash_erase();
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to erase NVS flash: %d", res);
            return;
        }
        res = nvs_flash_init();
    }
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS flash: %d", res);
        return;
    }

    const bsp_configuration_t bsp_configuration = {
        .display =
            {
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB,
                .num_fbs                = HH_FB_COUNT,
            },
    };
    res = bsp_device_initialize(&bsp_configuration);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize BSP: %d", res);
        return;
    }

    res = bsp_display_get_parameters(&display_h_res, &display_v_res, &display_color_format, &display_data_endian);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get display parameters: %d", res);
        return;
    }

    // hh_raster.h writes uint16_t pixels, so a panel that negotiated something
    // else is not a detail to work around -- it is a different picture.
    if (display_color_format != BSP_DISPLAY_COLOR_FORMAT_16_565RGB) {
        ESP_LOGE(TAG, "display negotiated format %d, not RGB565; this app draws 16-bit pixels",
                 (int)display_color_format);
        bsp_device_restart_to_launcher();
        return;
    }

    if (!init_display_buffers()) {
        ESP_LOGE(TAG, "no drawing buffers");
        bsp_device_restart_to_launcher();
        return;
    }

    // The other half of page flipping: which buffer the panel has let go of.
    // Optional -- present() works without it, it just reuses buffers more
    // conservatively -- so a failure here is a warning, not a reason to leave.
    esp_lcd_dpi_panel_event_callbacks_t const display_cbs = {.on_refresh_done = on_refresh_done};
    res                                                   = graceloader_display_register_callbacks(&display_cbs, NULL);
    if (res != ESP_OK)
        ESP_LOGW(TAG, "no on_refresh_done from the display (%d); page flipping will be conservative", res);

    // The static picture, rendered once into the back buffer. Needs the
    // buffers' size, orientation and byte order, so it happens here.
    badge_view_init(&s_fb[s_draw]);

    ESP_ERROR_CHECK(gl_input_get_queue(&input_event_queue));

#ifdef HH_TESTKIT
    static debugcon_identity_t const identity = {
        .app     = "at.cavac.hh2027emu",
        .state   = console_state,
        .handles = console_handles,
    };
    debugcon_start(&identity);
    mkdir_parents(SCREENSHOT_DIR);
#endif

    char const* basepath = graceloader_get_install_basepath();
    snprintf(s_app_dir, sizeof s_app_dir, "%s", basepath ? basepath : "");
    if (!s_app_dir[0]) {
        ESP_LOGE(TAG, "graceloader gave no install basepath");
        draw_boot_error("This app runs the HackerHotel 2027 badge", "graceloader did not say where the app is");
        return;
    }

    // The badge's flash first: what store.c and persist.c left there last time
    // is what the firmware reads at power-on, so it has to be in place before
    // boot rather than patched in afterwards.
    char path[192];
    flash_path(path, sizeof path);
    if (badge_flash_load(path))
        ESP_LOGI(TAG, "restored the badge's flash from %s", path);
    else
        ESP_LOGI(TAG, "no %s -- a factory-fresh badge", path);

    if (!load_firmware()) {
        draw_boot_error("This app runs the HackerHotel 2027 badge", "ledmatrix.bin is missing beside app.so");
        vTaskDelay(pdMS_TO_TICKS(3000));
        bsp_device_restart_to_launcher();
        return;
    }

    // A badge that shipped has been through its factory test, and so goes
    // straight to its name tag. badge_boot seeds that record the way the
    // factory did; it is the only thing this app writes into emulated flash
    // before the firmware takes over.
    if (!badge_boot(s_image, HH2027_IMAGE_SIZE, false)) {
        draw_boot_error("ledmatrix.bin did not fit into emulated flash", NULL);
        vTaskDelay(pdMS_TO_TICKS(3000));
        bsp_device_restart_to_launcher();
        return;
    }

    s_next_flash_save = esp_timer_get_time() + FLASH_SAVE_US;

    while (!s_quit) {
        pump_input();
        usb_bridge_pump();
        // BOOT_MODE reset: guest parked in boot ROM, host-side ISP owns USB.
        if (badge_isp_active() && !usb_bridge_isp_mode() && usb_bridge_active())
            usb_bridge_enter_isp();
        if (usb_bridge_isp_exit_pending() && usb_bridge_exit_isp())
            badge_reset();  // ISP_END / no-host timeout: back into user flash
#ifdef HH_TESTKIT
        pump_console();
#endif
        if (s_quit) break;

        // Queue the back-buffer copy first and let the interpreter run while
        // the PPA does its 768 KB: the copy and the emulation overlap, which
        // is the point of having the back buffer at all.
        hh_fb_t* const back = &s_fb[s_draw];
        int64_t const  t0   = esp_timer_get_time();
        badge_view_blank(back, badge_get_status());
        int64_t const t1 = esp_timer_get_time();

        uint64_t const insns0  = badge_get_status()->insns;
        bool           running = badge_run_ms(BADGE_FRAME_MS);
        int64_t const  t2      = esp_timer_get_time();
        record_insns(badge_get_status()->insns - insns0, t2 - t1);
        pump_badge_log();
        int64_t const t3 = esp_timer_get_time();

        badge_view_draw(back, ch643_screen_state(), s_pressed);
        int64_t const t4 = esp_timer_get_time();
        present();
        int64_t const t5 = esp_timer_get_time();
        record_frame_cost(t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4);

        // Pace on the whole frame, not on the interpretation alone. The
        // governor's job is to make 33 ms of badge time cost 33 ms of wall
        // time, and the copy, the raster and the hand-off are part of what a
        // frame really costs. Charge them too and cycles_per_insn settles so
        // that interpreting and drawing together fit inside the frame; charge
        // only the interpreting and it takes the whole 33 ms by itself, adds
        // the drawing on top, and the badge runs in slow motion under 30 fps.
        badge_pace((uint64_t)(t5 - t0), 0);

        // Parked in standby(): the core is asleep until a button's EXTI edge
        // wakes it, so there is nothing to run. Keep showing the screen, but
        // do not spin on it.
        if (!running) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        if (esp_timer_get_time() >= s_next_flash_save) {
            save_flash("periodic");
            s_next_flash_save = esp_timer_get_time() + FLASH_SAVE_US;
        }
    }

    save_flash("on exit");
    ESP_LOGI(TAG, "leaving for the launcher");
    if (usb_bridge_active()) {
        usb_bridge_stop();
        if (!graceloader_usb_phy_select(0)) ESP_LOGW(TAG, "usb_phy_select(0) failed on exit");
    }
    bsp_device_restart_to_launcher();
}
