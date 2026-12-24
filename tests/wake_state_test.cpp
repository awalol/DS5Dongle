#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "platform.h"
#include "wake.h"

extern "C" void tud_suspend_cb(bool remote_wakeup_en);
extern "C" void tud_resume_cb();
extern "C" void tud_mount_cb();

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        std::exit(1); \
    } \
} while (false)

void usb_reconnect(bool keyboard_only) {
    wake_note_usb_reconnect();
    usb_keyboard_only = keyboard_only;
    usb_sleep_mode = false;
    usb_reconfiguring = true;
    reconnects.push_back(keyboard_only);
}

static void tick(uint64_t elapsed = 0) {
    now += elapsed;
    wake_task();
}

static void resume() {
    suspended = false;
    tud_resume_cb();
}

static void connect_controller() {
    bt_connected = true;
    wake_on_bt_connect();
}

static void controller_initialized() {
    if (!wake_defer_usb_reconnect()) usb_reconnect(false);
}

static void suspend_and_press_ps() {
    suspended = true;
    tud_suspend_cb(true);
    connect_controller();
    controller_initialized();
    tick();
    CHECK(reconnects.empty());
    resume();
}

static void ps_wake() {
    suspend_and_press_ps();
    tick(150000);
    tick(80000);
    tick(200000);
    tick(80000);
    tick(200000);
    CHECK((keys == std::vector<uint8_t>{0x68, 0, 0x68, 0}));
    CHECK(reconnects.empty());
    tick(1290000);
    CHECK((reconnects == std::vector<bool>{false}));
    tud_mount_cb();
    tick(4000000);
    CHECK(reconnects.size() == 1);
}

static void wake_report_rejected() {
    accept_reports = false;
    suspend_and_press_ps();
    tick(150000);
    tick(1850000);
    CHECK((reconnects == std::vector<bool>{false}));
}

static void ghost_controller() {
    // The full controller was enumerated when Windows entered standby. Bluetooth
    // disconnected during standby, while the dongle retained USB power.
    usb_keyboard_only = false;
    suspended = true;
    tud_suspend_cb(true);
    wake_on_bt_disconnect();
    tick();
    CHECK(reconnects.empty());
    resume();
    CHECK(reconnects.empty());
    tick(1999999);
    CHECK(reconnects.empty());
    tick(1);
    CHECK((reconnects == std::vector<bool>{true}));
    // The host misses the detach and resumes its old USB configuration.
    resume();
    CHECK(usb_reconfiguring);
    tick(2000000);
    CHECK((reconnects == std::vector<bool>{true, true}));
    tud_mount_cb();
    tick(4000000);
    CHECK(reconnects.size() == 2);
}

static void retry_wake_keyboard() {
    usb_keyboard_only = false;
    resume();
    tick(2000000);
    CHECK((reconnects == std::vector<bool>{true}));
    tick(2000000);
    CHECK((reconnects == std::vector<bool>{true, true}));
}

static void retry_full_controller() {
    connect_controller();
    controller_initialized();
    tick();
    CHECK((reconnects == std::vector<bool>{false}));
    resume();
    CHECK(usb_reconfiguring);
    tick(2000000);
    tick(2000000);
    tick(2000000);
    CHECK((reconnects == std::vector<bool>{false, false, false}));
}

static void wait_for_controller_type() {
    connect_controller();
    tick();
    CHECK(reconnects.empty());
    controller_initialized();
    tick();
    CHECK((reconnects == std::vector<bool>{false}));
}

static void missing_controller_type() {
    connect_controller();
    tick(1999999);
    CHECK(reconnects.empty());
    tick(1);
    CHECK((reconnects == std::vector<bool>{false}));
}

static void suspend_before_connect(bool enable_wake) {
    config.enable_wake = enable_wake;
    suspended = true;
    tud_suspend_cb(true);
    connect_controller();
    tick(4000000);
    CHECK(bt_connected);
}

static void connected_suspend(bool enable_wake) {
    config.enable_wake = enable_wake;
    tick(10000000);
    connect_controller();
    suspended = true;
    tud_suspend_cb(true);
    tick(6999999);
    CHECK(bt_connected);
    tick(1);
    CHECK(!bt_connected);
}

// Controller connects to a powered-off PC and Wake-on-LAN is attempted.
static void connect_for_wol() {
    config.enable_wake = false;
    suspended = true;
    tud_suspend_cb(true);
    connect_controller();
    wake_suppress_poweroff(180000000);
}

static void wol_boot_keeps_controller() {
    connect_for_wol();
    tick(100000000);
    CHECK(bt_connected);
    resume();
    tick(300000000);
    CHECK(bt_connected);
}

static void wol_host_stays_down() {
    connect_for_wol();
    tick(179999999);
    CHECK(bt_connected);
    tick(1);
    CHECK(!bt_connected);
}

static void wol_failed() {
    connect_for_wol();
    tick(60000000);
    CHECK(bt_connected);
    wake_cancel_poweroff_suppress();
    tick();
    CHECK(!bt_connected);
}

#ifdef ENABLE_WOL
constexpr uint64_t kDebounceUs = 3000000;
#else
constexpr uint64_t kDebounceUs = 7000000;
#endif

// PC running: one start-of-frame per millisecond.
static void run_host(unsigned ms) {
    for (unsigned i = 0; i < ms; ++i) {
        usb_regs.sof_rd = (usb_regs.sof_rd + 1) & 0x7ff;
        tick(1000);
    }
}

// The port is reset on the way down, so TinyUSB never reports a suspend.
static void shutdown_with_reset() {
    config.enable_wake = false;
    connect_controller();
    controller_initialized();
    tud_mount_cb();
    run_host(40000);
    CHECK(usb_host_alive());
    tick(kDebounceUs - 2000);
    CHECK(!usb_host_alive() && bt_connected);
    tick(3000);
    CHECK(!bt_connected);
}

// Controller switched on with the PC running; it enumerates after the WoL window.
static void shutdown_after_false_wol() {
    config.enable_wake = false;
    connect_controller();
    controller_initialized();
    wake_suppress_poweroff(180000000);
    tick(4500000);
    tud_mount_cb();
    run_host(40000);
    suspended = true;
    tud_suspend_cb(true);
    tick(kDebounceUs);
    CHECK(!bt_connected);
}

// PC off all along: silence alone must not drop a controller that just connected.
static void host_never_seen() {
    config.enable_wake = false;
    connect_controller();
    tick(60000000);
    CHECK(bt_connected);
}

// BIOS enumerates, then the bus stays suspended while the OS loads.
static void boot_grace() {
    config.enable_wake = false;
    connect_controller();
    tud_mount_cb();
    suspended = true;
    tud_suspend_cb(true);
    tick(30000000);
    CHECK(bt_connected);
    tick(60000000);
    CHECK(!bt_connected);
}

static void dock_sleep_mode() {
    usb_sleep_mode = true;
    dock_sleep = true;
    tud_mount_cb();
    tick(2000000);
    CHECK(reconnects.empty());
    dock_sleep = false;
    tick();
    CHECK((reconnects == std::vector<bool>{true}));
    CHECK(!usb_sleep_mode);
}

static void wake_disabled() {
    config.enable_wake = false;
    usb_keyboard_only = false;
    resume();
    CHECK(disconnects == 1);
    CHECK(reconnects.empty());
    connect_controller();
    controller_initialized();
    CHECK((reconnects == std::vector<bool>{false}));
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    wake_init();
    const std::string_view scenario = argv[1];
    if (scenario == "ps_wake") ps_wake();
    else if (scenario == "wake_report_rejected") wake_report_rejected();
    else if (scenario == "ghost_controller") ghost_controller();
    else if (scenario == "retry_wake_keyboard") retry_wake_keyboard();
    else if (scenario == "retry_full_controller") retry_full_controller();
    else if (scenario == "wait_for_controller_type") wait_for_controller_type();
    else if (scenario == "missing_controller_type") missing_controller_type();
    else if (scenario == "preconnect_suspend_wake_off") suspend_before_connect(false);
    else if (scenario == "preconnect_suspend_wake_on") suspend_before_connect(true);
    else if (scenario == "connected_suspend_wake_off") connected_suspend(false);
    else if (scenario == "connected_suspend_wake_on") connected_suspend(true);
    else if (scenario == "dock_sleep") dock_sleep_mode();
    else if (scenario == "wake_disabled") wake_disabled();
    else if (scenario == "wol_boot_keeps_controller") wol_boot_keeps_controller();
    else if (scenario == "wol_host_stays_down") wol_host_stays_down();
    else if (scenario == "wol_failed") wol_failed();
    else if (scenario == "boot_grace") boot_grace();
    else if (scenario == "shutdown_with_reset") shutdown_with_reset();
    else if (scenario == "shutdown_after_false_wol") shutdown_after_false_wol();
    else if (scenario == "host_never_seen") host_never_seen();
    else CHECK(false);
}
