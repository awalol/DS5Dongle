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
#define WAKE_RECONNECT_RETRY_US  2000000 // 2 s — retry if host missed disconnect and tud_mount_cb never fired
#define WAKE_CONTROLLER_INIT_TIMEOUT_US 2000000 // wait for the Bluetooth controller type
#define WAKE_RECONNECT_MAX_RETRIES 2     // cap stalled-remount retries so slow hubs cannot loop forever
#define WAKE_KEY_HOLD_US       80000   // 80 ms keydown -> keyup gap
#define WAKE_KEY_UP_SETTLE_US 200000   // 200 ms between attempts (or before DONE)
#define WAKE_REQUEST_TIMEOUT_US 5000000
#define WAKE_KEY_TIMEOUT_US   1000000  // 1s: max wait for keyboard endpoint ready after resume
#define WAKE_KEY_ATTEMPTS     2
#ifdef ENABLE_WOL
#define WAKE_DISCONNECT_DEBOUNCE_US 3000000  // 3s: the boot grace below already covers the long
                                             // suspends of a booting host.
#else
#define WAKE_DISCONNECT_DEBOUNCE_US 7000000  // 7s: only disconnect (and thereby power off) the
                                             // controller after a sustained suspend; ignore brief
                                             // hub-induced suspends while the host is awake.
#endif
#define WAKE_RECONNECT_GRACE_US   5000000  // 5s: after a deliberate USB reconnect, ignore the
                                           // suspend it causes (it is not a host sleep).
                                           // Cleared early when the device re-mounts.
#define WAKE_BOOT_GRACE_US       90000000  // 90s after every USB mount: a cold boot goes
                                           // BIOS-enumerate -> bus reset -> OS-enumerate, and
                                           // the handoff can leave the bus suspended for longer
                                           // than the debounce above. Defers (does not skip) the
                                           // disconnect, so a controller that is already
                                           // connected is not dropped mid-boot.
#define WAKE_REMOUNT_GRACE_US    30000000  // 30s: same, for a mount that answers our own USB
                                           // reconnect. The PC was most likely already running,
                                           // so do not delay a later shutdown by the full 90 s.
#define WAKE_SOF_STALE_US           20000  // 20 ms: a running host sends a start-of-frame per ms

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
// While in the future, the sustained-suspend disconnect is deferred. Armed by the
// WoL path while the host boots after a magic packet.
static volatile uint64_t poweroff_suppress_until_us = 0;
// Boot grace: armed on every USB mount and only ever expires. Kept separate from
// poweroff_suppress_until_us so that cancelling a WoL cannot wipe it.
static volatile uint64_t boot_grace_until_us = 0;
// Start-of-frame tracking: direct evidence that a host is driving the bus.
static uint32_t last_sof_frame = 0;
static uint64_t last_sof_us = 0;
static bool host_seen = false;   // SOFs received since the controller connected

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

static void track_host_sof(uint64_t now) {
    const uint32_t frame = usb_hw->sof_rd & USB_SOF_RD_COUNT_BITS;
    if (frame == last_sof_frame) return;
    last_sof_frame = frame;
    last_sof_us = now;
    host_seen = true;
}

// TinyUSB's mounted/suspended flags are only refreshed by bus events, so they can
// still describe a host that was shut down while the device was detached.
bool usb_host_alive(void) {
    return last_sof_us != 0 && time_us_64() - last_sof_us < WAKE_SOF_STALE_US;
}

// True while our pull-up is on, i.e. a running host can see the device.
bool usb_attached(void) {
    return usb_hw->sie_ctrl & USB_SIE_CTRL_PULLUP_EN_BITS;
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

// Called by the WoL path on controller connect: while the woken host boots, its USB
// stays suspended for many seconds and the debounce would drop the controller
// mid-boot, forcing a second PS press. Defer that disconnect for 'duration_us'.
void wake_suppress_poweroff(uint64_t duration_us) {
    const uint64_t now = time_us_64();
    const uint64_t until = now + duration_us;
    if (until > poweroff_suppress_until_us) poweroff_suppress_until_us = until;
    // tud_suspend_cb only arms the disconnect for a controller that was already
    // connected when the host suspended. This one connected afterwards, so arm it
    // here: if the wake fails and the host stays down, the controller is dropped once
    // the window ends instead of draining its battery. Resume/mount cancels it.
    if (host_suspended && suspend_at_us == 0) suspend_at_us = now;
}

// Disarm wake_suppress_poweroff(): the PC was already on, or no packet was sent.
void wake_cancel_poweroff_suppress(void) {
    poweroff_suppress_until_us = 0;
}

// Report 0x20 identifies the controller before its USB descriptors are selected.
// With wake enabled, serialize both directions of the USB mode switch in wake_task().
bool wake_defer_usb_reconnect(void) {
    controller_initialized = true;
    pending_usb_reconnect = get_config().enable_wake;
    return pending_usb_reconnect;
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
    host_seen = false;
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

    // Resume can leave the host using its old configuration. With wake enabled,
    // only a fresh mount completes a descriptor switch.
    if (!get_config().enable_wake) {
        usb_reconfiguring = false;
#if !ENABLE_SERIAL
        if (!bt_is_connected() && !host_sleep_in_progress()) {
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
    const bool remount = resume_at_us < reconnect_until_us;
    const uint64_t grace_until = resume_at_us + (remount ? WAKE_REMOUNT_GRACE_US : WAKE_BOOT_GRACE_US);
    if (grace_until > boot_grace_until_us) boot_grace_until_us = grace_until;
    // The host is up, so the grace above takes over from the WoL window. Leaving that one
    // armed would keep the controller on if the PC is shut down again within minutes.
    poweroff_suppress_until_us = 0;
    reconnect_until_us = 0;   // reconnect finished re-enumerating; end the grace early
    reconnect_retries = 0;

#if !ENABLE_SERIAL
    if (!get_config().enable_wake && !bt_is_connected() && !host_sleep_in_progress()) {
        tud_disconnect();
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
    controller_connected_at_us = 0;
    controller_initialized = false;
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
    track_host_sof(now);

    // Commit the deferred controller disconnect once we have stayed suspended past the debounce
    // window (a genuine host sleep/shutdown). Runs regardless of enable_wake -- it is a
    // battery-save, not part of the wake-UP path. A transient hub suspend will already have
    // been cancelled by tud_resume_cb / tud_mount_cb before this fires. During a WoL boot or
    // the boot grace it stays pending, and fires once the window ends with the host still down.
    if (suspend_at_us != 0 && host_suspended &&
        now >= poweroff_suppress_until_us && now >= boot_grace_until_us &&
        now - suspend_at_us >= WAKE_DISCONNECT_DEBOUNCE_US) {
        bt_disconnect();
        suspend_at_us = 0;
        WAKE_DBG("suspend debounce elapsed -> bt_disconnect()");
    }

    // A shutdown does not always end in a suspend event: if the port is reset on the way
    // down, TinyUSB considers the device unconfigured and drops the suspend that follows.
    // The host going silent for the same debounce time means the same thing.
    if (host_seen && bt_is_connected() && now - last_sof_us >= WAKE_DISCONNECT_DEBOUNCE_US &&
        now >= poweroff_suppress_until_us && now >= boot_grace_until_us) {
        bt_disconnect();
        host_seen = false;
        WAKE_DBG("host silent -> bt_disconnect()");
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
    if (host_suspended || tud_suspended() || wake_keyboard_busy() || host_sleep_in_progress() ||
        (resume_at_us != 0 && now - resume_at_us < WAKE_RECONNECT_SETTLE_US)) return;

    // A resume can leave the full controller visible even after Bluetooth drops.
    // Wait for the same settle window and mount confirmation in both directions.
    const bool keyboard_only = !bt_is_connected();
    // Give report 0x20 time to identify DualSense Edge, but keep the USB
    // recovery path available if Bluetooth drops the feature response.
    if (!keyboard_only && !controller_initialized &&
        now - controller_connected_at_us < WAKE_CONTROLLER_INIT_TIMEOUT_US) return;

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
        pending_usb_reconnect = false;
        WAKE_DBG("executing usb_reconnect(keyboard_only=%d, retry=%d)",
                 (int)keyboard_only, (int)reconnect_retries);
        usb_reconnect(keyboard_only);
    }
#endif
}

#endif // ENABLE_WAKE_HID
