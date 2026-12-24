"""Host regression for the Wake-on-LAN state machine (requires g++ on PATH)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

PLATFORM = r'''#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

typedef uint64_t absolute_time_t;
constexpr absolute_time_t nil_time = 0;
inline uint64_t now = 1000;
inline absolute_time_t get_absolute_time() { return now; }
inline bool is_nil_time(absolute_time_t t) { return t == 0; }
inline int64_t absolute_time_diff_us(absolute_time_t a, absolute_time_t b) { return (int64_t) (b - a); }
inline absolute_time_t delayed_by_us(absolute_time_t t, uint64_t us) { return t + us; }

inline bool host_running = false, mounted = false, suspended = false;
inline bool tud_mounted() { return mounted; }
inline bool tud_suspended() { return suspended; }
inline bool usb_host_alive() { return host_running; }
inline bool attached = true;
inline bool usb_attached() { return attached; }

inline bool suppress_armed = false;
inline void wake_suppress_poweroff(uint64_t) { suppress_armed = true; }
inline void wake_cancel_poweroff_suppress() { suppress_armed = false; }

#define CYW43_LINK_UP 3
#define CYW43_LINK_NOIP 2
#define CYW43_LINK_NONET (-2)
#define CYW43_LINK_BADAUTH (-3)
#define CYW43_ITF_STA 0
#define CYW43_AUTH_WPA2_AES_PSK 0
struct Cyw43State { int netif[2]; };
inline Cyw43State cyw43_state;
inline int link_status = CYW43_LINK_UP;
inline bool wifi_up = false;
inline int wifi_starts = 0, packets = 0;
inline void cyw43_arch_enable_sta_mode() { wifi_up = true; }
inline void cyw43_arch_disable_sta_mode() { wifi_up = false; }
inline int cyw43_arch_wifi_connect_async(const char*, const char*, int) { ++wifi_starts; return 0; }
inline int cyw43_tcpip_link_status(Cyw43State*, int) { return link_status; }

struct udp_pcb {};
struct pbuf { void* payload; };
struct ip_addr_t {};
typedef int err_t;
#define ERR_OK 0
#define SOF_BROADCAST 0
#define PBUF_TRANSPORT 0
#define PBUF_RAM 0
#define IP4_ADDR(...) ((void) 0)
#define ip_set_option(...) ((void) 0)
inline udp_pcb* udp_new() { static udp_pcb p; return &p; }
inline void udp_remove(udp_pcb*) {}
inline pbuf* pbuf_alloc(int, int, int) { static uint8_t b[102]; static pbuf p{b}; return &p; }
inline void pbuf_free(pbuf*) {}
inline err_t udp_sendto_if(udp_pcb*, pbuf*, ip_addr_t*, int, int*) { ++packets; return wifi_up ? ERR_OK : -1; }
'''

# Test-only values; the MAC is from the locally administered range.
SECRETS = r'''#pragma once
#define WIFI_SSID "test"
#define WIFI_PASS "test"
#define WOL_TARGET_MAC "02:00:00:00:00:01"
#define WOL_PORT 9
'''


class WolTests(unittest.TestCase):
    def test_firmware(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            for name in ("wol.cpp", "wol.h"):
                shutil.copyfile(ROOT / "src" / name, tmp / name)
            for name in ("pico/cyw43_arch.h", "pico/time.h",
                         "tusb.h", "wake.h", "lwip/udp.h", "lwip/ip_addr.h"):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#include "platform.h"\n')
            (tmp / "platform.h").write_text(PLATFORM)
            (tmp / "secrets.h").write_text(SECRETS)
            exe = tmp / "test.exe"
            subprocess.run([
                "g++", "-std=c++17", "-I", str(tmp), str(tmp / "wol.cpp"),
                str(ROOT / "tests" / "wol_state_test.cpp"), "-o", str(exe),
            ], check=True)
            for scenario in ("pc_off_suspended", "pc_off_stale_flags", "pc_on",
                             "pc_on_reenumerating", "wifi_unreachable",
                             "dhcp_never_answers"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(exe), scenario], check=True)


if __name__ == "__main__":
    unittest.main()
