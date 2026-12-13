#pragma once

#include <cstdint>

#include "button_utils.h"

struct USBGetStateData;

// touchpad_mouse config values.
enum TouchpadMouseMode : uint8_t {
    TouchpadMouseOff = 0,
    TouchpadMouseShared = 1,    // Touchpad moves the cursor and still reaches the gamepad report
    TouchpadMouseExclusive = 2, // While the mouse is active, the gamepad sees an idle touchpad
};

constexpr uint8_t TOUCHPAD_MOUSE_SPEED_MIN = 1;
constexpr uint8_t TOUCHPAD_MOUSE_SPEED_MAX = 20;
constexpr uint8_t TOUCHPAD_MOUSE_SPEED_DEFAULT = 10;
constexpr uint8_t TOUCHPAD_MOUSE_ACCEL_MAX = 10;
constexpr uint8_t TOUCHPAD_MOUSE_ACCEL_DEFAULT = 3;
// Default modifier button held with touchpad click to toggle the mouse on/off.
constexpr uint8_t TOUCHPAD_MOUSE_TOGGLE_BUTTON_DEFAULT = ButtonHome;
// Report ID of the mouse collection inside the consumer-control HID interface.
constexpr uint8_t TOUCHPAD_MOUSE_REPORT_ID = 3;

constexpr bool touchpad_mouse_toggle_button_valid(uint8_t button) {
    return button <= Disable && button != ButtonPad;
}

#ifdef ENABLE_WAKE_HID
void touchpad_mouse_tick(const USBGetStateData &state);
void touchpad_mouse_task();
void touchpad_mouse_on_usb_suspend();
void touchpad_mouse_on_usb_mount();
void touchpad_mouse_filter_report(USBGetStateData &report);
#else
static inline void touchpad_mouse_tick(const USBGetStateData &) {}
static inline void touchpad_mouse_task() {}
static inline void touchpad_mouse_filter_report(USBGetStateData &) {}
#endif
