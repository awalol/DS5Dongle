//
// Created by awalol on 2026/4/30.
//

#ifndef DS5_BRIDGE_WAKE_H
#define DS5_BRIDGE_WAKE_H

#include <cstdint>

#ifdef ENABLE_WAKE_HID
void wake_init(void);
void wake_on_bt_connect(void);
void wake_on_bt_input(const uint8_t *hid_input, uint16_t len);
void wake_on_bt_disconnect(void);
void wake_task(void);
// True while the wake sequence owns the shared keyboard endpoint.
bool wake_keyboard_busy();
void wake_note_usb_reconnect(void);
bool wake_defer_usb_reconnect(void);
// True while a USB host is sending start-of-frame packets.
bool usb_host_alive(void);
// True while the device is attached to the bus (pull-up on).
bool usb_attached(void);
// Defer the sustained-suspend controller disconnect for 'duration_us' while a PC
// woken by Wake-on-LAN boots.
void wake_suppress_poweroff(uint64_t duration_us);
// End that deferral early: the PC was already on, or no magic packet was sent.
void wake_cancel_poweroff_suppress(void);
#else
static inline void wake_init(void) {}
static inline void wake_on_bt_connect(void) {}
static inline void wake_on_bt_input(const uint8_t *, uint16_t) {}
static inline void wake_on_bt_disconnect(void) {}
static inline void wake_task(void) {}
static inline bool wake_keyboard_busy() { return false; }
static inline void wake_note_usb_reconnect(void) {}
static inline bool wake_defer_usb_reconnect(void) { return false; }
static inline bool usb_host_alive(void) { return true; }
static inline bool usb_attached(void) { return true; }
static inline void wake_suppress_poweroff(uint64_t) {}
static inline void wake_cancel_poweroff_suppress(void) {}
#endif

#endif //DS5_BRIDGE_WAKE_H
