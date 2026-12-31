#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "platform.h"
#include "wake.h"
#include "controller_type.h"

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

static void controller_initialized(bool edge = false) {
    uint8_t packet[65]{0xa3, 0x20};
    packet[23] = edge ? 0x44 : 0x0b;
    bool detected = !edge;
    for (unsigned size = 0; size < sizeof(packet); ++size) {
        CHECK(!decode_controller_type(packet, size, detected));
    }
    packet[1] = 0x22;
    CHECK(!decode_controller_type(packet, sizeof(packet), detected));
    packet[1] = 0x20;
    CHECK(decode_controller_type(packet, sizeof(packet), detected) && detected == edge);
    wake_on_controller_type(detected);
}

static void valid_input() {
    uint8_t input[63]{};
    input[7] = 8;
    wake_on_bt_input(input, sizeof(input));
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
    tick(4000000);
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
    tick(4000000);
    CHECK((reconnects == std::vector<bool>{true, true}));
}

static void retry_full_controller() {
    connect_controller();
    controller_initialized();
    tick();
    CHECK((reconnects == std::vector<bool>{false}));
    resume();
    CHECK(usb_reconfiguring);
    tick(4000000);
    tick(4000000);
    tick(4000000);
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
    valid_input();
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
    tick(2000000);
    CHECK((reconnects == std::vector<bool>{false}));
}

static void missing_wake_off(bool mounted) {
    config.enable_wake = usb_keyboard_only = false;
    is_dse = true; // previous peer was Edge
    connect_controller();
    for (int i = 0; i < 500; ++i) {
        valid_input();
        CHECK(reconnects.empty());
        tick(4000);
    }
    CHECK(model_queries == 3 && !is_dse && keys.empty());
    CHECK((reconnects == std::vector<bool>{false}));
    if (mounted) tud_mount_cb();
    else resume();
    for (int i = 0; i < 4; ++i) tick(4000000);
    CHECK(reconnects.size() == (mounted ? 1u : 3u));
    bt_connected = false;
    wake_on_bt_disconnect();
    tick(4000000);
    CHECK(reconnects.size() == (mounted ? 1u : 3u));
}

static void late_model(bool edge, unsigned mode) {
    config.controller_mode = mode;
    config.enable_wake = usb_keyboard_only = false;
    connect_controller();
    valid_input();
    tick(2000000);
    CHECK(reconnects.size() == 1);
    tud_mount_cb();
    controller_initialized(edge);
    tick(2000000);
    const unsigned count = mode == 2 && edge ? 2 : 1;
    CHECK(reconnects.size() == count);
    if (mode == 2) CHECK(is_dse == edge);
    tud_mount_cb();
    controller_initialized(edge);
    tick(4000000);
    CHECK(reconnects.size() == count);
}

static void no_valid_input() {
    config.enable_wake = usb_keyboard_only = false;
    connect_controller();
    tick(2500000);
    CHECK(reconnects.empty());
    valid_input();
    tick();
    CHECK(reconnects.size() == 1);
}

static void replace_peer() {
    config.enable_wake = usb_keyboard_only = false;
    connect_controller();
    valid_input();
    tick(500000);
    CHECK(model_queries == 1);
    controller_initialized(true);
    tick();
    CHECK(is_dse && reconnects.size() == 1);
    tud_mount_cb();
    bt_connected = false;
    wake_on_bt_disconnect();
    tick(1000000);
    connect_controller();
    tick(2000000);
    CHECK(reconnects.size() == 1); // no reports yet from the replacement
    valid_input();
    tick();
    CHECK(!is_dse && reconnects.size() == 2 && model_queries == 1);
}

static void blocked_model(bool sleep) {
    config.enable_wake = usb_keyboard_only = false;
    dock_sleep = sleep;
    if (!sleep) {
        suspended = true;
        tud_suspend_cb(false);
    }
    connect_controller();
    valid_input();
    tick(3000000);
    CHECK(reconnects.empty() && keys.empty() && model_queries == 0);
    controller_initialized(true);
    tick();
    CHECK(reconnects.empty());
    dock_sleep = false;
    if (!sleep) resume();
    tick(2000000);
    CHECK(is_dse && reconnects.size() == 1 && keys.empty());
}

static void press_ps_on_slow_host(uint64_t resume_us) {
    suspended = true;
    usb_hw->sof_rd.flag = true; // of the last frame before the sleep
    tud_suspend_cb(true);
    connect_controller();
    controller_initialized();
    for (uint64_t t = 0; t < resume_us; t += 50000) tick(50000);
    CHECK(keys.empty());
    CHECK(reconnects.empty());
    resume();
    for (int i = 0; i < 38; i++) tick(50000);
    CHECK((keys == std::vector<uint8_t>{0x68, 0, 0x68, 0}));
    CHECK(reconnects.empty());
    tick(100000);
    CHECK((reconnects == std::vector<bool>{false}));
}

// The host needs longer to wake up than the wake key and the reconnect wait.
static void slow_host() { press_ps_on_slow_host(3000000); }
static void very_slow_host() { press_ps_on_slow_host(8000000); }

static void button_after_suspend() {
    connect_controller();
    suspended = true;
    usb_hw->sof_rd.flag = true;
    tud_suspend_cb(true);
    tick(1000000);
    const uint8_t input[10] = {0, 0, 0, 0, 0, 0, 0, 0x28, 0, 0};
    wake_on_bt_input(input, sizeof(input));
    tick(8000000);
    CHECK(bt_connected);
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
    else if (scenario == "slow_host") slow_host();
    else if (scenario == "very_slow_host") very_slow_host();
    else if (scenario == "button_after_suspend") button_after_suspend();
    else if (scenario == "missing_wake_off") missing_wake_off(true);
    else if (scenario == "missing_mount_wake_off") missing_wake_off(false);
    else if (scenario == "late_edge") late_model(true, 2);
    else if (scenario == "late_dualsense") late_model(false, 2);
    else if (scenario == "forced_ds5") late_model(true, 0);
    else if (scenario == "forced_edge") late_model(false, 1);
    else if (scenario == "no_valid_input") no_valid_input();
    else if (scenario == "replace_peer") replace_peer();
    else if (scenario == "model_during_suspend") blocked_model(false);
    else if (scenario == "model_during_dock") blocked_model(true);
    else CHECK(false);
}
