// gl_input.h - Graceloader merged input API for apps
//
// Apps should call these functions instead of the bsp_input_* equivalents.
// They behave identically to the BSP functions but transparently merge
// input from every source the graceloader knows about — the on-board
// Tanmatsu coprocessor keyboard, a USB HID keyboard plugged into the
// USB-A port, and (in future) other peripherals. A USB mouse and a USB
// gamepad are read on their own, with gl_input_read_mouse and
// gl_input_read_gamepad.
//
// The event queue returned by gl_input_get_queue receives SCANCODE,
// NAVIGATION and KEYBOARD (ASCII) events from every source. The polled
// gl_input_read_* functions return true if any source currently holds
// the key.

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "bsp/input.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initialize the graceloader input system. Called once by graceloader
// before the app entry point — apps do not need to call this.
//
// Brings up USB host + HID host on Core 0 so a plugged-in USB keyboard
// will inject events alongside the native keyboard.
esp_err_t gl_input_init(void);

// Get the merged event queue. Drop-in replacement for bsp_input_get_queue.
esp_err_t gl_input_get_queue(QueueHandle_t* out_queue);

// Read the merged held-state of a navigation key. Returns true if
// the native keyboard OR any connected USB keyboard currently holds
// the key. Drop-in replacement for bsp_input_read_navigation_key.
esp_err_t gl_input_read_navigation_key(bsp_input_navigation_key_t key, bool* out_state);

// Read the merged held-state of a scancode. Returns true if the native
// keyboard OR any connected USB keyboard currently holds the key.
// Drop-in replacement for bsp_input_read_scancode.
esp_err_t gl_input_read_scancode(bsp_input_scancode_t key, bool* out_state);

// Read the current state of an action. Pass-through to bsp_input_read_action
// today — USB devices don't generate action events.
esp_err_t gl_input_read_action(bsp_input_action_type_t action, bool* out_state);

// A USB mouse on the USB-A port, read in its boot protocol (buttons, x, y
// and, where the mouse sends it, the wheel).
//
// x, y and wheel are running totals since boot: an app keeps the values it
// read last time and takes the difference, so no movement is lost between
// two reads however long they are apart. presses[] count the presses of
// each button the same way, so a click shorter than an app's frame is not
// missed either. All of them wrap around; take differences in their own type.
#define GL_INPUT_MOUSE_LEFT   (1 << 0)
#define GL_INPUT_MOUSE_RIGHT  (1 << 1)
#define GL_INPUT_MOUSE_MIDDLE (1 << 2)

typedef struct {
    bool     connected;    // a mouse is plugged in
    uint8_t  buttons;      // held now: GL_INPUT_MOUSE_LEFT | _RIGHT | _MIDDLE
    uint8_t  presses[3];   // presses so far: left, right, middle
    int32_t  x;            // movement so far, in the mouse's counts; right is positive
    int32_t  y;            // down is positive
    int32_t  wheel;        // away from the user is positive
} gl_input_mouse_t;

// Read the mouse. Without one, out->connected is false and the totals
// keep their last values. Apps that must also run on a graceloader
// without this function can declare it weak and check it for NULL.
esp_err_t gl_input_read_mouse(gl_input_mouse_t* out);

// A keyboard that carries a trackball or touchpad on its own USB interface
// (the MNT Pocket Reform does) reads as one of these mice and as a keyboard
// at the same time, with buttons, x, y and wheel meaning the same as above.
// Two things such a device cannot report through here: its sideways scroll,
// which its firmware sends as AC Pan while its scroll key turns the ball
// into a scroll wheel, and the button press that switches it into that mode.

// A USB gamepad on the USB-A port: anything whose report descriptor has
// sticks or a hat switch (badgeteam/hid-host works that out, and knows the
// pads that must be asked before they send anything).
//
// HID numbers a pad's buttons but does not name them; the names below
// follow the numbering most pads use (that of a Stadia controller), so on
// some pads a name lands on another button. The d-pad comes from the hat
// switch or from buttons that act as one, never from a stick.
//
// presses[b] counts the presses of button bit b, like the mouse's: an app
// keeps what it read last and compares, so a tap shorter than its frame is
// not missed. They wrap around.
#define GL_INPUT_PAD_A      (1u << 0)
#define GL_INPUT_PAD_B      (1u << 1)
#define GL_INPUT_PAD_X      (1u << 2)
#define GL_INPUT_PAD_Y      (1u << 3)
#define GL_INPUT_PAD_SELECT (1u << 4)
#define GL_INPUT_PAD_START  (1u << 5)
#define GL_INPUT_PAD_L1     (1u << 6)
#define GL_INPUT_PAD_R1     (1u << 7)
#define GL_INPUT_PAD_L2     (1u << 8)
#define GL_INPUT_PAD_R2     (1u << 9)
#define GL_INPUT_PAD_L3     (1u << 10)
#define GL_INPUT_PAD_R3     (1u << 11)
#define GL_INPUT_PAD_HOME   (1u << 12)
#define GL_INPUT_PAD_UP     (1u << 13)
#define GL_INPUT_PAD_DOWN   (1u << 14)
#define GL_INPUT_PAD_LEFT   (1u << 15)
#define GL_INPUT_PAD_RIGHT  (1u << 16)
#define GL_INPUT_PAD_BUTTONS 17

typedef struct {
    bool     connected;                      // a gamepad is plugged in
    uint32_t buttons;                        // held now: GL_INPUT_PAD_*
    uint8_t  presses[GL_INPUT_PAD_BUTTONS];  // presses so far, per button bit
    int8_t   lx, ly;                         // left stick, -127 .. 127: right and down are positive
    int8_t   rx, ry;                         // right stick, the same
    uint8_t  lt, rt;                         // analog triggers, 0 .. 255; 0 on a pad without them
    uint16_t vid, pid;                       // the pad's USB vendor and product ID
} gl_input_gamepad_t;

// Read the gamepad. Without one, out->connected is false, the sticks are
// centred and no buttons are held. Like gl_input_read_mouse, apps that
// must also run on an older graceloader can declare it weak.
esp_err_t gl_input_read_gamepad(gl_input_gamepad_t* out);

#ifdef __cplusplus
}
#endif
