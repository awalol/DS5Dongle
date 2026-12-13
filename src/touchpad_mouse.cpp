// Touchpad-as-mouse: turns DualSense touchpad input into a relative HID mouse
// (Report ID 3 on the consumer-control interface) so the controller can drive
// the host's cursor.
//
//   one finger moves     -> cursor movement (speed + simple acceleration)
//   two fingers move     -> vertical / horizontal scroll (natural direction)
//   touchpad click       -> left button, or right button with two fingers down
//   quick tap            -> left click; two-finger tap -> right click (can be disabled)
//   toggle button + touchpad click -> toggle the mouse on/off at runtime (default: PS)
//
// Enabled with touchpad_mouse (1: shared with the gamepad, 2: mouse only) and a
// USB reconnect so the mouse collection is enumerated.

#include "touchpad_mouse.h"

#include <cmath>
#include <cstdlib>

#include "button_utils.h"
#include "config.h"
#include "tusb.h"
#include "usb.h"
#include "utils.h"
#include "pico/time.h"

#ifdef ENABLE_WAKE_HID

namespace {

constexpr uint8_t CONSUMER_INSTANCE = 2; // Shared with button_shortcut.cpp

constexpr uint8_t MOUSE_LEFT = 0x01;
constexpr uint8_t MOUSE_RIGHT = 0x02;

// Touch units per wheel notch at scroll speed 10. The touchpad is 1920 x 1080 units.
constexpr float SCROLL_UNITS_PER_NOTCH = 40.0f;
// At acceleration 10, a finger moving this many units per report doubles the
// gain, up to 3x. Lower settings scale both the slope and the cap down; 0 is off.
constexpr float ACCEL_REFERENCE = 24.0f;
constexpr float ACCEL_MAX_EXTRA = 2.0f;
// A touch shorter and stiller than this, with no physical click, is a tap.
constexpr uint32_t TAP_MAX_MS = 180;
constexpr int32_t TAP_MAX_TRAVEL = 40;
// How long a tap holds its button down, so every host registers the click.
constexpr uint32_t TAP_HOLD_MS = 20;
constexpr uint8_t CLICK_QUEUE_SIZE = 8;
// Keeps a backed-up endpoint from accumulating an unbounded jump.
constexpr float ACCUM_LIMIT = 1024.0f;

struct FingerTrack {
    bool valid = false;
    uint8_t index = 0;
    int16_t x = 0;
    int16_t y = 0;
};

enum TapState : uint8_t {
    TapIdle = 0,
    TapPressPending, // Press not sent yet
    TapHeld,         // Press sent; release once tap_release_at is reached
};

bool active = true; // Runtime toggle (toggle button + touchpad click); starts on.
bool combo_latched = false; // Toggle chord seen; ignore the click until it is released.
bool mouse_enumerated = false;

FingerTrack prev[2];

// Current touch session (first finger down until the last finger up).
bool session = false;
bool session_scroll = false; // Two fingers were seen: no cursor motion until all lift.
bool session_clicked = false;
uint8_t session_max_fingers = 0;
uint32_t session_start_ms = 0;
int32_t session_travel[2]{};

uint8_t click_buttons = 0; // Physical click, latched to left/right at the press edge.
uint8_t click_queue[CLICK_QUEUE_SIZE]{};
uint8_t click_head = 0;
uint8_t click_count = 0;
bool prev_pad = false;

TapState tap_state = TapIdle;
uint8_t tap_buttons = 0;
absolute_time_t tap_release_at = nil_time;

float acc_x = 0, acc_y = 0, acc_wheel = 0, acc_pan = 0;
uint8_t sent_buttons = 0;

bool feature_on() {
    return get_config().touchpad_mouse != TouchpadMouseOff;
}

bool mouse_hid_available() {
    return mouse_enumerated && !usb_keyboard_only &&
           !usb_reconfiguring && tud_mounted() && !tud_suspended();
}

bool input_available() {
    return feature_on() && mouse_hid_available();
}

uint32_t now_ms() {
    return to_ms_since_boot(get_absolute_time());
}

float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void queue_click(uint8_t buttons) {
    click_buttons = buttons;
    // If the queue fills, the latest physical state still follows the queued edges.
    if (click_count == CLICK_QUEUE_SIZE) return;
    click_queue[(click_head + click_count) % CLICK_QUEUE_SIZE] = buttons;
    ++click_count;
}

void reset_motion() {
    for (auto &p : prev) p.valid = false;
    session = session_scroll = session_clicked = false;
    session_max_fingers = 0;
    click_buttons = 0;
    click_head = click_count = 0;
    // Release buttons the host already saw before reporting any new clicks.
    if (sent_buttons) queue_click(0);
    tap_state = TapIdle;
    tap_buttons = 0;
    acc_x = acc_y = acc_wheel = acc_pan = 0;
}

void reset_input() {
    reset_motion();
    combo_latched = false;
}

int8_t take(float &acc) {
    const float v = clampf(acc, -127.0f, 127.0f);
    return static_cast<int8_t>(v); // Truncates toward zero; the remainder stays in acc.
}

void send_report() {
    if (!tud_hid_n_ready(CONSUMER_INSTANCE)) return;

    // Finish a tap pulse before sending physical edges so a same-button click
    // has its own press and release. Queued edges take priority over a new tap.
    const bool tap_held = tap_state == TapHeld;
    const bool tap_releasing = tap_held && time_reached(tap_release_at);
    const bool queued_click = !tap_held && click_count != 0;
    uint8_t buttons = queued_click ? click_queue[click_head] : click_buttons;
    const bool tap_pressing = tap_state == TapPressPending && !queued_click && !buttons && !sent_buttons;
    if (tap_held || tap_pressing) buttons = tap_releasing ? 0 : tap_buttons;
    const int8_t dx = take(acc_x);
    const int8_t dy = take(acc_y);
    const int8_t wheel = take(acc_wheel);
    const int8_t pan = take(acc_pan);
    if (!queued_click && buttons == sent_buttons && !dx && !dy && !wheel && !pan) return;

    const uint8_t report[5] = {
        buttons,
        static_cast<uint8_t>(dx),
        static_cast<uint8_t>(dy),
        static_cast<uint8_t>(wheel),
        static_cast<uint8_t>(pan),
    };
    if (!tud_hid_n_report(CONSUMER_INSTANCE, TOUCHPAD_MOUSE_REPORT_ID, report, sizeof(report))) return;

    sent_buttons = buttons;
    acc_x -= dx;
    acc_y -= dy;
    acc_wheel -= wheel;
    acc_pan -= pan;
    if (queued_click) {
        click_head = (click_head + 1) % CLICK_QUEUE_SIZE;
        --click_count;
    }
    if (tap_pressing) {
        tap_state = TapHeld;
        tap_release_at = make_timeout_time_ms(TAP_HOLD_MS);
    } else if (tap_releasing) {
        tap_state = TapIdle;
    }
}

void handle_toggle(const USBGetStateData &state) {
    const bool pad = state.ButtonPad;
    const uint8_t toggle_btn = get_config().touchpad_mouse_toggle_button;
    if (toggle_btn == Disable) {
        if (!active) {
            active = true;
            reset_motion();
        }
        combo_latched = false;
        return;
    }
    if (!combo_latched && toggle_btn != ButtonPad &&
        button_is_pressed(state, toggle_btn) && pad && !prev_pad) {
        combo_latched = true;
        active = !active;
        reset_motion();
    }
    if (combo_latched && !pad) combo_latched = false;
}

void handle_click(bool pad, uint8_t fingers) {
    if (combo_latched) return;
    if (pad && !prev_pad) {
        queue_click(fingers >= 2 ? MOUSE_RIGHT : MOUSE_LEFT);
        session_clicked = true;
    } else if (!pad && click_buttons) {
        queue_click(0);
    }
}

void handle_motion(const USBGetStateData &state) {
    bool touching[2];
    int16_t x[2], y[2];
    int16_t dx[2]{}, dy[2]{};
    bool moved[2]{};
    uint8_t fingers = 0;

    for (int i = 0; i < 2; ++i) {
        const auto &f = state.Touch.Finger[i];
        touching[i] = !f.NotTouching;
        x[i] = static_cast<int16_t>(f.FingerX);
        y[i] = static_cast<int16_t>(f.FingerY);
        if (!touching[i]) {
            prev[i].valid = false;
            continue;
        }
        ++fingers;
        if (prev[i].valid && prev[i].index == f.Index) {
            dx[i] = static_cast<int16_t>(x[i] - prev[i].x);
            dy[i] = static_cast<int16_t>(y[i] - prev[i].y);
            moved[i] = true;
        }
        prev[i] = {true, static_cast<uint8_t>(f.Index), x[i], y[i]};
    }

    const uint32_t now = now_ms();
    if (fingers && !session) {
        session = true;
        session_scroll = false;
        session_clicked = state.ButtonPad;
        session_max_fingers = 0;
        session_travel[0] = session_travel[1] = 0;
        session_start_ms = now;
    }
    if (fingers > session_max_fingers) session_max_fingers = fingers;

    handle_click(state.ButtonPad, fingers);

    // Tap travel counts per finger, regardless of cursor and scroll output.
    for (int i = 0; i < 2; ++i) {
        if (moved[i] && session_travel[i] <= TAP_MAX_TRAVEL) {
            session_travel[i] += std::abs(dx[i]) + std::abs(dy[i]);
        }
    }

    if (fingers >= 2) {
        session_scroll = true;
        if (moved[0] && moved[1]) {
            const float avg_dx = (dx[0] + dx[1]) * 0.5f;
            const float avg_dy = (dy[0] + dy[1]) * 0.5f;
            // Natural scrolling (default): content follows the fingers.
            const auto &config = get_config();
            float notches = config.touchpad_mouse_scroll_speed / (10.0f * SCROLL_UNITS_PER_NOTCH);
            if (config.touchpad_mouse_scroll_invert) notches = -notches;
            acc_wheel = clampf(acc_wheel + avg_dy * notches, -ACCUM_LIMIT, ACCUM_LIMIT);
            acc_pan = clampf(acc_pan - avg_dx * notches, -ACCUM_LIMIT, ACCUM_LIMIT);
        }
    } else if (fingers == 1 && !session_scroll) {
        const int i = touching[0] ? 0 : 1;
        if (moved[i]) {
            const float fx = dx[i], fy = dy[i];
            const float speed = std::sqrt(fx * fx + fy * fy);
            const float strength = get_config().touchpad_mouse_accel / 10.0f;
            const float accel = clampf(1.0f + strength * speed / ACCEL_REFERENCE, 1.0f,
                                       1.0f + strength * ACCEL_MAX_EXTRA);
            const float gain = get_config().touchpad_mouse_speed / 10.0f * accel;
            acc_x = clampf(acc_x + fx * gain, -ACCUM_LIMIT, ACCUM_LIMIT);
            acc_y = clampf(acc_y + fy * gain, -ACCUM_LIMIT, ACCUM_LIMIT);
        }
    }

    if (!fingers && session) {
        // Last finger lifted: a short, still touch without a click is a tap.
        const bool tap = !get_config().touchpad_mouse_tap_disable &&
                         !session_clicked && !combo_latched &&
                         now - session_start_ms <= TAP_MAX_MS &&
                         session_travel[0] <= TAP_MAX_TRAVEL && session_travel[1] <= TAP_MAX_TRAVEL;
        if (tap && tap_state == TapIdle) {
            tap_buttons = session_max_fingers >= 2 ? MOUSE_RIGHT : MOUSE_LEFT;
            tap_state = TapPressPending;
        }
        session = false;
        session_scroll = false;
        // Drop only sub-pixel / sub-notch leftovers so the next touch starts clean.
        // Whole units still owed to a busy endpoint stay queued for touchpad_mouse_task().
        acc_x = std::trunc(acc_x);
        acc_y = std::trunc(acc_y);
        acc_wheel = std::trunc(acc_wheel);
        acc_pan = std::trunc(acc_pan);
    }
}

} // namespace

void touchpad_mouse_tick(const USBGetStateData &state) {
    if (!input_available()) {
        prev_pad = state.ButtonPad;
        return;
    }
    handle_toggle(state);
    if (active) {
        handle_motion(state);
    } else {
        reset_motion();
    }
    prev_pad = state.ButtonPad;
    send_report();
}

void touchpad_mouse_task() {
    const bool hid_available = mouse_hid_available();
    if (!hid_available || !feature_on()) reset_input();
    // The mounted mouse can still receive its final release after being disabled.
    if (hid_available) send_report();
}

void touchpad_mouse_on_usb_suspend() {
    reset_input();
}

void touchpad_mouse_on_usb_mount() {
    // Latch the collection opened by SET_CONFIGURATION, even if settings change later.
    mouse_enumerated = !usb_keyboard_only && feature_on();
    // The new USB configuration starts with no buttons pressed.
    sent_buttons = 0;
    reset_input();
}

void touchpad_mouse_filter_report(USBGetStateData &report) {
    if (!input_available()) return;
    // The toggle chord is the firmware's, not the game's.
    if (combo_latched) report.ButtonPad = 0;
    if (active && get_config().touchpad_mouse == TouchpadMouseExclusive) {
        report.Touch.Finger[0].NotTouching = 1;
        report.Touch.Finger[1].NotTouching = 1;
        report.ButtonPad = 0;
    }
}

#endif // ENABLE_WAKE_HID
