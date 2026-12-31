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
#include "hardware/structs/usb.h"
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
#define WAKE_RECONNECT_RETRY_US  4000000 // 4 s — retry if host missed disconnect and tud_mount_cb never fired;
                                         // a host that has just woken up may need 3 s to enumerate
#define WAKE_CONTROLLER_INIT_TIMEOUT_US 2000000 // wait for the Bluetooth controller type
#define WAKE_RECONNECT_MAX_RETRIES 2     // cap stalled-remount retries so slow hubs cannot loop forever
#define WAKE_KEY_HOLD_US       80000   // 80 ms keydown -> keyup gap
#define WAKE_KEY_UP_SETTLE_US 200000   // 200 ms between attempts (or before DONE)
#define WAKE_REQUEST_TIMEOUT_US 5000000
#define WAKE_KEY_TIMEOUT_US   1000000  // 1s: max wait for keyboard endpoint ready after resume
#define WAKE_KEY_ATTEMPTS     2
#define WAKE_DISCONNECT_DEBOUNCE_US 7000000  // 7s: only disconnect (and thereby power off) the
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
static uint64_t controller_connected_at_us = 0;
static bool controller_initialized = false;
static bool controller_input_seen = false;
static bool controller_edge = false;
static uint64_t next_type_query_us = 0;
static bool pending_usb_reconnect = false;
static volatile uint64_t reconnect_started_us = 0;
static uint8_t reconnect_retries = 0;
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
    // The flag of the last frame before the sleep is still set, and TinyUSB would take it for
    // the first frame of an awake host. Reading the frame number clears it. A host that failed
    // to enumerate the dongle sends no resume, so there the early one has to start the retry.
    if (!usb_reconfiguring) {
        [[maybe_unused]] const uint32_t last_frame = usb_hw->sof_rd;
    }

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
        suspend_at_us = 0; // the controller is in use, keep it connected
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

void wake_on_controller_type(bool edge) {
    // Only the first valid answer on this link can correct a provisional
    // descriptor. Repeated feature reads from the host must not detach USB.
    if (controller_initialized) return;
    controller_initialized = true;
    controller_edge = edge;
    if (get_config().controller_mode == 2 && edge != is_dse) pending_usb_reconnect = true;
#if ENABLE_SERIAL
    is_dse = edge;
#endif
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
    const uint64_t now = time_us_64();
    suspend_at_us = 0;
    host_suspended = true;
    host_resumed_event = false;
    reconnect_retries = 0;

    // Only arm the delayed disconnect for a controller that was already
    // connected when the host suspended. A pending timer must not drop a
    // controller that connects later during PC startup.
    if (bt_is_connected()) {
        suspend_at_us = now;
    } else {
        WAKE_DBG("suspend disconnect not armed (no controller connected)");
    }
    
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
    controller_connected_at_us = time_us_64();
    next_type_query_us = controller_connected_at_us + 500'000;
    controller_initialized = controller_input_seen = controller_edge = false;
    pending_usb_reconnect = true;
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
    // The host took longer than WAKE_REQUEST_TIMEOUT_US and still needs the wake key.
    if (host_suspended && state == WAKE_DONE) enter_state(WAKE_REQUESTED);
    host_suspended = false;
    host_resumed_event = true;
    resume_at_us = time_us_64();
    suspend_at_us = 0;   // resumed before the debounce elapsed -> cancel the disconnect

    // Only a fresh mount completes a controller descriptor switch.
    if (!get_config().enable_wake && !bt_is_connected()) {
        usb_reconfiguring = false;
#if !ENABLE_SERIAL
        if (!host_sleep_in_progress()) {
            tud_disconnect();
        }
#endif
    }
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

#if !ENABLE_SERIAL
    if (!get_config().enable_wake && !bt_is_connected() && !host_sleep_in_progress()) {
        tud_disconnect();
    }
#endif
}

void wake_on_bt_input(const uint8_t *hid_input, uint16_t len) {
    // Called after main.cpp has validated a full, non-mic 0x31 report.
    if (!controller_input_seen && bt_is_connected()) controller_input_seen = true;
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
    controller_connected_at_us = 0;
    controller_initialized = controller_input_seen = controller_edge = false;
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

static bool send_wake_key(bool pressed) {
    uint8_t report[8] = {0, 0, static_cast<uint8_t>(pressed ? WAKE_KEYCODE_F15 : 0)};
    return tud_hid_n_ready(WAKE_KBD_INSTANCE) &&
           tud_hid_n_report(WAKE_KBD_INSTANCE, 0, report, sizeof(report));
}

static void finish_wake(void) {
    critical_section_enter_blocking(&wake_cs);
    enter_state(WAKE_DONE);
    key_attempts = 0;
    critical_section_exit(&wake_cs);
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

    wake_state_t s = WAKE_IDLE;
    uint64_t entered = 0;
    if (get_config().enable_wake) {
        critical_section_enter_blocking(&wake_cs);
        s = state;
        entered = state_entered_us;
        critical_section_exit(&wake_cs);
    }

    switch (s) {
        case WAKE_IDLE:
        case WAKE_PENDING_PRESS:
        case WAKE_DONE:
            break;

        case WAKE_REQUESTED: {
            if (!host_resumed_event && host_suspended) {
                if (now - entered <= WAKE_REQUEST_TIMEOUT_US) return;
                WAKE_DBG("REQUESTED timeout: no resume signaling");
                if (!tud_suspended()) host_suspended = false;
                finish_wake();
                break;
            }
            host_resumed_event = false;
            const uint64_t settle_origin = resume_at_us > entered ? resume_at_us : entered;
            if (now - settle_origin < WAKE_SETTLE_US) return;
            if (send_wake_key(true)) {
                critical_section_enter_blocking(&wake_cs);
                key_attempts = 1;
                enter_state(WAKE_KEY_DOWN);
                critical_section_exit(&wake_cs);
                return;
            }
            if (now - settle_origin < WAKE_KEY_TIMEOUT_US) return;
            WAKE_DBG("REQUESTED timeout: could not send F15");
            finish_wake();
            break;
        }

        case WAKE_KEY_DOWN:
            if (now - entered < WAKE_KEY_HOLD_US) return;
            if (send_wake_key(false)) {
                critical_section_enter_blocking(&wake_cs);
                enter_state(WAKE_KEY_UP_SENT);
                critical_section_exit(&wake_cs);
                return;
            }
            if (now - entered < WAKE_KEY_TIMEOUT_US) return;
            WAKE_DBG("KEY_DOWN timeout: could not release F15");
            finish_wake();
            break;

        case WAKE_KEY_UP_SENT:
            if (now - entered < WAKE_KEY_UP_SETTLE_US) return;
            if (key_attempts < WAKE_KEY_ATTEMPTS) {
                if (send_wake_key(true)) {
                    critical_section_enter_blocking(&wake_cs);
                    ++key_attempts;
                    enter_state(WAKE_KEY_DOWN);
                    critical_section_exit(&wake_cs);
                    return;
                }
                if (now - entered < WAKE_KEY_TIMEOUT_US) return;
                WAKE_DBG("KEY_UP_SENT timeout: could not resend F15");
            }
            finish_wake();
            break;
    }

#if !ENABLE_SERIAL
    if (host_suspended || tud_suspended() || wake_keyboard_busy() || host_sleep_in_progress()) return;

    // A resume can leave the full controller visible even after Bluetooth drops.
    // Wait for the same settle window and mount confirmation in both directions.
    const bool keyboard_only = !bt_is_connected();
    if (keyboard_only && !get_config().enable_wake) return;
    if (!keyboard_only && !controller_initialized) {
        if (now - controller_connected_at_us < WAKE_CONTROLLER_INIT_TIMEOUT_US) {
            if (next_type_query_us && now >= next_type_query_us) {
                next_type_query_us = now + 500'000;
                bt_request_controller_type();
            }
            return;
        }
        // Without a feature response require actual gamepad input before
        // presenting a full device. Auto falls back to DS5 on each new link.
        if (!controller_input_seen) return;
    }
    if (resume_at_us != 0 && now - resume_at_us < WAKE_RECONNECT_SETTLE_US) return;

    const bool mode_change = keyboard_only ? !usb_keyboard_only || usb_sleep_mode
                                           : usb_keyboard_only || pending_usb_reconnect;
    const bool mount_stalled = usb_reconfiguring && reconnect_started_us != 0 &&
                               now - reconnect_started_us >= WAKE_RECONNECT_RETRY_US &&
                               reconnect_retries < WAKE_RECONNECT_MAX_RETRIES;
    if (mode_change || mount_stalled) {
        if (mode_change) {
            reconnect_retries = 0;
        } else {
            ++reconnect_retries;
        }
        if (!keyboard_only) is_dse = controller_edge;
        pending_usb_reconnect = false;
        WAKE_DBG("executing usb_reconnect(keyboard_only=%d, retry=%d)",
                 (int)keyboard_only, (int)reconnect_retries);
        usb_reconnect(keyboard_only);
    }
#endif
}

#endif // ENABLE_WAKE_HID
