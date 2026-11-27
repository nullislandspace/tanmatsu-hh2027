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
#include "esp_err.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gl_input.h"
#include "graceloader.h"
#include "hal/lcd_types.h"
#include "nvs_flash.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"
#include "portmacro.h"

#ifdef HH_TESTKIT
#include "debugcon.h"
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

static size_t                     display_h_res        = 0;
static size_t                     display_v_res        = 0;
static bsp_display_color_format_t display_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB;
static bsp_display_endianness_t   display_data_endian  = BSP_DISPLAY_ENDIAN_LITTLE;
static pax_buf_t                  fb                   = {0};
static QueueHandle_t              input_event_queue    = NULL;

// ledmatrix.bin, read once off the card. Static rather than malloc'd: the
// interpreter's own RAM (8 KB), its flash (64 KB) and this are the emulator's
// whole footprint, and none of it wants to fail at the wrong moment.
static uint8_t  s_image[HH2027_IMAGE_SIZE];
static char     s_app_dir[128];  // graceloader's install basepath: where its files are
static unsigned s_pressed;       // bit i: BTN(i+1) held. ch643.c has no getter for this.
static int64_t  s_next_flash_save;
static bool     s_quit;

static void blit(void) {
    bsp_display_blit(0, 0, display_h_res, display_v_res, pax_buf_get_pixels(&fb));
}

// One screen worth of work: the badge framebuffer as it stands right now,
// pushed to the panel. Shared by the main loop and the test console so a
// WAIT+SHOT pair sees the frame the wait actually ran to.
static void render_frame(void) {
    badge_view_draw(&fb, ch643_screen_state(), badge_get_status(), s_pressed);
    blit();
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

static void handle_event(bsp_input_event_t const* event) {
    switch (event->type) {
        case INPUT_EVENT_TYPE_NAVIGATION: {
            bsp_input_navigation_key_t key = event->args_navigation.key;
            if (key == BSP_INPUT_NAVIGATION_KEY_F1) {
                s_quit = true;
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
    report_emitf("STATUS",
                 "{\"mode\":%u,\"state\":\"%s\",\"item\":%u,\"brightness\":%u,\"name\":\"%s\","
                 "\"cycles\":%llu,\"insns\":%llu,\"rows\":%" PRIu32 ",\"cpi\":%" PRIu32 ",\"resets\":%" PRIu32
                 ",\"standby\":%d,\"faulted\":%d,"
                 "\"cause\":%" PRIu32 ",\"pc\":\"%08" PRIx32 "\"}",
                 badge_app_mode(), console_state(), badge_running_item(), badge_brightness(), name,
                 (unsigned long long)st->cycles, (unsigned long long)st->insns, st->rows, st->cpi, st->resets,
                 st->standby ? 1 : 0, st->faulted ? 1 : 0, st->fault_cause, st->fault_pc);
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

// The test kit knows PING/RUN/EXIT/BADGELINK; these are this app's own. It
// only queues a line it recognises, so it asks here before calling
// console_line() with it.
static bool console_handles(char const* line) {
    static char const* const verbs[] = {"SHOT", "WAIT", "KEY", "CPI", "STATUS", "RESET", "SAVE"};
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
    if (screenshot_capture_to(&fb, shot))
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
    pax_background(&fb, 0xFF07090Bu);
    int x = 16;
    int y = 20;
    pax_draw_text(&fb, 0xFFFFB340u, pax_font_marker, 20, x, y, "HackerHotel 2027");
    pax_draw_text(&fb, 0xFFC4CED8u, pax_font_sky_mono, 12, x, y + 30, line1);
    if (line2) pax_draw_text(&fb, 0xFF737F8Cu, pax_font_sky_mono, 12, x, y + 48, line2);
    blit();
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
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB,
                .num_fbs                = 1,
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

    pax_buf_type_t format = PAX_BUF_24_888RGB;
    switch (display_color_format) {
        case BSP_DISPLAY_COLOR_FORMAT_16_565RGB:
            format = PAX_BUF_16_565RGB;
            break;
        case BSP_DISPLAY_COLOR_FORMAT_24_888RGB:
            format = PAX_BUF_24_888RGB;
            break;
        default:
            break;
    }

    // The Tanmatsu's panel is 480x800 raw and mounted landscape, so the buffer
    // stays raw and the orientation carries the turn: drawing then happens in
    // an 800x480 space, which is what badge_view.c lays out against.
    bsp_display_rotation_t display_rotation = bsp_display_get_default_rotation();
    pax_orientation_t      orientation      = PAX_O_UPRIGHT;
    switch (display_rotation) {
        case BSP_DISPLAY_ROTATION_90:
            orientation = PAX_O_ROT_CCW;
            break;
        case BSP_DISPLAY_ROTATION_180:
            orientation = PAX_O_ROT_HALF;
            break;
        case BSP_DISPLAY_ROTATION_270:
            orientation = PAX_O_ROT_CW;
            break;
        case BSP_DISPLAY_ROTATION_0:
        default:
            orientation = PAX_O_UPRIGHT;
            break;
    }

    pax_buf_init(&fb, NULL, display_h_res, display_v_res, format);
    pax_buf_reversed(&fb, display_data_endian == BSP_DISPLAY_ENDIAN_BIG);
    pax_buf_set_orientation(&fb, orientation);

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
#ifdef HH_TESTKIT
        pump_console();
#endif
        if (s_quit) break;

        int64_t const t0      = esp_timer_get_time();
        bool          running = badge_run_ms(BADGE_FRAME_MS);
        badge_pace(esp_timer_get_time() - t0, 0);
        pump_badge_log();

        render_frame();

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
    bsp_device_restart_to_launcher();
}
