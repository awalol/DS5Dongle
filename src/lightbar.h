#pragma once

#include "config.h"
#include "utils.h"

inline void apply_lightbar_color(SetStateData &state, const LightbarConfig &lightbar) {
    state.AllowLedColor = 1;
    state.LedRed = lightbar.red;
    state.LedGreen = lightbar.green;
    state.LedBlue = lightbar.blue;
}

inline void filter_host_lightbar(SetStateData &state, const LightbarConfig &lightbar) {
    if (state.ResetLights && lightbar.reset_on_exit) {
        state.ResetLights = 0;
        apply_lightbar_color(state, lightbar);
    }
    if (lightbar.locked) {
        state.AllowLedColor = 0;
    }
}
