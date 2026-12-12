#pragma once

#include "utils.h"

inline uint8_t battery_player_lights(PowerState power, uint8_t level) {
    if (power == Complete) return 0x1f;
    if ((power != Charging && power != Discharging) || level > 10) return 0;

    // Symmetric patterns also work on controllers with mirrored outer LEDs.
    constexpr uint8_t patterns[] = {0x04, 0x0a, 0x0e, 0x1b, 0x1f};
    return patterns[level == 0 ? 0 : (level - 1) / 2];
}

class PlayerLights {
public:
    void filter_host(SetStateData &state, bool enabled) {
        if (state.ResetLights) {
            host_lights = 0;
            refresh = true;
        }
        if (state.AllowPlayerIndicators) {
            host_lights = state.PlayerLight1 | (state.PlayerLight2 << 1) | (state.PlayerLight3 << 2) |
                          (state.PlayerLight4 << 3) | (state.PlayerLight5 << 4) | (state.PlayerLightFade << 5);
            if (enabled) state.AllowPlayerIndicators = 0;
        }
    }

    void update(const USBGetStateData &report, bool enabled, bool (*send)(const SetStateData &)) {
        if (!enabled && !active) return;

        // The controller may ignore the first write during its pairing animation.
        if (!startup_done && report.SensorTimestamp >= 10'200'000) {
            startup_done = true;
            refresh = true;
        }
        const uint8_t lights = enabled ? battery_player_lights(report.Power, report.PowerPercent) | 0x20
                                       : host_lights;
        if (enabled == active && lights == last_lights && !refresh) return;

        SetStateData state{};
        state.AllowPlayerIndicators = 1;
        state.PlayerLight1 = lights & 1;
        state.PlayerLight2 = (lights >> 1) & 1;
        state.PlayerLight3 = (lights >> 2) & 1;
        state.PlayerLight4 = (lights >> 3) & 1;
        state.PlayerLight5 = (lights >> 4) & 1;
        state.PlayerLightFade = (lights >> 5) & 1;
        if (send(state)) {
            last_lights = lights;
            active = enabled;
            refresh = false;
        }
    }

private:
    uint8_t host_lights = 0;
    uint8_t last_lights = 0;
    bool active = false;
    bool refresh = false;
    bool startup_done = false;
};
