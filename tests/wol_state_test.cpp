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

// Advance in 1 ms steps, like the main loop.
static void run_ms(unsigned ms) {
    for (unsigned i = 0; i < ms; ++i) {
        now += 1000;
        wol_tick();
    }
}

static void pc_off_suspended() {
    mounted = suspended = true;
    wol_request();
    CHECK(suppress_armed);
    run_ms(1400);
    CHECK(wifi_starts == 0);
    run_ms(200);                // no start-of-frame while attached: decided early
    CHECK(wifi_starts == 1);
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
    host_running = attached = false;
    wol_request();
    run_ms(2000);
    attached = true;
    run_ms(500);
    host_running = true;
    run_ms(300);
    mounted = true;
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

// Joined but without an address: the broadcast still goes out.
static void dhcp_never_answers() {
    link_status = CYW43_LINK_NOIP;
    wol_request();
    run_ms(5000);
    CHECK(packets == 5);
    run_ms(120000);
    CHECK(packets == 5 && !wifi_up);
    CHECK(suppress_armed);      // the PC is booting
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
    else if (scenario == "dhcp_never_answers") dhcp_never_answers();
    else CHECK(false);
}
