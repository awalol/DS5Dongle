//
// Created by awalol on 2026/5/4.
//

#include "cmd.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "bt.h"
#include "button_shortcut.h"
#include "config.h"
#include "device/usbd.h"
#if ENABLE_REBOOT_BOOTSEL
#include "pico/bootrom.h"
#endif
#include "pico/time.h"
#include "audio.h"
#include "usb.h"

extern bool spk_active;

bool is_pico_cmd(uint8_t report_id) {
    if (report_id == 0xf6 ||
        report_id == 0xf7 ||
        report_id == 0xf8 ||
        report_id == 0xf9 ||
        report_id == 0xfa ||
        report_id == 0xfb
    ) {
        return true;
    }
    return false;
}

uint16_t pico_cmd_get(uint8_t report_id, uint8_t *buffer, uint16_t reqlen) {
    if (report_id == 0xf7) {
        printf("[HID] Receive 0xf7 getting config\n");
        if (sizeof(Config_body) > reqlen) {
            printf("[Config] Warning: Config_body overflow\n");
        }
        const auto len = std::min(sizeof(Config_body),static_cast<size_t>(reqlen));
        memcpy(buffer,&get_config(),len);
        return len;
    }
    if (report_id == 0xf8) {
        printf("[HID] Receive 0xf8 getting firmware version\n");
        const auto len = std::min(strlen(PICO_PROGRAM_VERSION_STRING), static_cast<size_t>(reqlen));
        memcpy(buffer, PICO_PROGRAM_VERSION_STRING, len);
        return len;
    }
    if (report_id == 0xf9) {
        // [-128,0]
        int8_t rssi = 0;
        bt_get_signal_strength(&rssi);
        if (reqlen == 0) {
            return 0;
        }
        buffer[0] = rssi;
        // byte 1: real audio gating state, for the config UI to display.
        //   bit7 = valid marker (firmware without this byte leaves it 0)
        //   bit0 = controller mic actually streaming (host opened it AND mic_select != disable)
        //   bit1 = controller speaker actually driven (host opened it AND speaker_select != disable)
        if (reqlen >= 2) {
            uint8_t flags = 0x80;
            if (audio_mic_active() && get_config().mic_select != 3) flags |= 0x01;
            if (spk_active && get_config().speaker_select != 3) flags |= 0x02;
            buffer[1] = flags;
            if (reqlen >= 5) {
                // Leave the audio extension bytes zero. Capability bit 1
                // advertises OnReconnect on the Dock Events collection.
                buffer[2] = buffer[3] = 0;
                buffer[4] = 0x02;
                return 5;
            }
            return 2;
        }
#if ENABLE_VERBOSE
        printf("[HID] 0xf9 RSSI=%d raw=0x%02X\n", rssi, buffer[0]);
#endif
        return 1;
    }
    if (report_id == 0xfa) {
        printf("[HID] Receive 0xfa getting button remaps\n");
        uint8_t report[REMAP_REPORT_SIZE];
        const auto &button = get_button();
        memcpy(report, button.button_remap, BUTTON_REMAP_COUNT);
        memcpy(report + BUTTON_REMAP_COUNT, button.touchpad_remap, TOUCHPAD_REMAP_COUNT);
        report[TOUCHPAD_REMAP_REPORT_SIZE - 1] = TOUCHPAD_REMAP_MARKER;
        const size_t stick_offset = TOUCHPAD_REMAP_REPORT_SIZE;
        memcpy(report + stick_offset, button.stick_remap, STICK_REMAP_COUNT);
        memcpy(report + stick_offset + STICK_REMAP_COUNT, button.stick_threshold, STICK_REMAP_COUNT);
        report[stick_offset + 2 * STICK_REMAP_COUNT] = button.stick_hold_mask;
        report[REMAP_REPORT_SIZE - 1] = STICK_REMAP_MARKER;
        const auto len = std::min(sizeof(report), static_cast<size_t>(reqlen));
        memcpy(buffer, report, len);
        return len;
    }
    if (report_id == 0xfb) {
        printf("[HID] Receive 0xfb getting shortcut slots\n");
        const auto len = std::min(sizeof(Button::shortcuts), static_cast<size_t>(reqlen));
        memcpy(buffer, get_button().shortcuts, len);
        return len;
    }
    return 0;
}

void pico_cmd_set(uint8_t report_id, uint8_t const *buffer, uint16_t bufsize) {
    if (bufsize == 0) {
        return;
    }

#if ENABLE_REBOOT_BOOTSEL
    if (report_id == 0xf6 && buffer[0] == PICO_CMD_REBOOT_BOOTSEL) {
        printf("[CMD] Reboot to BOOTSEL\n");
        reset_usb_boot(0, 0); // noreturn
    }
#endif

    if (report_id == 0xfa) {
        printf("[HID] Receive 0xfa setting button remaps\n");
        set_button_remap(buffer, bufsize);
        return;
    }

    if (report_id == 0xfb) {
        printf("[HID] Receive 0xfb setting shortcut slots\n");
        set_shortcut(buffer, bufsize);
        return;
    }

    // 0x01 update config in variable
    // 0x02 write config to flash
    // 0x03 reconnect tinyusb device;
    if (buffer[0] == 0x01) {
#if ENABLE_VERBOSE
        printf("[CMD] Enter config set func\n");
#endif
        set_config(buffer + 1, bufsize - 1);
    }
    if (buffer[0] == PICO_CMD_SAVE_TO_FLASH) {
        printf("[CMD] Enter config save func\n");
        config_save();
    }
    if (buffer[0] == PICO_CMD_RECONNECT_USB) {
        printf("[CMD] Enter tud reconnect func\n");
        usb_reconnect(usb_keyboard_only);
    }
    if (buffer[0] == PICO_CMD_SHORTCUT_LEARNING) {
        // The config UI starts listening for a controller trigger; pause the
        // shortcut state machine so the captured press does not also fire.
        // Only starting is supported: a window always ends on its deadline.
        if (bufsize >= 2 && buffer[1]) {
            printf("[CMD] Shortcut learning window\n");
            button_shortcut_start_learning();
        }
    }
}
