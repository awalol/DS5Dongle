//
// Created by awalol on 2026/8/14.
//

#include <cstdint>

#include "button_remap.h"
#include "button_utils.h"
#include "config.h"
#include "utils.h"

static Direction get_dpad_direction(int index) {
    switch (index) {
        case DPadNorth: return North;
        case DPadNorthEast: return NorthEast;
        case DPadEast: return East;
        case DPadSouthEast: return SouthEast;
        case DPadSouth: return South;
        case DPadSouthWest: return SouthWest;
        case DPadWest: return West;
        case DPadNorthWest: return NorthWest;
        default: return None;
    }
}

static void set_button_state(USBGetStateData &state_data, uint8_t index, bool pressed) {
    switch (index) {
        case DPadNorth:
        case DPadNorthEast:
        case DPadEast:
        case DPadSouthEast:
        case DPadSouth:
        case DPadSouthWest:
        case DPadWest:
        case DPadNorthWest:
            if (pressed) {
                state_data.DPad = get_dpad_direction(index);
            } else if (state_data.DPad == get_dpad_direction(index)) {
                state_data.DPad = None;
            }
            break;
        case ButtonSquare: state_data.ButtonSquare = pressed; break;
        case ButtonCross: state_data.ButtonCross = pressed; break;
        case ButtonCircle: state_data.ButtonCircle = pressed; break;
        case ButtonTriangle: state_data.ButtonTriangle = pressed; break;
        case ButtonL1: state_data.ButtonL1 = pressed; break;
        case ButtonR1: state_data.ButtonR1 = pressed; break;
        case ButtonL2: state_data.ButtonL2 = pressed; break;
        case ButtonR2: state_data.ButtonR2 = pressed; break;
        case ButtonCreate: state_data.ButtonCreate = pressed; break;
        case ButtonOptions: state_data.ButtonOptions = pressed; break;
        case ButtonL3: state_data.ButtonL3 = pressed; break;
        case ButtonR3: state_data.ButtonR3 = pressed; break;
        case ButtonHome: state_data.ButtonHome = pressed; break;
        case ButtonPad: state_data.ButtonPad = pressed; break;
        case ButtonMute: state_data.ButtonMute = pressed; break;
        case ButtonLeftFunction: state_data.ButtonLeftFunction = pressed; break;
        case ButtonRightFunction: state_data.ButtonRightFunction = pressed; break;
        case ButtonLeftPaddle: state_data.ButtonLeftPaddle = pressed; break;
        case ButtonRightPaddle: state_data.ButtonRightPaddle = pressed; break;
        default: break;
    }
}

static uint8_t stick_latched = 0;
static uint8_t stick_pulse_active = 0;
static uint32_t stick_pulse_start_ms[STICK_REMAP_COUNT]{};
static bool passthrough = false;

// Only a validated map can bypass per-report remapping. Check once at load
// and on settings changes, including partial updates from older clients.
void button_remap_configured() {
    const auto &button = get_button();
    passthrough = false;
    for (uint8_t source = 0; source < Disable; ++source) {
        if (button.button_remap[source] != source) return;
    }
    for (auto target : button.touchpad_remap) if (target != Disable) return;
    for (auto target : button.stick_remap) if (target != Disable) return;
    button_remap_reset(); // Disabled stick targets clear any previous latches.
    passthrough = true;
}

void button_remap_reset() {
    stick_latched = 0;
    stick_pulse_active = 0;
    for (auto &t : stick_pulse_start_ms) {
        t = 0;
    }
}

void button_remap_apply(USBGetStateData &state_data, uint32_t now_ms) {
    if (passthrough) return;
    const auto &button = get_button();
    const auto &remap_table = button.button_remap;
    const USBGetStateData state_copy = state_data;
    bool mapped_click = false;
    uint8_t touch_targets[2] = {Disable, Disable};
    for (uint8_t slot = 0; slot < 2; ++slot) {
        const auto &finger = state_copy.Touch.Finger[slot];
        if (finger.NotTouching) continue;
        const uint8_t zone = (finger.FingerX >= 960 ? 2 : 0) + (finger.FingerY >= 540 ? 1 : 0);
        const uint8_t click = button.touchpad_remap[TOUCHPAD_ZONE_COUNT + zone];
        if (state_copy.ButtonPad && click != Disable) {
            touch_targets[slot] = click;
            mapped_click = true;
            state_data.ButtonPad = 0;
        } else {
            touch_targets[slot] = button.touchpad_remap[zone];
        }
    }

    // Clear every configured physical source first. Targets are populated from
    // state_copy below, so mappings do not depend on enum order.
    for (uint8_t source = 0; source < Disable; ++source) {
        if (remap_table[source] != source) {
            set_button_state(state_data, source, false);
        }
    }

    for (uint8_t source = 0; source < Disable; ++source) {
        const auto target = remap_table[source];
        if (target == source || target == Disable || (source == ButtonPad && mapped_click)) {
            continue;
        }
        if (button_is_pressed(state_copy, source)) {
            set_button_state(state_data, target, true);
        }
    }
    for (const auto target : touch_targets) {
        if (target != Disable) set_button_state(state_data, target, true);
    }

    // Analog stick directions: Up, Down, Left, Right for Left (0..3) and Right (4..7).
    const uint8_t stick_axes[2][2] = {
        {state_copy.LeftStickX, state_copy.LeftStickY},
        {state_copy.RightStickX, state_copy.RightStickY},
    };
    for (uint8_t stick = 0; stick < 2; ++stick) {
        const int x = static_cast<int>(stick_axes[stick][0]) - 128;
        const int y = static_cast<int>(stick_axes[stick][1]) - 128;
        const int deflection[4] = {-y, y, -x, x};
        for (uint8_t dir = 0; dir < 4; ++dir) {
            const uint8_t slot = static_cast<uint8_t>(stick * 4 + dir);
            const uint8_t bit = static_cast<uint8_t>(1u << slot);
            const uint8_t target = button.stick_remap[slot];
            const uint8_t threshold_pct = button.stick_threshold[slot];
            if (target >= Disable ||
                threshold_pct < STICK_REMAP_THRESHOLD_MIN ||
                threshold_pct > STICK_REMAP_THRESHOLD_MAX) {
                stick_latched &= static_cast<uint8_t>(~bit);
                stick_pulse_active &= static_cast<uint8_t>(~bit);
                continue;
            }
            const int press = (static_cast<int>(threshold_pct) * 127 + 50) / 100;
            const int hysteresis = press / 2 < 12 ? press / 2 : 12;
            const int release = press - hysteresis;
            const bool was_latched = (stick_latched & bit) != 0;
            const bool is_latched = deflection[dir] >= (was_latched ? release : press);
            if (is_latched) {
                stick_latched |= bit;
            } else {
                stick_latched &= static_cast<uint8_t>(~bit);
            }
            if ((button.stick_hold_mask & bit) != 0) {
                stick_pulse_active &= static_cast<uint8_t>(~bit);
                if (is_latched) {
                    set_button_state(state_data, target, true);
                }
            } else {
                if (is_latched && !was_latched) {
                    stick_pulse_active |= bit;
                    stick_pulse_start_ms[slot] = now_ms;
                }
                if ((stick_pulse_active & bit) != 0) {
                    if (static_cast<uint32_t>(now_ms - stick_pulse_start_ms[slot]) < STICK_REMAP_PULSE_MS) {
                        set_button_state(state_data, target, true);
                    } else {
                        stick_pulse_active &= static_cast<uint8_t>(~bit);
                    }
                }
            }
        }
    }
}
