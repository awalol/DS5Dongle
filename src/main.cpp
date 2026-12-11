//
// Created by awalol on 2026/3/4.
//

#include "port/port.h"
#include "tusb.h"
#include <cstdio>
#include "bt.h"
#include "button_functions.h"
#include "utils.h"
#include "resample.h"
#include "audio.h"
#include "btstack_util.h"
#include "button_remap.h"
#if ENABLE_DEBUG
#include "debug.h"
#endif
#include "wake.h"
#include "usb.h"
#include "button_shortcut.h"
#include "touchpad_mouse.h"
#if ENABLE_SERIAL
#include "pico/stdio_usb.h"
#endif
#include "config.h"
#include "cmd.h"
#include "status_gpio.h"
#if ENABLE_BATT_LED
#include "battery_led.h"
#endif

uint8_t reportSeqCounter = 0;
uint8_t packetCounter = 0;
bool spk_active = false;

USBGetStateData interrupt_in_data{};

bool report_dirty = false;

void PORT_FAST_FUNC(interrupt_loop)() {
    if (usb_keyboard_only || usb_reconfiguring || !tud_hid_ready()) return;

    // TODO: Refactor for better code reuse
    if (get_config().polling_rate_mode != 3) {
        USBGetStateData report = interrupt_in_data;
        touchpad_mouse_filter_report(report);
        button_remap_apply(report);
        if (!tud_hid_report(0x01, &report, sizeof(report))) {
            printf("[USBHID] tud_hid_report error\n");
        }
        return;
    }

    bool should_send = false;
    USBGetStateData report{};

    if (report_dirty) {
        report = interrupt_in_data;
        report_dirty = false;
        should_send = true;
    }

    // Only send to TinyUSB if we actually grabbed fresh data
    if (should_send) {
        touchpad_mouse_filter_report(report);
        button_remap_apply(report);
        if (!tud_hid_report(0x01, &report, sizeof(report))) {
            printf("[USBHID] tud_hid_report error\n");

            // If the report failed to queue, restore the dirty flag 
            // so we try again on the next loop iteration.
            report_dirty = true;
        }
    }
}

void PORT_FAST_FUNC(on_bt_data)(CHANNEL_TYPE channel, uint8_t *data, uint16_t len) {
    // printf("[Main] BT data callback: channel=%u len=%u\n", channel, len);
    if (channel == INTERRUPT && len > 2 && data[1] == 0x31) {
        // Mic audio: controller signals mic payload via bit1 of data[2];
        // the opus-encoded mic frame starts at data+4.
        if ((data[2] >> 1) & 1) {
            if (len >= 4) {
                mic_add_queue(data + 4, len - 4);
            }
            return;
        }
        // Everything below reads up to data + 3 + sizeof(interrupt_in_data);
        // a shorter frame would read stale bytes past its end (e.g. a false
        // dock bit in data[56]).
        if (len < 3 + sizeof(interrupt_in_data)) {
            return;
        }
        if ((data[56] & 1) != interrupt_in_data.PluggedHeadphones) {
            set_headset(data[56] & 1);
        }
        // Keep MuteLight in sync with the controller's current mute state,
        // primarily for handling USB Audio mute commands.
        if (((data[56] >> 2) & 1) != interrupt_in_data.MicMuted) {
            const SetStateData state{
                .AllowMuteLight = 1,
                .MuteLightMode = ((data[56] >> 2) & 1) ? MuteLight::On : MuteLight::Off,
            };
            update_state(state);
        }
        /*if (((data[12] >> 2) & 1) != ((interrupt_in_data[9] >> 2) & 1)) {
            // 如果开启了扬声器静音，这时候再按下麦克风静音，会导致扬声器静音接触。实测有线连接 DS5 也会有这个 bug
            // 有 bug，会导致游戏设置与固件设置冲突。但是实测有线连接在游戏外也不支持开关静音，先不做了。
            const SetStateData state{
                .AllowAudioMute = 1,
                .MicMute = !((interrupt_in_data[56] >> 2) & 1),
            };
            update_state(state);
        }*/

        // Dock: USB power without USB data (a host cable sets both); require
        // sustained dock contact for 2 seconds before triggering sleep / disconnect.
        // This prevents accidental triggers if the controller is momentarily placed
        // or adjusted in the cradle.
        static bool dock_latched = false;
        static uint64_t dock_start_us = 0;
        const bool docked = (data[56] >> 6) & 1;
        const uint64_t now_us = port::now_us();
        if (!docked) {
            dock_latched = false;
            dock_start_us = 0;
        } else if (get_config().sleep_on_dock || get_config().disconnect_on_dock) {
            if (dock_start_us == 0) {
                dock_start_us = now_us;
            } else if (!dock_latched && (now_us - dock_start_us >= 2000000)) { // 2s continuous dock delay
                dock_latched = true;
                printf("[BT] Dock confirmed (status1=0x%02X)\n", data[56]);
                if (get_config().sleep_on_dock) {
                    printf("[Dock] Triggering host sleep\n");
                    trigger_host_sleep();
                }
                if (get_config().disconnect_on_dock) {
                    printf("[Dock] Disconnecting BT\n");
                    bt_disconnect();
                }
            }
        }

        // Wake-on-PS must observe every BT input report regardless of polling
        // mode: the wake feature has its own state to maintain (button-byte
        // diff for edge detection) and short-circuiting it on non-2 polling
        // modes silently breaks wake while the host is suspended.
        wake_on_bt_input(data + 3, len - 3);
        memcpy(&interrupt_in_data, data + 3, sizeof(interrupt_in_data));
        if (!usb_keyboard_only && !usb_reconfiguring) {
            button_shortcut_tick(interrupt_in_data);
            touchpad_mouse_tick(interrupt_in_data);
        }

        if (get_config().polling_rate_mode != 3) {
#if ENABLE_BATT_LED
            battery_led_note_report();
#endif
            return;
        }

        report_dirty = true;
#if ENABLE_BATT_LED
        battery_led_note_report();
#endif
    }
}

// Invoked when received GET_REPORT control request
// Application must fill buffer report's content and return its length.
// Return zero will cause the stack to STALL request
uint16_t tud_hid_get_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer,
                               uint16_t reqlen) {
#ifdef ENABLE_WAKE_HID
    if (itf == usb_keyboard_instance()) {
        if (reqlen >= 8) {
            memset(buffer, 0, 8);
            return 8;
        }
        return 0;
    }
    if (usb_keyboard_only) return 0;
#endif
    (void) itf;
    (void) report_id;
    (void) report_type;
    (void) buffer;
    (void) reqlen;

    if (is_pico_cmd(report_id)) {
        return pico_cmd_get(report_id, buffer, reqlen);
    }

    // Reports that must mirror the controller's live state: the DSE profile
    // slots (0x70-0x7B) and the test-command result (0x81). Hold the USB
    // control transfer while the BT GET is in flight; get_feature_data_live()
    // pumps the BT stack (not tud_task()) until the 0xA3 reply arrives or the
    // timeout expires, then falls back to the last cached body.
    if (report_id == 0x81 || (report_id >= 0x70 && report_id <= 0x7B)) {
        std::vector<uint8_t> live = get_feature_data_live(report_id, 250);
        if (live.empty()) return 0;
        const uint16_t n = live.size() < reqlen ? (uint16_t) live.size() : reqlen;
        memcpy(buffer, live.data(), n);
        return n;
    }

    std::vector<uint8_t> feature_data = get_feature_data(report_id, reqlen);
    if (feature_data.empty()) return 0;
    const uint16_t n = feature_data.size() < reqlen ? (uint16_t) feature_data.size() : reqlen;
    memcpy(buffer, feature_data.data(), n);
    return n;
}

bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void) rhport;
    uint8_t const itf = tu_u16_low(p_request->wIndex); // wInterface
    uint8_t const alt = tu_u16_low(p_request->wValue); // bAlternateSetting

    if (itf == 1) {
        printf("[AUDIO] Set interface Speaker to alternate setting %d\n", alt);
        spk_active = alt;
    }
    if (itf == 2) { // ITF_NUM_AUDIO_STREAMING_IN (microphone)
        printf("[AUDIO] Set interface Microphone to alternate setting %d\n", alt);
        set_mic_active(alt);
    }

    return true;
}

// Output report 0x02 (SetStateData, without the report id) from the host,
// sent to the controller as BT output report 0x31.
static void forward_output_report(uint8_t const *data, uint16_t len) {
    // An output report with no body has nothing to forward.
    if (len == 0) {
        return;
    }
    uint8_t outputData[78]{};
    outputData[0] = 0x31;
    outputData[1] = reportSeqCounter << 4;
    reportSeqCounter = (reportSeqCounter + 1) & 0x0F;
    outputData[2] = 0x10;
    SetStateData state{};
    // A short report fills only what it carries; the rest stays zero
    // instead of being read from past the end of the transfer.
    const uint16_t n = len < sizeof(SetStateData) ? len : (uint16_t) sizeof(SetStateData);
    memcpy(&state, data, n);

    const auto &config = get_config();
    if (config.trigger_reduce > 0) {
        state.AllowMotorPowerLevel = 1;
        state.TriggerMotorPowerReduction = config.trigger_reduce;
    }
    if (config.speaker_gain > 0) {
        state.AllowAudioControl2 = 1;
        state.SpeakerCompPreGain = config.speaker_gain;
    }
    if (config.mic_select != 0) {
        state.AllowAudioControl = 1;
        state.MicSelect = config.mic_select;
        state.NoiseCancelEnable = 1;
    }
    // Linux hid-playstation sends AudioControl 0 / 0x30 on every headset
    // plug/unplug; with NoiseCancelEnable cleared the speaker is attenuated
    // (#263), so keep it set here too.
    if (state.AllowAudioControl) {
        state.NoiseCancelEnable = 1;
    }
    if (config.lock_volume == 1) {
        state.AllowHeadphoneVolume = 0;
        state.AllowMicVolume = 0;
        state.AllowSpeakerVolume = 0;
        state.AllowAudioMute = 0;
        state.AllowMuteLight = 0;
    }

    memcpy(outputData + 3, &state, sizeof(SetStateData));
    if (state.AllowLedColor) {
        bt_note_host_led(state.LedRed, state.LedGreen, state.LedBlue);
    }
    if (state.AllowPlayerIndicators) {
        bt_note_host_player(static_cast<uint8_t>(
            state.PlayerLight1 | state.PlayerLight2 << 1 | state.PlayerLight3 << 2 |
            state.PlayerLight4 << 3 | state.PlayerLight5 << 4 | state.PlayerLightFade << 5));
    }
#if defined(DS5_FEATURE_TRACE)
    // Quiet by design: only report when the host actually asks for a
    // lightbar change, so rumble and trigger traffic does not drown
    // the log. This answers whether Steam's colour changes reach us
    // at all after a reconnect, which splits "the host stopped
    // sending" from "the controller stopped listening".
    {
        // One line per CHANGE in what the host asks of the LEDs, not per report.
        const uint8_t player = static_cast<uint8_t>(
            state.PlayerLight1 | state.PlayerLight2 << 1 | state.PlayerLight3 << 2 |
            state.PlayerLight4 << 3 | state.PlayerLight5 << 4 | state.PlayerLightFade << 5);
        const uint32_t key = static_cast<uint32_t>(state.AllowLedColor) |
                             static_cast<uint32_t>(state.ResetLights) << 1 |
                             static_cast<uint32_t>(state.AllowPlayerIndicators) << 2 |
                             static_cast<uint32_t>(player) << 3;
        const uint32_t rgb = static_cast<uint32_t>(state.LedRed) << 16 |
                             static_cast<uint32_t>(state.LedGreen) << 8 | state.LedBlue;
        static uint32_t last_key = 0xFFFFFFFFu, last_rgb = 0xFFFFFFFFu;
        static uint32_t reports = 0;
        reports++;
        if (key != last_key || (state.AllowLedColor && rgb != last_rgb)) {
            printf("[%lu] [LED] host: allow_led=%u reset=%u rgb=%06lX fade=%u bright=%u | allow_player=%u player=0x%02X | (%lu reports since last line)\n",
                   (unsigned long) port::now_ms(), (unsigned) state.AllowLedColor,
                   (unsigned) state.ResetLights, (unsigned long) rgb,
                   (unsigned) state.LightFadeAnimation, (unsigned) state.LightBrightness,
                   (unsigned) state.AllowPlayerIndicators, (unsigned) player,
                   (unsigned long) reports);
            last_key = key;
            if (state.AllowLedColor) last_rgb = rgb;
            reports = 0;
        }
    }
#endif
    bt_write(outputData, sizeof(outputData));
#if ENABLE_VERBOSE
    printf_hexdump(outputData,sizeof(outputData));
#endif
}

// Invoked when received SET_REPORT control request or
// received data on OUT endpoint ( Report ID = 0, Type = 0 )
void tud_hid_set_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer,
                           uint16_t bufsize) {
#ifdef ENABLE_WAKE_HID
    if (itf == usb_keyboard_instance()) {
        // Drop keyboard SET_REPORT (host LED state).
        return;
    }
#endif
    (void) itf;
    (void) report_id;
    (void) report_type;
    (void) buffer;
    (void) bufsize;

    if (is_pico_cmd(report_id)) {
        // TinyUSB owns this buffer. USB printf() may re-enter tud_task() and reuse it,
        // so copy the entire command before printing or processing it.
        uint8_t buf_copy[CFG_TUD_HID_EP_BUFSIZE];
        memcpy(buf_copy, buffer, bufsize);

#if ENABLE_VERBOSE
        printf("[HID] Receive 0x%02X setting config, funcid:0x%02X\n", report_id, buf_copy[0]);
#endif

        pico_cmd_set(report_id, buf_copy, bufsize);
        return;
    }

    // Feature reports written by the host must reach the controller: 0x80 is
    // the test command / DSE unlock, 0x60-0x62 are profile blocks.
    // set_feature_data() adds the 0x53 BT wrapper and recomputes the CRC that
    // the USB path leaves as zero (USB does not validate it, BT does).
    if (report_type == HID_REPORT_TYPE_FEATURE &&
        (report_id == 0x80 || (report_id >= 0x60 && report_id <= 0x62))) {
        // TinyUSB owns this buffer and the BT pump can re-enter USB printf,
        // so copy it before touching anything else.
        uint8_t buf_copy[CFG_TUD_HID_EP_BUFSIZE];
        const uint16_t n = bufsize < sizeof(buf_copy) ? bufsize : (uint16_t) sizeof(buf_copy);
        memcpy(buf_copy, buffer, n);
        set_feature_data(report_id, buf_copy, n);
        return;
    }

    // Output report 0x02 arrives on the interrupt OUT endpoint (report_id 0,
    // the id in buffer[0]) or, e.g. from HidD_SetOutputReport, as SET_REPORT
    // on the control pipe (report_id 2, TinyUSB has stripped the id).
    if (report_id == 0 && bufsize > 0 && buffer[0] == 0x02) {
        forward_output_report(buffer + 1, bufsize - 1);
    } else if (report_type == HID_REPORT_TYPE_OUTPUT && report_id == 0x02) {
        forward_output_report(buffer, bufsize);
    }
}

int main() {
    port::clocks_init();

    port::board_init();
    config_load();
#if !ENABLE_SERIAL
    usb_keyboard_only = get_config().enable_wake;
#endif
    tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = static_cast<tusb_speed_t>(port::kUsbSpeed)
    };
    tusb_init(port::kUsbRhPort, &dev_init);
#if !ENABLE_SERIAL
    if (!usb_keyboard_only) {
        port::delay_ms(150);
        tud_disconnect();
    }
#endif
    port::board_init_after_tusb();
#if ENABLE_SERIAL
    stdio_usb_init();
    while (!stdio_usb_connected()) {
        tud_task();
    }
    port::delay_ms(150);
#endif

    if (!port::bt_transport_init()) {
        // Returning here hangs the board (the watchdog isn't armed yet) until
        // it is unplugged; reboot instead so the next boot retries.
        printf("Failed to initialize BT transport, rebooting\n");
        port::delay_ms(500);
        port::reboot();
    }
    // Must precede any led_set(): on ESP32-S31 this creates the RMT handle for
    // the addressable LED, without which led_set() silently does nothing. The
    // Pico backend only needs it to drive the pin low, which is what the
    // following call did on its own before.
    port::led_init();
    port::led_set(false);

    port::smps_force_pwm();

#if ENABLE_BATT_LED
    battery_led_init();
#endif

#if !ENABLE_SERIAL
    if (port::watchdog_caused_reboot()) {
        printf("Rebooted by Watchdog!\n");
        // 当崩溃重启以后，闪三下灯
        for (int i = 0; i < 6; i++) {
            if (i % 2 == 0) {
                port::led_set(true);
            } else {
                port::led_set(false);
            }
            port::delay_ms(500);
        }
    } else {
        printf("Clean boot\n");
    }
#endif

    wake_init();

    gpio_on_disconnect();

    bt_init();
    bt_register_data_callback(on_bt_data);

    audio_init();

#if !ENABLE_SERIAL
    port::watchdog_enable(1000);
#endif

    while (1) {
#if !ENABLE_SERIAL
        port::watchdog_update();
#endif
        port::bt_transport_poll();
        bt_task();
#if defined(PORT_PLATFORM_ESP32S31)
        usb_reconnect_task();
#endif
        tud_task();
        wake_task();
        button_shortcut_task();
        touchpad_mouse_task();
        audio_loop();
#if ENABLE_DEBUG
        debug_log_core1_stack_usage();
#endif
        interrupt_loop();
#if ENABLE_BATT_LED
        battery_led_tick();
#endif
        button_check();
        bt_inquiring_led();
    }
}
