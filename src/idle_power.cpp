#include "idle_power.h"

#include "audio.h"
#include "bt.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "wake.h"

extern bool bt_inquiring;

namespace {
constexpr uint64_t IDLE_ENTER_US = 5'000'000;  // nothing to do for this long
constexpr uint32_t IDLE_WAIT_MS  = 10;         // USB and button polling while idle

bool low_power = false;
uint64_t busy_at_us = 0;

void set_low_power(bool on) {
    low_power = on;
    audio_core1_idle = on;
    // Leave the regulator in the forced PWM mode main() selects: its light-load mode
    // saves a little more, but then the board's own inductor whines.
}
}  // namespace

void idle_power_task(void) {
    const uint64_t now = time_us_64();
    if (bt_is_connected() || bt_inquiring || usb_host_alive()) {
        busy_at_us = now;
        if (low_power) set_low_power(false);
        return;
    }
    if (now - busy_at_us < IDLE_ENTER_US) return;
    if (!low_power) set_low_power(true);
    // Sleeps until the radio has something for us, so connecting is not delayed.
    cyw43_arch_wait_for_work_until(make_timeout_time_ms(IDLE_WAIT_MS));
}
