"""Host regression for USB wake and re-enumeration (requires g++ on PATH)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

PLATFORM = r'''#pragma once
#include <cstdint>
#include <vector>
#include "usb.h"

struct Config { bool enable_wake = true; };
inline Config config;
inline Config& get_config() { return config; }

struct critical_section_t {};
inline void critical_section_init(critical_section_t*) {}
inline void critical_section_enter_blocking(critical_section_t*) {}
inline void critical_section_exit(critical_section_t*) {}
inline uint64_t now = 1000;
inline uint64_t time_us_64() { return now; }

inline bool bt_connected = false, suspended = false, dock_sleep = false;
inline bool bt_disconnect() { bt_connected = false; return true; }
inline bool bt_is_connected() { return bt_connected; }
inline bool tud_suspended() { return suspended; }
inline bool tud_remote_wakeup() { return suspended; }
struct UsbRegs { uint32_t sof_rd = 0, sie_ctrl = 0; };
inline UsbRegs usb_regs;
inline UsbRegs* usb_hw = &usb_regs;
#define USB_SOF_RD_COUNT_BITS 0x7ffu
#define USB_SIE_CTRL_PULLUP_EN_BITS 0x10000u
inline void dcd_remote_wakeup(uint8_t) {}
inline bool host_sleep_in_progress() { return dock_sleep; }
inline void button_shortcut_reset() {}
inline void touchpad_mouse_on_usb_mount() {}
inline void touchpad_mouse_on_usb_suspend() {}

inline bool usb_keyboard_only = true, usb_reconfiguring = false, usb_sleep_mode = false;
inline std::vector<bool> reconnects;
inline unsigned disconnects = 0;
inline uint8_t usb_keyboard_instance() { return usb_keyboard_only ? 0 : 1; }
inline void tud_disconnect() { ++disconnects; }

inline bool accept_reports = true;
inline std::vector<uint8_t> keys;
inline bool tud_hid_n_ready(uint8_t) { return !suspended; }
inline bool tud_hid_n_report(uint8_t instance, uint8_t, const void* data, uint16_t) {
    if (!accept_reports) return false;
    if (instance != usb_keyboard_instance()) return false;
    keys.push_back(static_cast<const uint8_t*>(data)[2]);
    return true;
}
'''


class WakeTests(unittest.TestCase):
    def test_firmware(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            for name in ("wake.cpp", "wake.h", "usb.h"):
                shutil.copyfile(ROOT / "src" / name, tmp / name)
            for name in ("bt.h", "button_shortcut.h", "config.h", "device/dcd.h",
                         "hardware/structs/usb.h",
                         "pico/sync.h", "pico/time.h", "touchpad_mouse.h", "tusb.h"):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#include "platform.h"\n')
            (tmp / "platform.h").write_text(PLATFORM)
            exe = tmp / "test.exe"
            subprocess.run([
                "g++", "-std=c++17", "-DENABLE_WAKE_HID", "-I", str(tmp),
                str(tmp / "wake.cpp"), str(ROOT / "tests" / "wake_state_test.cpp"),
                "-o", str(exe),
            ], check=True)
            for scenario in ("ps_wake", "wake_report_rejected", "ghost_controller",
                             "retry_wake_keyboard", "retry_full_controller",
                             "wait_for_controller_type", "missing_controller_type",
                             "preconnect_suspend_wake_off", "preconnect_suspend_wake_on",
                             "connected_suspend_wake_off", "connected_suspend_wake_on",
                             "dock_sleep", "wake_disabled",
                             "wol_boot_keeps_controller", "wol_host_stays_down",
                             "wol_failed", "boot_grace", "shutdown_with_reset",
                             "shutdown_after_false_wol", "host_never_seen"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(exe), scenario], check=True)

            # The Wake-on-LAN build powers the controller off sooner.
            exe = tmp / "test_wol.exe"
            subprocess.run([
                "g++", "-std=c++17", "-DENABLE_WAKE_HID", "-DENABLE_WOL", "-I", str(tmp),
                str(tmp / "wake.cpp"), str(ROOT / "tests" / "wake_state_test.cpp"),
                "-o", str(exe),
            ], check=True)
            for scenario in ("wol_boot_keeps_controller", "boot_grace", "shutdown_with_reset",
                             "shutdown_after_false_wol", "host_never_seen"):
                with self.subTest(build="wol", scenario=scenario):
                    subprocess.run([str(exe), scenario], check=True)


if __name__ == "__main__":
    unittest.main()
