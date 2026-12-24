// Wake-on-LAN gate and state machine, against a simulated USB host and WiFi.
#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "platform.h"
#include "wol.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        std::exit(1); \
    } \
} while (false)

// Advance in 1 ms steps, like the main loop; a running host sends one SOF per step.
static void run_ms(unsigned ms) {
    for (unsigned i = 0; i < ms; ++i) {
        now += 1000;
        if (host_running) usb_regs.sof_rd = (usb_regs.sof_rd + 1) & 0x7ff;
        wol_tick();
    }
}

static void pc_off_suspended() {
    mounted = suspended = true;
    wol_request();
    CHECK(suppress_armed);
    run_ms(10000);
    CHECK(packets == 3);
    CHECK(!wifi_up);
    CHECK(suppress_armed);      // must carry the controller through the boot
    wol_request();              // reconnect during the boot: debounced
    run_ms(10000);
    CHECK(packets == 3);
}

static void pc_off_stale_flags() {
    // Detached while the PC shut down: TinyUSB still says mounted and active.
    mounted = true;
    wol_request();
    run_ms(10000);
    CHECK(packets == 3);
}

static void pc_on() {
    mounted = host_running = true;
    wol_request();
    run_ms(10000);
    CHECK(wifi_starts == 0 && packets == 0);
    CHECK(!suppress_armed);
}

static void pc_on_reenumerating() {
    // Full-controller switch: detached, then the host mounts the device again.
    host_running = false;
    wol_request();
    run_ms(2500);
    host_running = mounted = true;
    run_ms(10000);
    CHECK(wifi_starts == 0 && packets == 0);
}

static void wifi_unreachable() {
    link_status = CYW43_LINK_NONET;
    wol_request();
    run_ms(120000);
    CHECK(wifi_starts == 3 && packets == 0);
    CHECK(!wifi_up && !suppress_armed);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    wol_init();
    const std::string_view scenario = argv[1];
    if (scenario == "pc_off_suspended") pc_off_suspended();
    else if (scenario == "pc_off_stale_flags") pc_off_stale_flags();
    else if (scenario == "pc_on") pc_on();
    else if (scenario == "pc_on_reenumerating") pc_on_reenumerating();
    else if (scenario == "wifi_unreachable") wifi_unreachable();
    else CHECK(false);
}
