//
// Created by awalol on 2026/4/30.
//

#include "wake.h"
#include "usb.h"

#ifdef ENABLE_WAKE_HID

#include <cstdio>
#include <cstring>
#include "bt.h"
#include "tusb.h"
#include "device/dcd.h"
#include "pico/sync.h"
#include "pico/time.h"
#include "button_shortcut.h"
#include "config.h"
#include "touchpad_mouse.h"


#define WAKE_KBD_INSTANCE     usb_keyboard_instance()
#define WAKE_KEYCODE_F15      0x68
// Post-resume timings tuned for "wake-and-resleep" Windows behavior: the host
// resumes USB, but if no HID input is consumed during the brief wake window
// the system can re-suspend within ~1 s. Bigger settles + a second F15 give
// Windows multiple polling cycles to pick the keystroke up.
#define WAKE_SETTLE_US        150000   // 150 ms — let host finish USB re-init
#define WAKE_RECONNECT_SETTLE_US 2000000 // 2 s — let Windows xHCI/PnP finish wake before re-enumerating
#define WAKE_RECONNECT_RETRY_US  2000000 // 2 s — retry if host missed disconnect and tud_mount_cb never fired
#define WAKE_RECONNECT_MAX_RETRIES 2     // cap stalled-remount retries so slow hubs cannot loop forever
#define WAKE_KEY_HOLD_US       80000   // 80 ms keydown -> keyup gap
#define WAKE_KEY_UP_SETTLE_US 200000   // 200 ms between attempts (or before DONE)
#define WAKE_REQUEST_TIMEOUT_US 5000000
#define WAKE_KEY_TIMEOUT_US   1000000  // 1s: max wait for keyboard endpoint ready after resume
#define WAKE_KEY_ATTEMPTS     2
#define WAKE_DISCONNECT_DEBOUNCE_US 3000000  // 3s: only disconnect (and thereby power off) the
                                             // controller after a sustained suspend; ignore brief
                                             // hub-induced suspends while the host is awake.
#define WAKE_RECONNECT_GRACE_US   5000000  // 5s: after a deliberate USB reconnect, ignore the
                                           // suspend it causes (it is not a host sleep).
                                           // Cleared early when the device re-mounts.

#ifdef WAKE_DEBUG
#  define WAKE_DBG(fmt, ...) printf("[wake] " fmt "\n", ##__VA_ARGS__)
static const char *wake_state_name(int s) {
    switch (s) {
    case 0: return "IDLE";
    case 1: return "PENDING_PRESS";
    case 2: return "REQUESTED";
    case 3: return "KEY_DOWN";
    case 4: return "KEY_UP_SENT";
    case 5: return "DONE";
    default: return "?";
    }
}
#else
#  define WAKE_DBG(fmt, ...) ((void)0)
#endif

typedef enum {
    WAKE_IDLE,
    WAKE_PENDING_PRESS,
    WAKE_REQUESTED,
    WAKE_KEY_DOWN,
    WAKE_KEY_UP_SENT,
    WAKE_DONE,
} wake_state_t;

static critical_section_t wake_cs;
static volatile bool host_suspended = false;
static volatile bool host_resumed_event = false;
static volatile uint64_t resume_at_us = 0;
static volatile bool pending_usb_reconnect = false;
static volatile uint64_t reconnect_started_us = 0;
static volatile uint8_t reconnect_retries = 0;
static wake_state_t state = WAKE_IDLE;
static uint64_t state_entered_us = 0;
static uint8_t key_attempts = 0;
// Last-seen DualSense button bytes. Idle defaults: byte 7 = 0x08 (D-pad
// released), bytes 8 / 9 = 0 (no shoulders, no PS / touchpad / mute).
static uint8_t prev_b7 = 0x08;
static uint8_t prev_b8 = 0x00;
static uint8_t prev_b9 = 0x00;
// Debounced controller disconnect: time of the pending suspend (0 = none pending).
static volatile uint64_t suspend_at_us = 0;
// During a deliberate USB reconnect, ignore the suspend it triggers until this time.
static volatile uint64_t reconnect_until_us = 0;

static void enter_state(wake_state_t s) {
    state = s;
    state_entered_us = time_us_64();
}

static void request_host_wake(const char *reason) {
    bool ok = tud_remote_wakeup();

    // Linux quirk: Sometimes Linux fails to set the REMOTE_WAKEUP feature
    // flag before the second suspend, causing TinyUSB to refuse to wake.
    // If we are suspended but ok is false, we force the wake signal.
    if (!ok && (host_suspended || tud_suspended())) {
        WAKE_DBG("%s: tud_remote_wakeup()=0 but suspended. Forcing DCD wake.", reason);
        dcd_remote_wakeup(0);
        ok = true;
    }

    if (ok) {
        critical_section_enter_blocking(&wake_cs);
        state = WAKE_REQUESTED;
        state_entered_us = time_us_64();
        critical_section_exit(&wake_cs);
        WAKE_DBG("%s -> REQUESTED", reason);
    }
#ifdef WAKE_DEBUG
    else {
        static uint64_t last_log = 0;
        const uint64_t now = time_us_64();
        if (now - last_log > 5000000) {
            WAKE_DBG("%s, tud_remote_wakeup()=0 (USB bus not in suspend) -- 5s heartbeat", reason);
            last_log = now;
        }
    }
#endif
}

void wake_init(void) {
    critical_section_init(&wake_cs);
}

// Called right before a deliberate USB reconnect (FUNC_RECONNECT): arm a grace window so the
// suspend the reconnect causes is ignored, and drop any already-pending disconnect.
void wake_note_usb_reconnect(void) {
    const uint64_t now = time_us_64();
    reconnect_started_us = now;
    reconnect_until_us = now + WAKE_RECONNECT_GRACE_US;
    suspend_at_us = 0;
}

// Defer usb_reconnect(false) when the controller finishes BT feature init (0x20)
// while the USB bus is still suspended or the post-resume F15 wake sequence is in
// flight. Tearing down the USB pull-up during S3/Modern Standby resume causes the
// host to miss the disconnect pulse (leaving usb_reconfiguring stuck true
// or keeping the wake-keyboard descriptor) and aborts the F15 wake keystrokes.
bool wake_defer_usb_reconnect(void) {
    if (!get_config().enable_wake) return false;
    const uint64_t now = time_us_64();
    critical_section_enter_blocking(&wake_cs);
    const bool busy = state == WAKE_REQUESTED || state == WAKE_KEY_DOWN ||
                      state == WAKE_KEY_UP_SENT;
    const bool settling = (resume_at_us != 0) && (now - resume_at_us < WAKE_RECONNECT_SETTLE_US);
    const bool defer = host_suspended || tud_suspended() || busy || settling;
    pending_usb_reconnect = defer;
    critical_section_exit(&wake_cs);
    if (defer) {
        WAKE_DBG("deferring usb_reconnect(false) until wake/resume completes");
    }
    return defer;
}

extern "C" void tud_suspend_cb(bool remote_wakeup_en) {
    button_shortcut_reset(); // Never carry a latched modifier across USB suspend.
    touchpad_mouse_on_usb_suspend();
    WAKE_DBG("tud_suspend_cb remote_wakeup_en=%d prev_state=%s",
             (int)remote_wakeup_en, wake_state_name(state));
    // A deliberate Reconnect USB (FUNC_RECONNECT) tears the bus down and back up, which looks
    // like a suspend but is not a host sleep -- ignore it so it cannot disconnect the controller.
    // See wake_note_usb_reconnect().
    if (time_us_64() < reconnect_until_us) {
        WAKE_DBG("suspend during reconnect grace -> ignored");
        return;
    }
    // The disconnect runs on every genuine suspend, independent of enable_wake. The DS5 powers
    // off when its Bluetooth link is disconnected, saving battery during a real sleep/shutdown.
    // A spurious hub suspend is filtered by the debounce below, not a gate -- it resumes and
    // tud_resume_cb / tud_mount_cb cancel the pending disconnect first.
    suspend_at_us = time_us_64();
    host_suspended = true;
    host_resumed_event = false;
    reconnect_retries = 0;
    
    // Everything below is the wake-UP path (press a key to wake the host) -- enable_wake only.
    if (!get_config().enable_wake) return;

    // Unconditionally re-arm on suspend. If a previous wake attempt hung
    // (e.g. Linux ignored a keystroke and left the endpoint busy forever),
    // we must abort and reset so the NEXT wake attempt can trigger.
    state = WAKE_PENDING_PRESS;
    state_entered_us = time_us_64();
    prev_b7 = 0x08; prev_b8 = 0x00; prev_b9 = 0x00;
    key_attempts = 0;
    WAKE_DBG("-> PENDING_PRESS");
}

void wake_on_bt_connect(void) {
    if (!get_config().enable_wake) return;
    critical_section_enter_blocking(&wake_cs);
    const bool should_wake = (host_suspended || tud_suspended()) &&
        (state == WAKE_IDLE || state == WAKE_DONE || state == WAKE_PENDING_PRESS);
    critical_section_exit(&wake_cs);

    if (should_wake) {
        request_host_wake("BT reconnect while suspended");
    }
}

extern "C" void tud_resume_cb(void) {
    WAKE_DBG("tud_resume_cb state=%s", wake_state_name(state));
    host_suspended = false;
    host_resumed_event = true;
    resume_at_us = time_us_64();
    suspend_at_us = 0;   // resumed before the debounce elapsed -> cancel the disconnect

    // If a USB reconnect happened while the host was entering/exiting sleep and the
    // host resumed the bus without resetting/re-enumerating it, tud_mount_cb() will
    // not fire; clear usb_reconfiguring and schedule a fresh reconnect if needed.
    if (usb_reconfiguring) {
        usb_reconfiguring = false;
        if (bt_is_connected()) {
            pending_usb_reconnect = true;
        }
    }

#if !ENABLE_SERIAL
    if (!bt_is_connected() && !host_sleep_in_progress()) {
        if (!get_config().enable_wake) {
            tud_disconnect();
        } else if (!usb_keyboard_only) {
            usb_reconnect(true);
        }
    }
#endif
}

extern "C" void tud_mount_cb(void) {
    button_shortcut_reset();
    touchpad_mouse_on_usb_mount();
    usb_reconfiguring = false;
    WAKE_DBG("tud_mount_cb state=%s", wake_state_name(state));
    host_suspended = false;
    host_resumed_event = true;
    resume_at_us = time_us_64();
    suspend_at_us = 0;
    reconnect_until_us = 0;   // reconnect finished re-enumerating; end the grace early
    reconnect_retries = 0;

    // Remove the ghost controller on resume/re-enumeration; retain only the wake keyboard when enabled.
    // If USB keep-charging is enabled, the PC may show a ghost device after startup/resume.
#if !ENABLE_SERIAL
    if (!bt_is_connected() && !host_sleep_in_progress()) {
        if (!get_config().enable_wake) {
            tud_disconnect();
        } else if (!usb_keyboard_only) {
            usb_reconnect(true);
        }
    }
#endif
}

void wake_on_bt_input(const uint8_t *hid_input, uint16_t len) {
    if (!get_config().enable_wake) return;
    if (len < 10) return;
    // DualSense BT 0x31 input report layout (after main.cpp's `data + 3` skip):
    //   byte 7 low nibble: D-pad direction (0x08 idle); high nibble: face buttons
    //   byte 8: L1, R1, L2 click, R2 click, share, options, L3, R3
    //   byte 9: PS (bit 0), touchpad-click (bit 1), mute (bit 2)
    //
    // We trigger on ANY change in those three button bytes, not strictly on
    // the PS bit. Reasons:
    //   1. The DualSense's BT radio enters a low-power sniff mode after a
    //      period of inactivity. The PS button alone often does not wake
    //      the radio out of sniff -- shoulder buttons reliably do. So the
    //      first BT report after S3 is most likely whichever button the
    //      user happened to press to wake the radio. PS itself counts as
    //      "any button" too, so the single-press UX still works.
    //   2. We additionally call tud_remote_wakeup() speculatively even from
    //      WAKE_IDLE / WAKE_DONE state. TinyUSB returns true only when the
    //      host actually USB-suspended the bus; otherwise it's a no-op. This
    //      protects against the case where tud_suspend_cb didn't fire (e.g.
    //      a hub between the host and the dongle masking the suspend signal
    //      from downstream). On success the FSM transitions to REQUESTED and
    //      proceeds with the keystroke as normal.
    const uint8_t b7 = hid_input[7];
    const uint8_t b8 = hid_input[8];
    const uint8_t b9 = hid_input[9];

    critical_section_enter_blocking(&wake_cs);
    const bool changed = (b7 != prev_b7) || (b8 != prev_b8) || (b9 != prev_b9);
    const bool armable = (state == WAKE_IDLE || state == WAKE_DONE || state == WAKE_PENDING_PRESS);
    prev_b7 = b7; prev_b8 = b8; prev_b9 = b9;
    critical_section_exit(&wake_cs);

    if (changed && armable) {
        request_host_wake("button event");
    }
}

void wake_on_bt_disconnect(void) {
    critical_section_enter_blocking(&wake_cs);
    state = WAKE_IDLE;
    pending_usb_reconnect = false;
    reconnect_retries = 0;
    prev_b7 = 0x08; prev_b8 = 0x00; prev_b9 = 0x00;
    critical_section_exit(&wake_cs);
    button_shortcut_reset();
}

bool wake_keyboard_busy() {
    if (!get_config().enable_wake) return false;
    critical_section_enter_blocking(&wake_cs);
    const bool busy = state == WAKE_REQUESTED || state == WAKE_KEY_DOWN ||
                      state == WAKE_KEY_UP_SENT;
    critical_section_exit(&wake_cs);
    return busy;
}

void wake_task(void) {
    const uint64_t now = time_us_64();

    // Commit the deferred controller disconnect once we have stayed suspended past the debounce
    // window (a genuine host sleep/shutdown). Runs regardless of enable_wake -- it is a
    // battery-save, not part of the wake-UP path. A transient hub suspend will already have
    // been cancelled by tud_resume_cb / tud_mount_cb before this fires.
    if (suspend_at_us != 0 && host_suspended &&
        now - suspend_at_us >= WAKE_DISCONNECT_DEBOUNCE_US) {
        bt_disconnect();
        suspend_at_us = 0;
        WAKE_DBG("suspend debounce elapsed -> bt_disconnect()");
    }

    if (!get_config().enable_wake) return;

    critical_section_enter_blocking(&wake_cs);
    const wake_state_t s = state;
    const uint64_t entered = state_entered_us;
    critical_section_exit(&wake_cs);

    switch (s) {
            case WAKE_IDLE:
            case WAKE_PENDING_PRESS:
            case WAKE_DONE:
                break;

            case WAKE_REQUESTED: {
                if (host_resumed_event || !host_suspended) {
                    if (host_resumed_event) {
                        host_resumed_event = false;
                        if (resume_at_us == 0) {
                            resume_at_us = now;
                        }
                    }
                    const uint64_t settle_origin = resume_at_us > entered ? resume_at_us : entered;
                    if (now - settle_origin < WAKE_SETTLE_US) return;
                    if (!tud_hid_n_ready(WAKE_KBD_INSTANCE)) {
#ifdef WAKE_DEBUG
                        static uint64_t last_log = 0;
                        if (now - last_log > 1000000) {
                            WAKE_DBG("REQUESTED waiting: hid_n_ready=0 (heartbeat 1Hz)");
                            last_log = now;
                        }
#endif
                        if (now - settle_origin > WAKE_KEY_TIMEOUT_US) {
                            WAKE_DBG("REQUESTED: hid_n_ready timeout -> DONE");
                            critical_section_enter_blocking(&wake_cs);
                            enter_state(WAKE_DONE);
                            key_attempts = 0;
                            critical_section_exit(&wake_cs);
                            break;
                        }
                        return;
                    }
                    uint8_t rpt[8] = { 0, 0, WAKE_KEYCODE_F15, 0, 0, 0, 0, 0 };
                    const bool sent = tud_hid_n_report(WAKE_KBD_INSTANCE, 0, rpt, sizeof(rpt));
                    WAKE_DBG("REQUESTED: sent keydown 0x%02X -> %d", WAKE_KEYCODE_F15, (int)sent);
                    if (sent) {
                        critical_section_enter_blocking(&wake_cs);
                        enter_state(WAKE_KEY_DOWN);
                        critical_section_exit(&wake_cs);
                    }
                } else if (now - entered > WAKE_REQUEST_TIMEOUT_US) {
                    WAKE_DBG("REQUESTED timeout 5s -> DONE (no resume signaling; may have already woken)");
                    critical_section_enter_blocking(&wake_cs);
                    if (!tud_suspended()) {
                        host_suspended = false;
                    }
                    enter_state(WAKE_DONE);
                    key_attempts = 0;
                    critical_section_exit(&wake_cs);
                    break;
                }
                return;
            }

            case WAKE_KEY_DOWN: {
                if (now - entered < WAKE_KEY_HOLD_US) return;
                if (!tud_hid_n_ready(WAKE_KBD_INSTANCE)) {
#ifdef WAKE_DEBUG
                    static uint64_t last_log = 0;
                    if (now - last_log > 1000000) {
                        WAKE_DBG("KEY_DOWN waiting: hid_n_ready=0 (heartbeat 1Hz)");
                        last_log = now;
                    }
#endif
                    if (now - entered > WAKE_KEY_TIMEOUT_US) {
                        WAKE_DBG("KEY_DOWN: hid_n_ready timeout -> DONE");
                        critical_section_enter_blocking(&wake_cs);
                        enter_state(WAKE_DONE);
                        key_attempts = 0;
                        critical_section_exit(&wake_cs);
                        break;
                    }
                    return;
                }
                uint8_t up[8] = { 0 };
                const bool sent = tud_hid_n_report(WAKE_KBD_INSTANCE, 0, up, sizeof(up));
                WAKE_DBG("KEY_DOWN: sent keyup -> %d", (int)sent);
                if (sent) {
                    critical_section_enter_blocking(&wake_cs);
                    enter_state(WAKE_KEY_UP_SENT);
                    critical_section_exit(&wake_cs);
                }
                return;
            }

            case WAKE_KEY_UP_SENT: {
                if (now - entered < WAKE_KEY_UP_SETTLE_US) return;
                if (key_attempts + 1 < WAKE_KEY_ATTEMPTS) {
                    // Retry: do NOT re-enter WAKE_REQUESTED (which gates on a
                    // fresh tud_resume_cb event). We already established the
                    // host woke once; just send another keydown directly. If the
                    // host has dipped back into suspend, tud_hid_n_ready will be
                    // false and we'll heartbeat from KEY_DOWN until it returns.
                    if (!tud_hid_n_ready(WAKE_KBD_INSTANCE)) {
#ifdef WAKE_DEBUG
                        static uint64_t last_log = 0;
                        if (now - last_log > 1000000) {
                            WAKE_DBG("KEY_UP_SENT retry waiting: hid_n_ready=0 (heartbeat 1Hz)");
                            last_log = now;
                        }
#endif
                        if (now - entered > WAKE_KEY_TIMEOUT_US) {
                            WAKE_DBG("KEY_UP_SENT: hid_n_ready timeout -> DONE");
                            critical_section_enter_blocking(&wake_cs);
                            enter_state(WAKE_DONE);
                            key_attempts = 0;
                            critical_section_exit(&wake_cs);
                            break;
                        }
                        return;
                    }
                    key_attempts++;
                    uint8_t rpt[8] = { 0, 0, WAKE_KEYCODE_F15, 0, 0, 0, 0, 0 };
                    const bool sent = tud_hid_n_report(WAKE_KBD_INSTANCE, 0, rpt, sizeof(rpt));
                    WAKE_DBG("KEY_UP_SENT: retrying F15 (attempt %d/%d) -> %d",
                             (int)key_attempts + 1, (int)WAKE_KEY_ATTEMPTS, (int)sent);
                    if (sent) {
                        critical_section_enter_blocking(&wake_cs);
                        enter_state(WAKE_KEY_DOWN);
                        critical_section_exit(&wake_cs);
                    }
                    return;
                } else {
                    WAKE_DBG("KEY_UP_SENT settle done -> DONE");
                    critical_section_enter_blocking(&wake_cs);
                    enter_state(WAKE_DONE);
                    key_attempts = 0;
                    critical_section_exit(&wake_cs);
                    break;
                }
            }
    }

#if !ENABLE_SERIAL
    // Once the host has resumed, the wake keystroke sequence has finished, and
    // Windows' USB/PnP stack has settled after resume, perform the deferred USB
    // re-enumeration so the awake host sees the disconnect and mounts the full
    // DualSense composite device. Also recover if the controller is connected over
    // BT while USB is still stuck in keyboard-only mode or waiting for remount.
    if (!host_suspended && !tud_suspended() && !wake_keyboard_busy() && !host_sleep_in_progress() &&
        (resume_at_us == 0 || now - resume_at_us >= WAKE_RECONNECT_SETTLE_US)) {
        const bool need_full_device = bt_is_connected() && usb_keyboard_only && !usb_reconfiguring;
        const bool mount_stalled = bt_is_connected() && usb_reconfiguring &&
                                   reconnect_started_us != 0 &&
                                   reconnect_retries < WAKE_RECONNECT_MAX_RETRIES &&
                                   (now - reconnect_started_us >= WAKE_RECONNECT_RETRY_US);
        if (pending_usb_reconnect || need_full_device || mount_stalled) {
            pending_usb_reconnect = false;
            if (mount_stalled) {
                reconnect_retries++;
            }
            if (bt_is_connected()) {
                WAKE_DBG("executing usb_reconnect(false) (need_full=%d stalled=%d)",
                         (int)need_full_device, (int)mount_stalled);
                usb_reconnect(false);
            }
        }
    }
#endif
}

#endif // ENABLE_WAKE_HID
