#include <cassert>
#include <cstring>
#include <initializer_list>
#include "usb_descriptors.cpp"

bool usb_keyboard_only, usb_sleep_mode, is_dse;
static Config_body cfg{};
Config_body &get_config() { return cfg; }
uint8_t usb_keyboard_instance() { return usb_keyboard_only ? 0 : 1; }
bool tud_control_xfer(uint8_t, tusb_control_request_t const *, void *, uint16_t) { return false; }

static void check_profile(unsigned flags) {
    const bool dock = flags & 1, keys = flags & 2, mouse = flags & 4, wake = flags & 8;
    const bool consumer = keys || mouse;
    const bool keyboard = consumer || wake;
    const bool aux = consumer || dock;
    cfg.enable_keyboard = keys;
    cfg.enable_wake = wake;
    cfg.touchpad_mouse = mouse;
    cfg.dock_events = dock;
    cfg.controller_mode = (flags >> 4) & 1;
    cfg.polling_rate_mode = flags >> 5;
    const auto *desc = tud_descriptor_configuration_cb(0);
    usb_hid_on_mount();
    const unsigned base = 227 + (ENABLE_SERIAL ? 8 + TUD_CDC_DESC_LEN : 0);
    const unsigned interfaces = ENABLE_SERIAL ? 6 : 4;
    assert((desc[2] | desc[3] << 8) == int(base + 25 * (keyboard + aux)));
    assert(desc[4] == interfaces + keyboard + aux);
    assert(desc[7] == (wake ? 0xe0 : 0xc0));
    const unsigned pad_end = 227 + (ENABLE_SERIAL ? 8 : 0);
    const unsigned interval = cfg.polling_rate_mode == 0 ? 4 : cfg.polling_rate_mode == 1 ? 2 : 1;
    assert(desc[pad_end - 8] == interval && desc[pad_end - 1] == interval);
    assert(tud_hid_descriptor_report_cb(0) == (cfg.controller_mode ? desc_hid_report_dse : desc_hid_report_ds));
    if (keyboard) {
        assert(desc[base + 2] == interfaces && desc[base + 20] == 0x87);
        assert(tud_hid_descriptor_report_cb(1) == desc_hid_report_kbd);
    }
    const unsigned instance = keyboard ? 2 : 1;
    const auto *report = tud_hid_descriptor_report_cb(instance);
    if (!aux) {
        assert(!report);
        return;
    }
    const auto *block = desc + base + 25 * keyboard;
    assert(block[2] == interfaces + keyboard && block[6] == 0 && block[7] == 0);
    assert(block[20] == 0x88 && block[22] == 8 && block[23] == 0);
    assert(block[24] == (mouse ? 1 : 10));
    unsigned length = 0;
    if (dock) {
        const uint8_t vendor[] = {6, 0x31, 0xff, 9, 0x74, 0xa1, 1, 0x85, 0xfc};
        assert(!memcmp(report, vendor, sizeof(vendor)));
        assert(report[17] == 8 && report[19] == 7 && report[20] == 0x81 && report[22] == 0xc0);
        length += 23;
    }
    if (consumer) {
        assert(report[length + 1] == 12 && report[length + 7] == 1);
        length += 25;
    }
    if (mouse) {
        assert(report[length + 3] == 2 && report[length + 7] == 3);
        length += 63;
    }
    assert(block[16] == length && !block[17]);
    cfg.dock_events = !dock;
    assert(tud_hid_descriptor_report_cb(instance) == report); // Live edits wait for remount.
}

int main() {
    for (unsigned flags = 0; flags < 128; ++flags) check_profile(flags);
    dock_events.sample(false, 0);
    dock_events.sample(true, 1);
    dock_events.sample(true, 1'000'001);
    assert(dock_events.has_pending());
    usb_keyboard_only = true;
    for (bool sleep : {false, true}) {
        usb_sleep_mode = sleep;
        const auto *desc = tud_descriptor_configuration_cb(0);
        usb_hid_on_mount();
        assert(!usb_aux_hid.dock && !dock_events.has_pending());
        assert(desc[4] == (sleep ? 2 : 1));
        assert(tud_hid_descriptor_report_cb(0) == desc_hid_report_kbd);
        assert(tud_hid_descriptor_report_cb(1) == (sleep ? desc_hid_report_system_control : nullptr));
    }
}
