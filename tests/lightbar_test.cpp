#include <cassert>
#include "lightbar.h"
#include "player_lights.h"

static SetStateData host_color(bool color, bool reset) {
    return {.AllowLedColor = color, .ResetLights = reset, .LedRed = 8, .LedGreen = 9, .LedBlue = 10};
}

static int attempts = 0;
static uint8_t sent_lights = 0;

static bool record_send(const SetStateData &state) {
    const auto bytes = reinterpret_cast<const uint8_t *>(&state);
    assert(bytes[0] == 0 && bytes[1] == 0x10);
    sent_lights = bytes[43];
    return ++attempts > 1;
}

static void test_player_lights() {
    constexpr uint8_t expected[] = {4, 4, 4, 10, 10, 14, 14, 27, 27, 31, 31};
    for (uint8_t level = 0; level <= 10; ++level) {
        assert(battery_player_lights(Discharging, level) == expected[level]);
        assert(battery_player_lights(Charging, level) == expected[level]);
    }
    assert(battery_player_lights(Complete, 0) == 31);
    assert(battery_player_lights(ChargingError, 10) == 0);
    assert(battery_player_lights(Discharging, 15) == 0);

    PlayerLights lights;
    USBGetStateData report{.PowerPercent = 5, .Power = Discharging};
    auto host = host_color(true, false);
    host.AllowPlayerIndicators = 1;
    host.PlayerLight1 = 1;
    lights.filter_host(host, false);
    lights.update(report, false, record_send);
    assert(host.AllowPlayerIndicators && attempts == 0);
    lights.update(report, true, record_send);
    lights.update(report, true, record_send);
    assert(attempts == 2 && sent_lights == 0x2e);
    report.PowerPercent = 6;
    lights.update(report, true, record_send);
    assert(attempts == 2);
    report.SensorTimestamp = 10'200'000;
    lights.update(report, true, record_send);
    assert(attempts == 3);
    report.PowerPercent = 7;
    lights.update(report, true, record_send);
    assert(attempts == 4 && sent_lights == 0x3b);
    host.ResetLights = 1;
    host.PlayerLight5 = 1;
    lights.filter_host(host, true);
    assert(!host.AllowPlayerIndicators && host.AllowLedColor && host.ResetLights);
    lights.update(report, true, record_send);
    assert(attempts == 5 && sent_lights == 0x3b);
    lights.update(report, false, record_send);
    lights.update(report, false, record_send);
    assert(attempts == 6 && sent_lights == 0x11);
    lights = {};
    lights.update(report, true, record_send);
    assert(attempts == 7 && sent_lights == 0x3b);
}

int main() {
    static_assert(sizeof(Config_body) == 41);
    test_player_lights();
    SetStateData state{};
    apply_lightbar_color(state, DEFAULT_LIGHTBAR);
    assert(state.AllowLedColor && state.LedRed == 255 && state.LedGreen == 215 && state.LedBlue == 0);

    LightbarConfig lightbar{17, 76, 255, 0, 0, 1};
    state = host_color(true, true);
    filter_host_lightbar(state, lightbar);
    assert(state.ResetLights && state.AllowLedColor && state.LedRed == 8);

    lightbar.reset_on_exit = 1;
    state = host_color(true, false);
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && state.AllowLedColor && state.LedRed == 8);
    state = host_color(false, true);
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && state.AllowLedColor);
    assert(state.LedRed == 17 && state.LedGreen == 76 && state.LedBlue == 255);

    lightbar.locked = 1;
    state = host_color(true, true);
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && !state.AllowLedColor);
    lightbar.reset_on_exit = 0;
    state = host_color(true, true);
    filter_host_lightbar(state, lightbar);
    assert(state.ResetLights && !state.AllowLedColor);
    apply_lightbar_color(state, lightbar);
    assert(state.AllowLedColor && state.LedRed == 17);
}
