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

void button_remap_apply(USBGetStateData &state_data) {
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
}
