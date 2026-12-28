//
// Low-battery LED indicator. See battery_led.h.
//

#include "battery_led.h"

#include <cstdint>

#include "config.h"
#include "utils.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"

extern USBGetStateData interrupt_in_data;

namespace {

constexpr uint64_t REPORT_STALE_US = 2'000'000;  // assume disconnected if no report for 2 s
constexpr uint64_t BLINK_PERIOD_US =   500'000;  // 1 Hz, 50% duty
constexpr uint8_t  THRESHOLD_LEVEL = 1;          // PowerPercent <= 1 (i.e. <= 10%)

uint64_t last_report_us = 0;
uint64_t last_toggle_us = 0;
bool     blinking       = false;
bool     led_state      = false;

// In the polling build the LED and the input path share core 0. The
// onboard LED is a CYW43 GPIO, so even a blink waits for a radio reply.
bool updating_led = false;

void write_led(bool on) {
    updating_led = true;
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
    updating_led = false;
}

}  // namespace

// pico-sdk 2.3.1 cyw43_configport.h waits 1 ms between checks. Poll
// sooner only inside a blink. The driver still owns the overall timeout.
extern "C" void __real_cyw43_await_background_or_timeout_us(uint32_t timeout_us);
extern "C" void __wrap_cyw43_await_background_or_timeout_us(uint32_t timeout_us) {
    __real_cyw43_await_background_or_timeout_us(updating_led && timeout_us == 1000 ? 25 : timeout_us);
}

void battery_led_init(void) {
    last_report_us = 0;
    last_toggle_us = 0;
    blinking = false;
    led_state = false;
}

void battery_led_note_report(void) {
    last_report_us = time_us_64();
}

void battery_led_on_disconnect(void) {
    // Stop any in-progress blink and force the LED off immediately. Zero
    // last_report_us so the tick's stale-check early-returns until a fresh
    // 0x31 report arrives on the next connection — prevents the cached
    // low-battery byte from re-arming a blink during reconnect retries.
    blinking = false;
    led_state = false;
    last_report_us = 0;
    last_toggle_us = 0;
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
}

void battery_led_tick(void) {
    const uint64_t now = time_us_64();
    if (last_report_us == 0 || (now - last_report_us) >= REPORT_STALE_US) {
        // No fresh data — bt.cpp owns the LED while disconnected. If we
        // were mid-blink when the report went stale, force the LED off
        // so it doesn't freeze in whichever half-cycle it was in.
        if (blinking) {
            blinking = false;
            led_state = false;
            write_led(false);
        }
        return;
    }

    const uint8_t pct = interrupt_in_data.PowerPercent;
    const bool low    = (interrupt_in_data.Power == Discharging) &&
                        (pct <= THRESHOLD_LEVEL);

    if (low) {
        // Critical warning: override disable_pico_led so the user always sees it.
        if (!blinking) {
            blinking = true;
            led_state = true;
            last_toggle_us = now;
            write_led(true);
            return;
        }
        if ((now - last_toggle_us) >= BLINK_PERIOD_US) {
            led_state = !led_state;
            last_toggle_us = now;
            write_led(led_state);
        }
    } else if (blinking) {
        blinking = false;
        // Battery recovered or now charging — restore steady-state LED per the user
        // preference flag (LED off when disabled, otherwise the bt.cpp connected = on state).
        write_led(!get_config().disable_pico_led);
    }
}
