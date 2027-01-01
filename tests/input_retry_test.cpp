// Run the real polling loop with a busy HID endpoint and a controllable clock.
#define ENABLE_WAKE_HID
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bt.h"
#include "config.h"
#include "input_timeout.h"

struct Trial {
    uint32_t age_us;
    bool reject_first;
};
constexpr Trial trials[] = {
    {500'000, false}, // USB becomes available exactly at the deadline
    {499'999, false}, // the press is still valid
    {500'001, false},
    {499'999, true},  // failed submission, then audio crosses the deadline
};

static unsigned trial;
static bt_data_callback_t receive;
static uint64_t now = 0xFFFFFF00; // also cross the microsecond counter wrap
static bool ready;
static unsigned pass;
static std::vector<bool> attempts;
static void check_dock();
static bool connected = true;
static unsigned sleeps, disconnects, dock_probes;
static bool dock_ready = true, dock_accept = true;
static std::vector<std::vector<uint8_t>> events;


uint32_t time_us_32() { return now; }
uint64_t time_us_64() { return now; }
uint64_t get_absolute_time() { return now; }
uint32_t to_ms_since_boot(uint64_t t) { return t / 1000; }
void bt_register_data_callback(bt_data_callback_t cb) { receive = cb; }
bool bt_is_connected() { return connected; }
bool is_pico_cmd(uint8_t) { std::abort(); }
uint16_t pico_cmd_get(uint8_t, uint8_t *, uint16_t) { std::abort(); }
std::vector<uint8_t> get_feature_data(uint8_t, uint16_t) { std::abort(); }
std::vector<uint8_t> get_feature_data_live(uint8_t, uint16_t) { std::abort(); }
bool tud_mounted() { return true; }
bool tud_suspended() { return false; }
bool tud_hid_ready() { return ready; }

bool tud_hid_report(uint8_t id, const void *data, uint16_t size) {
    assert(ready && id == 1 && size == sizeof(USBGetStateData));
    attempts.push_back(static_cast<const USBGetStateData *>(data)->ButtonCross);
    if (trial < std::size(trials) && trials[trial].reject_first && attempts.size() == 1) return false;
    ready = false;
    return true;
}

void cyw43_arch_poll() {
    if (pass != 0) return;
    ready = false;
    USBGetStateData press{};
    release_inputs(press);
    press.ButtonCross = 1;
    uint8_t packet[3 + sizeof(press)] = {0xa1, 0x31, 1};
    memcpy(packet + 3, &press, sizeof(press));
    receive(INTERRUPT, packet, sizeof(packet));
    assert(attempts.empty());
}

void tud_task() {
    if (pass == 0) return;
    if (pass == 1) now += trials[trial].age_us;
    ready = true;
}

void audio_loop() {
    if (pass != 1) return;
    // Check the first retry, even if a release would follow it.
    assert(attempts.size() == 1);
    assert(attempts.front() == (trials[trial].age_us < InputTimeout::TIMEOUT_US));
    if (trials[trial].reject_first) ++now;
}

void bt_inquiring_led() {
    // End of a real main-loop pass. Allow one extra poll to catch duplicates.
    if (pass == 1 && trials[trial].reject_first) {
        assert(attempts.size() == 2 && !attempts.back());
    }
    if (++pass < 3) return;
    assert(attempts.size() == (trials[trial].reject_first ? 2u : 1u));
    if (++trial == std::size(trials)) {
        check_dock();
        std::exit(0);
    }
    pass = 0;
    attempts.clear();
}

// The firmware supplies main(). Stub the board and unrelated peripherals.
#define __not_in_flash_func(name) name
#define SYS_CLOCK_KHZ 150000
enum { VREG_VOLTAGE_DEFAULT, TUSB_ROLE_DEVICE, TUSB_SPEED_FULL, BOARD_TUD_RHPORT,
       CYW43_WL_GPIO_LED_PIN, CFG_TUD_HID_EP_BUFSIZE = 64 };
enum hid_report_type_t { HID_REPORT_TYPE_FEATURE, HID_REPORT_TYPE_OUTPUT, HID_REPORT_TYPE_INPUT };
struct tusb_control_request_t { uint16_t wIndex, wValue; };
struct tusb_rhport_init_t { int role, speed; };
uint8_t tu_u16_low(uint16_t v) { return v & 0xff; }
bool usb_keyboard_only, usb_reconfiguring;
Config_body& get_config() {
    static Config_body cfg{.polling_rate_mode = 3};
    return cfg;
}
void config_load() {}
void vreg_set_voltage(int) {}
void board_init() {}
void board_init_after_tusb() {}
void sleep_ms(int) {}
void tusb_init(int, tusb_rhport_init_t *) {}
void tud_connect() {}
void tud_disconnect() {}
int cyw43_arch_init() { return 0; }
void cyw43_arch_gpio_put(int, bool) {}
void tight_loop_contents() {}
bool watchdog_caused_reboot() { return false; }
void watchdog_reboot(int, int, int) { std::abort(); }
void watchdog_enable(int, bool) {}
void watchdog_update() {}
void gpio_on_disconnect() {}
int bt_init() { return 0; }
bool bt_disconnect() { ++disconnects; return true; }
void trigger_host_sleep() { ++sleeps; }
void wake_init() {}
void wake_on_bt_input(const uint8_t *, uint16_t) {}
void wake_task() {}
void button_shortcut_tick(const USBGetStateData &) {}
void button_shortcut_reset() {}
void button_shortcut_task() {}
void touchpad_mouse_tick(const USBGetStateData &) {}
void touchpad_mouse_task() {}
void touchpad_mouse_filter_report(USBGetStateData &) {}
uint8_t usb_keyboard_instance() { return usb_keyboard_only ? 0 : 1; }
bool tud_hid_n_ready(uint8_t instance) {
    ++dock_probes;
    assert(instance == (usb_aux_hid.keyboard ? 2 : 1));
    return dock_ready;
}
bool tud_hid_n_report(uint8_t instance, uint8_t id, const void *data, uint16_t size) {
    assert(instance == (usb_aux_hid.keyboard ? 2 : 1) && id == 0xFC && size == 7);
    if (!dock_accept) return false;
    const auto *bytes = static_cast<const uint8_t *>(data);
    events.emplace_back(bytes, bytes + size);
    return true;
}
void bt_packet_type_task() {}
bool update_state(const SetStateData &) { return true; }
void audio_init() {}
void mic_add_queue(uint8_t *, uint16_t) {}
void set_headset(bool) {}
void button_check() {}
void button_remap_apply(USBGetStateData &, uint32_t) {}
void button_remap_reset() {}

#include "main.cpp"

static void check_dock() {
    auto &cfg = get_config();
    ready = false;
    uint8_t packet[3 + sizeof(USBGetStateData)]{0xa1, 0x31, 1};
    auto sample = [&](bool contact, unsigned delta_us = 0) {
        now += delta_us;
        packet[56] = contact ? 0x40 : 0x18; // USB cable with power and data
        const unsigned before = dock_probes;
        receive(INTERRUPT, packet, sizeof(packet));
        assert(dock_probes == before); // No endpoint access in the BT callback.
        dock_event_task();
    };
    auto hold = [&](bool contact, unsigned ms) {
        sample(contact);
        for (unsigned i = 0; i < ms; ++i) sample(contact, 1000);
    };
    hold(false, 250);
    hold(true, 2300);
    cfg.dock_events = 1; // Editing a setting does not change the active profile.
    hold(false, 250);
    hold(true, 2300);
    assert(dock_probes == 0 && !sleeps && !disconnects);

    usb_aux_hid.dock = true;
    hold(true, 3000); // Already on dock at mount.
    hold(false, 199);
    hold(true, 1100);
    hold(false, 200);
    hold(true, 999);
    hold(false, 300);
    assert(dock_probes == 0);
    now = (now | 0xFFFFFFFFULL) - 600'000;
    input_timeout_task();
    sample(false);
    hold(true, 999); // Cross the 32-bit clock wrap.
    packet[56] = 0;
    receive(INTERRUPT, packet, sizeof(packet) - 1);
    packet[2] = 2;
    receive(INTERRUPT, packet, sizeof(packet)); // Microphone
    packet[2] = 1;
    assert(dock_probes == 0);
    sample(true, 1000);
    assert(events.size() == 1 && events[0] == std::vector<uint8_t>({1, 1, 0, 1, 0, 0, 0}));
    hold(true, 600'000); // Ten minutes at 1 kHz, no more endpoint probes.
    hold(false, 199);
    hold(true, 1300);
    hold(false, 199);
    assert(dock_probes == 1);
    sample(false, 1000);
    assert(events.size() == 2 && events[1] == std::vector<uint8_t>({1, 0, 0, 2, 0, 0, 0}));

    cfg.sleep_on_dock = cfg.disconnect_on_dock = 1;
    usb_aux_hid = {true, true, true, true};
    dock_ready = false;
    hold(true, 1000);
    assert(events.size() == 2 && dock_events.has_pending());
    dock_ready = true;
    dock_accept = false;
    dock_event_task();
    dock_accept = true;
    dock_event_task();
    hold(true, 999);
    assert(events.size() == 3 && events.back()[3] == 3 && !sleeps && !disconnects);
    sample(true, 1000);
    hold(true, 500);
    assert(sleeps == 1 && disconnects == 1);
    connected = false;
    sample(false); // Synthetic disconnect frame
    connected = true;
    hold(true, 1200);
    hold(false, 250);
    assert(events.size() == 3);

    cfg.sleep_on_dock = cfg.disconnect_on_dock = 0;
    hold(true, 800);
    sample(true, InputTimeout::TIMEOUT_US); // Gap just before a new sample.
    hold(true, 1200);
    hold(false, 250);
    assert(events.size() == 3);
    dock_ready = false;
    hold(true, 1000);
    hold(false, 200); // Only the latest edge survives.
    dock_ready = true;
    dock_event_task();
    assert(events.size() == 4 && events.back()[1] == 0 && events.back()[3] == 5);
    dock_ready = false;
    hold(true, 1500);
    assert(!dock_events.has_pending()); // Stale even with fresh input.
    hold(false, 200);
    now += InputTimeout::TIMEOUT_US;
    input_timeout_task();
    dock_ready = true;
    dock_event_task();
    assert(events.size() == 4 && !dock_events.has_pending());
    hold(false, 250);
    dock_ready = false;
    hold(true, 1000);
    usb_reconfiguring = true;
    dock_event_task();
    assert(!dock_events.has_pending());
    usb_reconfiguring = false;
    dock_ready = true;
    hold(true, 1500);
    assert(events.size() == 4);

    // A returning controller can arrive long before USB is ready for the
    // full profile. Wait for live input, not a mic packet or a short frame.
    events.clear();
    dock_events.link_opened(true, true);
    usb_keyboard_only = true;
    dock_events.mounted(true, false);
    hold(false, 3000);
    usb_keyboard_only = false;
    usb_reconfiguring = true;
    hold(false, 700);
    usb_reconfiguring = false;
    dock_events.mounted(false, true);
    receive(INTERRUPT, packet, sizeof(packet) - 1);
    packet[2] = 2;
    receive(INTERRUPT, packet, sizeof(packet));
    packet[2] = 1;
    assert(!dock_events.has_pending());
    const auto snapshot = [] {
        std::vector<uint8_t> value(7, 0xff);
        assert(tud_hid_get_report_cb(2, 0xfc, HID_REPORT_TYPE_INPUT, value.data(), 6) == 0);
        assert(tud_hid_get_report_cb(2, 0xfc, HID_REPORT_TYPE_FEATURE, value.data(), 7) == 0);
        assert(tud_hid_get_report_cb(2, 0xfc, HID_REPORT_TYPE_INPUT, value.data(), 7) == 7);
        return value;
    };
    hold(false, 349);
    assert(events.empty() && dock_events.has_pending());
    dock_ready = false;
    hold(false, 70);
    dock_ready = true;
    dock_accept = false;
    sample(false);
    assert(snapshot() == std::vector<uint8_t>(7) && events.empty());
    dock_accept = true;
    dock_event_task();
    assert(events.size() == 1 && events[0] == std::vector<uint8_t>({1, 2, 0, 1, 0, 0, 0}));
    assert(snapshot() == events[0] && snapshot() == events[0]);
    hold(false, 4999);
    assert(snapshot() == events[0]);
    sample(false, 1000);
    assert(snapshot() == std::vector<uint8_t>(7));
    hold(true, 1000);
    hold(false, 200);
    assert(events.size() == 3 && events[1][1] == 1 && events[1][3] == 2 &&
           events[2][1] == 0 && events[2][3] == 3);
    dock_events.mounted(false, true); // USB-only reconnect
    hold(false, 600);
    sample(false, InputTimeout::TIMEOUT_US);
    hold(false, 600); // input recovers without losing Bluetooth
    dock_events.link_opened(false, true); // PS + Share
    dock_events.mounted(false, true);
    hold(false, 600);
    assert(events.size() == 3);
    dock_events.link_opened(true, true);
    dock_events.link_closed(); // gone before the full mount
    dock_events.mounted(false, true);
    hold(false, 600);
    dock_events.link_opened(true, true);
    dock_events.mounted(false, true);
    hold(false, 200);
    dock_events.link_closed(); // gone during reader grace
    hold(false, 600);
    assert(events.size() == 3);
    dock_events.link_opened(true, true);
    dock_events.mounted(false, true);
    dock_ready = false;
    hold(false, 900);
    dock_ready = true;
    hold(false, 500);
    assert(events.size() == 3 && snapshot() == std::vector<uint8_t>(7));
    dock_events.link_opened(true, true);
    dock_events.mounted(false, true);
    hold(true, 1200); // return while docked, no invented placement or removal
    hold(false, 250);
    assert(events.size() == 4 && events.back()[1] == 2);
    assert(snapshot() == events.back());
    dock_events.mounted(false, true);
    assert(snapshot() == std::vector<uint8_t>(7));
    dock_events.link_opened(true, true);
    dock_events.mounted(false, false);
    hold(false, 600);
    assert(events.size() == 4);
}
