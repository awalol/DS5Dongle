#include <cassert>
#include "lightbar.h"

int main() {
    static_assert(sizeof(Config_body) == 37);
    SetStateData state{};
    apply_lightbar_color(state, DEFAULT_LIGHTBAR);
    assert(state.AllowLedColor && state.LedRed == 255 && state.LedGreen == 215 && state.LedBlue == 0);

    LightbarConfig lightbar{17, 76, 255, 0, 0, 1};
    state = {1, 1, 8, 9, 10};
    filter_host_lightbar(state, lightbar);
    assert(state.ResetLights && state.AllowLedColor && state.LedRed == 8);

    lightbar.reset_on_exit = 1;
    state = {1, 0, 8, 9, 10};
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && state.AllowLedColor && state.LedRed == 8);
    state = {0, 1, 8, 9, 10};
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && state.AllowLedColor);
    assert(state.LedRed == 17 && state.LedGreen == 76 && state.LedBlue == 255);

    lightbar.locked = 1;
    state = {1, 1, 8, 9, 10};
    filter_host_lightbar(state, lightbar);
    assert(!state.ResetLights && !state.AllowLedColor);
    lightbar.reset_on_exit = 0;
    state = {1, 1, 8, 9, 10};
    filter_host_lightbar(state, lightbar);
    assert(state.ResetLights && !state.AllowLedColor);
    apply_lightbar_color(state, lightbar);
    assert(state.AllowLedColor && state.LedRed == 17);
}
