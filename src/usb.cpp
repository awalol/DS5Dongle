//
// Created by awalol on 2026/3/4.
//

#include "port/port.h"

#include "bt.h"
#include "tusb.h"
#include "config.h"
#include "utils.h"
#include "usb.h"
#include "wake.h"
#include "audio.h"

// USB descriptor mode: true exposes only the wake keyboard; false exposes the full device.
bool usb_keyboard_only = false;
// True when re-enumerated into keyboard + System Control mode to send a host sleep pulse.
bool usb_sleep_mode = false;
// True from deliberate USB disconnect until remount, preventing reports to stale HID interfaces.
bool usb_reconfiguring = false;
#if defined(PORT_PLATFORM_ESP32S31)
static uint32_t usb_reconnect_at_ms = 0; // pending tud_connect(); 0 = none
#endif

uint8_t usb_keyboard_instance() { return usb_keyboard_only ? 0 : 1; }

static void reconnect_usb(bool keyboard_only, bool sleep_mode) {
    wake_note_usb_reconnect();
    tud_disconnect();
    usb_keyboard_only = keyboard_only;
    usb_sleep_mode = sleep_mode;
    usb_reconfiguring = true;
    extern bool spk_active;
    spk_active = false;
    set_mic_active(false);
#if defined(PORT_PLATFORM_ESP32S31)
    // Reconnect from the main loop instead of sleeping here. This runs from the
    // Bluetooth event handler (the 0x20 feature reply), and blocking there
    // stalled the BT pump long enough to overflow the HCI receive ring --
    // ~50 inbound packets dropped on every connect (at the old 150 ms gap).
    usb_reconnect_at_ms = port::now_ms() + 300;
    if (usb_reconnect_at_ms == 0) usb_reconnect_at_ms = 1;
#else
    port::watchdog_update();
    port::delay_ms(300);
    port::watchdog_update();
    tud_connect();
#endif
}

#if defined(PORT_PLATFORM_ESP32S31)
void usb_reconnect_task() {
    if (usb_reconnect_at_ms == 0 || port::now_ms() < usb_reconnect_at_ms) return;
    usb_reconnect_at_ms = 0;
    tud_connect();
}
#endif

void usb_reconnect(bool keyboard_only) {
    reconnect_usb(keyboard_only, false);
}

void usb_reconnect_sleep() {
    reconnect_usb(true, true);
}

uint8_t mute[2] = {}; // 0: SPEAKER(0x02) 1: MIC(0x05)
float volume[2] = {0.0f,48.0f}; // 0: SPEAKER(0x02) 1: MIC(0x05)

#define UAC1_ENTITY_SPK_FEATURE_UNIT    0x02
#define UAC1_ENTITY_MIC_FEATURE_UNIT    0x05

/*int main() {
    board_init();

    tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_AUTO
    };
    tusb_init(BOARD_TUD_RHPORT, &dev_init);

    board_init_after_tusb();

    while (1) {
        tud_task();
    }
}*/

//--------------------------------------------------------------------+
// Audio Callback Functions
//--------------------------------------------------------------------+

//--------------------------------------------------------------------+
// UAC1 Helper Functions
//--------------------------------------------------------------------+

static bool audio10_set_req_entity(tusb_control_request_t const *p_request, uint8_t *pBuff) {
    uint8_t channelNum = TU_U16_LOW(p_request->wValue);
    uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
    uint8_t entityID = TU_U16_HIGH(p_request->wIndex);
    uint8_t index = entityID == UAC1_ENTITY_SPK_FEATURE_UNIT ? 0 : 1;

    // If request is for our speaker feature unit
    if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT || entityID == UAC1_ENTITY_MIC_FEATURE_UNIT) {
        switch (ctrlSel) {
            case AUDIO10_FU_CTRL_MUTE:
                switch (p_request->bRequest) {
                    case AUDIO10_CS_REQ_SET_CUR: {
                        // Only 1st form is supported
                        TU_VERIFY(p_request->wLength == 1);

                        // Acknowledge host controls while locked, but preserve both
                        // the reported USB state and the controller's mute state.
                        if (get_config().lock_volume == 2) {
                            return true;
                        }

                        mute[index] = pBuff[0];

                        SetStateData state = {
                            .AllowAudioMute = 1,
                            .MicMute = mute[1],
                            .SpeakerMute = mute[0],
                            .HeadphoneMute = mute[0],
                        };
                        update_state(state);

                        TU_LOG2("    Set Mute: %d of entity: %u\r\n", mute[index], entityID);
                        return true;
                    }

                    default:
                        return false; // not supported
                }

            case AUDIO10_FU_CTRL_VOLUME:
                switch (p_request->bRequest) {
                    case AUDIO10_CS_REQ_SET_CUR:
                        // Only 1st form is supported
                        TU_VERIFY(p_request->wLength == 2);

                        // Windows device volume uses UAC SET_CUR rather than the
                        // HID output report filtered in forward_output_report().
                        if (get_config().lock_volume == 2) {
                            return true;
                        }

                        volume[index] = static_cast<float>(*reinterpret_cast<int16_t const *>(pBuff)) / 256;
                        if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT) {
                            SetStateData state = {
                                .AllowHeadphoneVolume = 1,
                                .AllowSpeakerVolume = 1,
                                .VolumeHeadphones = static_cast<uint8_t>(100.0f + volume[index]),
                                .VolumeSpeaker = static_cast<uint8_t>(100.0f + volume[index]),
                            };
                            update_state(state);
                        }
                        if (entityID == UAC1_ENTITY_MIC_FEATURE_UNIT) {
                            SetStateData state = {
                                .AllowMicVolume = 1,
                                .VolumeMic = static_cast<uint8_t>(volume[index]),
                            };
                            update_state(state);
                        }

                        TU_LOG2("    Set Volume: %d dB of entity: %u\r\n", volume[index], entityID);
                        return true;

                    default:
                        return false; // not supported
                }

            // Unknown/Unsupported control
            default:
                TU_BREAKPOINT();
                return false;
        }
    }

    return false;
}

static bool audio10_get_req_entity(uint8_t rhport, tusb_control_request_t const *p_request) {
    uint8_t channelNum = TU_U16_LOW(p_request->wValue);
    uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
    uint8_t entityID = TU_U16_HIGH(p_request->wIndex);
    uint8_t index = entityID == UAC1_ENTITY_SPK_FEATURE_UNIT ? 0 : 1;

    // If request is for our speaker feature unit
    if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT || entityID == UAC1_ENTITY_MIC_FEATURE_UNIT) {
        switch (ctrlSel) {
            case AUDIO10_FU_CTRL_MUTE:
                // Audio control mute cur parameter block consists of only one byte - we thus can send it right away
                // There does not exist a range parameter block for mute
                TU_LOG2("    Get Mute of entity: %u\r\n", entityID);
                return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &mute[index], 1);

            case AUDIO10_FU_CTRL_VOLUME:
                switch (p_request->bRequest) {
                    case AUDIO10_CS_REQ_GET_CUR:
                        TU_LOG2("    Get Volume of entity: %u\r\n", entityID); {
                            // Report the last accepted value, including while
                            // locked; a read must not change the held volume.
                            int16_t vol = volume[index] * 256; // convert to 1/256 dB units
                            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &vol, sizeof(vol));
                        }

                    case AUDIO10_CS_REQ_GET_MIN:
                        TU_LOG2("    Get Volume min of entity: %u\r\n", entityID); {
                            uint8_t min[2];
                            if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT) {
                                min[0] = 0x00;
                                min[1] = 0x9c;
                            }else {
                                min[0] = 0x00;
                                min[1] = 0x00;
                            }
                            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &min, sizeof(min));
                        }

                    case AUDIO10_CS_REQ_GET_MAX:
                        TU_LOG2("    Get Volume max of entity: %u\r\n", entityID); {
                            uint8_t max[2];
                            if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT) {
                                max[0] = 0x00;
                                max[1] = 0x00;
                            }else {
                                max[0] = 0x00;
                                max[1] = 0x30;
                            }
                            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &max, sizeof(max));
                        }

                    case AUDIO10_CS_REQ_GET_RES:
                        TU_LOG2("    Get Volume res of entity: %u\r\n", entityID); {
                            uint8_t res[2];
                            if (entityID == UAC1_ENTITY_SPK_FEATURE_UNIT) {
                                res[0] = 0x00;
                                res[1] = 0x01;
                            }else {
                                res[0] = 0x7a;
                                res[1] = 0x00;
                            }
                            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &res, sizeof(res));
                        }
                    // Unknown/Unsupported control
                    default:
                        TU_BREAKPOINT();
                        return false;
                }
                break;

            // Unknown/Unsupported control
            default:
                TU_BREAKPOINT();
                return false;
        }
    }

    return false;
}

// Invoked when audio class specific get request received for an entity
bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void) rhport;

    return audio10_get_req_entity(rhport, p_request);
}

// Invoked when audio class specific set request received for an entity
bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *buf) {
    (void) rhport;

    return audio10_set_req_entity(p_request, buf);
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len) {
    (void) instance;
    (void) len;
}

#ifndef ENABLE_WAKE_HID

void tud_suspend_cb(bool remote_wakeup_en) {
    printf("[USB PM] invoke tud_suspend_cb\n");
    if (!get_config().enable_wake) return;   // wake off: leave the controller's BT alone on a USB suspend (see wake.cpp)
    bt_disconnect();
}

#endif
