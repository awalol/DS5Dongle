//
// Created by awalol on 2026/3/4.
//

#include <cstdio>
#include <cstring>
#include "bt.h"
#include "acl_packet_policy.h"
#include <queue>
#include <unordered_map>
#include <vector>
#include "audio.h"
#include "btstack_event.h"
#include "btstack_tlv.h"
#include "gap.h"
#include "hci.h"
#include "l2cap.h"
#include "pico/cyw43_arch.h"
#include "utils.h"
#include "bsp/board_api.h"
#include "classic/sdp_server.h"
#include "classic/sdp_client.h"
#include "bluetooth_sdp.h"
#include "config.h"
#include "lightbar.h"
#include "status_gpio.h"
#include "fake_ds5.h"
#include "wake.h"
#include "usb.h"
#include "button_shortcut.h"
#include "hardware/watchdog.h"
#include "pico/util/queue.h"
#include "pico/time.h"
#include "pico/platform.h"
#if ENABLE_BATT_LED
#include "battery_led.h"
#endif
#if PICO_RP2350
#include "hardware/regs/sio.h"
#endif

#define MTU_CONTROL 672
#define MTU_INTERRUPT 672

using std::unordered_map;
using std::vector;
using std::queue;

static void hci_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size);

// BTstack has no definition for HCI_Write_AFH_Channel_Assessment_Mode
static const hci_cmd_t hci_write_afh_channel_assessment_mode = {0x0C49, "1"};
static btstack_timer_source_t afh_timer;
static btstack_timer_source_t step_timer;
static btstack_timer_source_t setup_timer;
static btstack_timer_source_t radio_timer;

static void l2cap_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size);

static btstack_packet_callback_registration_t hci_event_callback_registration, l2cap_event_callback_registration;
static bd_addr_t current_device_addr;
static bd_addr_t found_addr; // the pairing candidate, while device_found is set
static bool device_found = false;
static bool input_seen = false;
static bool new_pair = false; // 只有新匹配的设备才用创建channel，自动重连走的是service
static bool candidate_requires_sdp = false;
static struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t vendor_id_source;
    bool product_id_available;
} sdp_device_id;
bool bt_inquiring = false;

// LED triple-flash confirmation state for clear-all action
static int bt_clear_flash_toggles_remaining = 0;
static uint32_t bt_clear_flash_last_toggle_ms = 0;
// Persistent blacklist of controllers cleared by BOOTSEL hold. Survives
// power-cycles via BTstack TLV flash storage. Blocked at CONNECTION_REQUEST
// so PS-only auto-reconnect fails; the inquiry path is still allowed so
// the user can intentionally re-pair the controller in PS+Share mode, which
// removes that MAC from the blacklist on successful pair.
#define BT_BLACKLIST_TLV_TAG  ((uint32_t) 0x424C434B) // ASCII 'BLCK'
static bd_addr_t bt_cleared_addrs[NVM_NUM_LINK_KEYS];
static int bt_cleared_addrs_count = 0;
// Deferred-persist state: bt_blacklist_remove() sets bt_blacklist_dirty
// instead of writing flash inline (flash_safe_execute() blocks ~50ms with
// interrupts disabled and races with multicore + CYW43 SPI bus, breaking
// pair-completion audio and HID init). The main loop calls
// bt_blacklist_persist_if_dirty() once the connection is stable.
static bool bt_blacklist_dirty = false;
static uint32_t bt_blacklist_dirty_ms = 0;
static hci_con_handle_t acl_handle = HCI_CON_HANDLE_INVALID;
static AclPacketPolicy packet_policy;
static uint16_t hid_control_cid;
static uint16_t hid_interrupt_cid;
static bt_data_callback_t bt_data_callback = nullptr;
static int8_t bt_rssi = 0;
static uint32_t radio_heard_us = 0;
static bool radio_asked = false;
unordered_map<uint8_t, vector<uint8_t> > feature_data;
// Bumped every time a feature report arrives on the HID control channel.
// Used as a lightweight "response arrived" signal by get_feature_data_live().
static volatile uint32_t feature_rx_epoch[256];
queue_t send_fifo;

struct send_element {
    uint8_t data[672];
    size_t len;
};

absolute_time_t inactive_time = 0; // 手柄长时间静默

const uint8_t state_init_data[66] = {
    0xa2, 0x31, 0x01,
    0x7f, 0x7d, 0x7f, 0x7e, 0x00, 0x00, 0xa7,
    0x08, 0x00, 0x00, 0x00, 0x52, 0x43, 0x30, 0x41,
    0x01, 0x00, 0x0e, 0x00, 0xef, 0xff, 0x03, 0x03,
    0x7b, 0x1b, 0x18, 0xf0, 0xcc, 0x9c, 0x60, 0x00,
    0xfc, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
    0x00, 0x00, 0x09, 0x09, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xa7, 0xad, 0x60, 0x00, 0x29, 0x18, 0x00,
    0x53, 0x9f, 0x28, 0x35, 0xa5, 0xa8, 0x0c, 0x8b
};

void bt_register_data_callback(bt_data_callback_t callback) {
    bt_data_callback = callback;
}

void bt_send_packet(uint8_t *data, uint16_t len) {
    if (hid_interrupt_cid != 0) {
        l2cap_send(hid_interrupt_cid, data, len);
    }
}

void bt_send_control(uint8_t *data, uint16_t len) {
    if (hid_control_cid != 0) {
        l2cap_send(hid_control_cid, data, len);
    }
}

bool bt_disconnect() {
    if (acl_handle == HCI_CON_HANDLE_INVALID) {
        return false;
    }

    // Queue ACL disconnect through GAP so BTstack deduplicates concurrent
    // requests and drops no-ops when the link is already tearing down.
    printf("[HCI] Disconnect requested handle=0x%04X\n", acl_handle);
    return gap_disconnect(acl_handle) == ERROR_CODE_SUCCESS;
}

bool bt_is_connected() {
    return hid_interrupt_cid != 0;
}

// HCI Change Connection Packet Type (Core Vol 4 E, 7.1.14). EDR
// bits are inverted. Permit DM1, DH1, 2-DH1 and 3-DH1.
static constexpr uint16_t ONE_SLOT_MASK =
    ACL_PACKET_TYPES_DM1 | ACL_PACKET_TYPES_DH1 |
    ACL_PACKET_TYPES_2DH3 | ACL_PACKET_TYPES_3DH3 |
    ACL_PACKET_TYPES_2DH5 | ACL_PACKET_TYPES_3DH5;
static_assert(ONE_SLOT_MASK == 0x3318);

void bt_packet_type_task() {
    if (!input_seen || !bt_is_connected() || acl_handle == HCI_CON_HANDLE_INVALID) return;
    const uint64_t now = time_us_64();
    const auto change = packet_policy.change(now, get_config().polling_rate_mode == 3);
    if (change == AclPacketPolicy::NONE || !hci_can_send_command_packet_now()) return;

    const uint16_t mask = change == AclPacketPolicy::ONE_SLOT ? ONE_SLOT_MASK : hci_usable_acl_packet_types();
    const uint8_t status = hci_send_cmd(&hci_change_connection_packet_type, acl_handle, mask);
    packet_policy.requested(now, change);
    if (status != ERROR_CODE_SUCCESS) {
        packet_policy.completed();
        printf("[HCI] Cannot change ACL packet types: 0x%02X\n", status);
    }
}

static inline void radio_heard() {
    radio_heard_us = time_us_32();
    radio_asked = false;
}

// Reboots once the radio chip has been silent for 10 s: the main loop runs on without it and
// feeds the watchdog. Silence is normal without a controller, so after 5 s the chip is asked
// for its version, which a working one answers within milliseconds.
static void radio_check(btstack_timer_source_t *ts) {
    const uint32_t silent_us = time_us_32() - radio_heard_us;
    if (silent_us >= 10'000'000) {
        printf("[BT] The radio chip does not answer, rebooting\n");
        watchdog_reboot(0, 0, 0);
        while (true) {
            tight_loop_contents();
        }
    }
    if (silent_us >= 5'000'000 && !radio_asked) {
        radio_asked = hci_send_cmd(&hci_read_local_version_information) == ERROR_CODE_SUCCESS;
    }
    btstack_run_loop_set_timer(ts, 250);
    btstack_run_loop_add_timer(ts);
}

void bt_get_signal_strength(int8_t *rssi) {
    // gap_read_rssi() completes asynchronously, so this function can only
    // return the last cached RSSI value. Trigger a refresh afterwards so a
    // subsequent call can observe the updated value once the RSSI event arrives.
    if (rssi != nullptr) {
        *rssi = bt_rssi;
    }
    if (acl_handle != HCI_CON_HANDLE_INVALID) {
        gap_read_rssi(acl_handle);
    }
}

void bt_l2cap_init() {
    l2cap_event_callback_registration.callback = &l2cap_packet_handler;
    l2cap_add_event_handler(&l2cap_event_callback_registration);
    // 修复重连后自动断开的关键点
    sdp_init();
    l2cap_register_service(l2cap_packet_handler, PSM_HID_CONTROL, MTU_CONTROL, LEVEL_2);
    l2cap_register_service(l2cap_packet_handler, PSM_HID_INTERRUPT, MTU_INTERRUPT, LEVEL_2);

    l2cap_init();
}

int bt_init() {
    queue_init(&send_fifo, sizeof(send_element), 10);

    bt_l2cap_init();

    // SSP (Secure Simple Pairing)
    gap_ssp_set_enable(true);
    gap_secure_connections_enable(true);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_DISPLAY_YES_NO);
    gap_ssp_set_authentication_requirement(SSP_IO_AUTHREQ_MITM_PROTECTION_NOT_REQUIRED_GENERAL_BONDING);

    gap_connectable_control(1);
    gap_discoverable_control(1);

    hci_event_callback_registration.callback = &hci_packet_handler;
    hci_add_event_handler(&hci_event_callback_registration);

    // Ask the controller for inquiry results with RSSI + Extended Inquiry
    // Response so each result carries the remote device name. Must be set
    // before the stack is powered on (the HCI init sequence writes it).
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);

    hci_power_control(HCI_POWER_ON);

    radio_heard();
    btstack_run_loop_set_timer_handler(&radio_timer, radio_check);
    btstack_run_loop_set_timer(&radio_timer, 250);
    btstack_run_loop_add_timer(&radio_timer);
    return 0;
}

/*int main() {
    stdio_init_all();

    /*while (!stdio_usb_connected()) {
        sleep_ms(100);
    }
    printf("USB Serial connected!\n");#1#

    bt_init();

    while (1) {
        sleep_ms(10);
    }
}*/

// Persist the current bt_cleared_addrs[] blacklist to BTstack TLV flash.
// Empty list -> delete the tag. Called whenever the list changes.
static void bt_blacklist_persist() {
    const btstack_tlv_t *tlv = NULL;
    void *tlv_ctx = NULL;
    btstack_tlv_get_instance(&tlv, &tlv_ctx);
    if (!tlv) {
        printf("[BLACKLIST] No TLV instance available, not persisting\n");
        return;
    }
    if (bt_cleared_addrs_count == 0) {
        tlv->delete_tag(tlv_ctx, BT_BLACKLIST_TLV_TAG);
        printf("[BLACKLIST] Empty, deleted from flash\n");
    } else {
        const uint32_t bytes = bt_cleared_addrs_count * (uint32_t) sizeof(bd_addr_t);
        int rc = tlv->store_tag(tlv_ctx, BT_BLACKLIST_TLV_TAG,
                                (const uint8_t *) bt_cleared_addrs, bytes);
        printf("[BLACKLIST] Persisted %d entries (%lu bytes) to flash, rc=%d\n",
               bt_cleared_addrs_count, bytes, rc);
    }
}

// Load the blacklist from BTstack TLV flash into bt_cleared_addrs[].
// Called once after BTstack reaches HCI_STATE_WORKING.
static void bt_blacklist_load() {
    const btstack_tlv_t *tlv = NULL;
    void *tlv_ctx = NULL;
    btstack_tlv_get_instance(&tlv, &tlv_ctx);
    if (!tlv) {
        bt_cleared_addrs_count = 0;
        return;
    }
    int len = tlv->get_tag(tlv_ctx, BT_BLACKLIST_TLV_TAG,
                           (uint8_t *) bt_cleared_addrs, sizeof(bt_cleared_addrs));
    if (len > 0 && (len % (int) sizeof(bd_addr_t)) == 0) {
        bt_cleared_addrs_count = len / (int) sizeof(bd_addr_t);
        if (bt_cleared_addrs_count > NVM_NUM_LINK_KEYS) {
            bt_cleared_addrs_count = NVM_NUM_LINK_KEYS;
        }
        printf("[BLACKLIST] Loaded %d entries from flash:\n", bt_cleared_addrs_count);
        for (int i = 0; i < bt_cleared_addrs_count; i++) {
            printf("[BLACKLIST]   %s\n", bd_addr_to_str(bt_cleared_addrs[i]));
        }
    } else {
        bt_cleared_addrs_count = 0;
        printf("[BLACKLIST] No persisted entries\n");
    }
}

// Check whether the given address is currently blacklisted.
static bool bt_blacklist_contains(bd_addr_t addr) {
    for (int i = 0; i < bt_cleared_addrs_count; i++) {
        if (bd_addr_cmp(addr, bt_cleared_addrs[i]) == 0) return true;
    }
    return false;
}

// Add an address to the blacklist if not already present (de-duped, capped at
// NVM_NUM_LINK_KEYS). The BOOTSEL-hold clear uses this so repeated holds
// accumulate rather than rebuild (see bt_bootsel_hold_action()).
static void bt_blacklist_add_unique(bd_addr_t addr) {
    if (bt_cleared_addrs_count >= NVM_NUM_LINK_KEYS) return;
    for (int i = 0; i < bt_cleared_addrs_count; i++) {
        if (bd_addr_cmp(addr, bt_cleared_addrs[i]) == 0) return; // already listed
    }
    bd_addr_copy(bt_cleared_addrs[bt_cleared_addrs_count++], addr);
    printf("[BLACKLIST] Added %s\n", bd_addr_to_str(addr));
}

// Remove the given address from the blacklist (if present). Defers the
// flash persist to the main loop via bt_blacklist_dirty so the L2CAP HID
// open hot path stays fast (audio + HID init must not block on flash).
static void bt_blacklist_remove(bd_addr_t addr) {
    for (int i = 0; i < bt_cleared_addrs_count; i++) {
        if (bd_addr_cmp(addr, bt_cleared_addrs[i]) == 0) {
            // Shift remaining entries down
            for (int j = i; j < bt_cleared_addrs_count - 1; j++) {
                bd_addr_copy(bt_cleared_addrs[j], bt_cleared_addrs[j + 1]);
            }
            bt_cleared_addrs_count--;
            printf("[BLACKLIST] Removed %s on successful pair, %d remaining (persist deferred)\n",
                   bd_addr_to_str(addr), bt_cleared_addrs_count);
            bt_blacklist_dirty = true;
            bt_blacklist_dirty_ms = to_ms_since_boot(get_absolute_time());
            return;
        }
    }
}

// Called from the main loop. If the blacklist has been modified in RAM
// (by bt_blacklist_remove()) and a settle window has passed since the last
// modification, persist it to flash. The settle window ensures we never
// take the flash blackout while the controller is still negotiating its
// initial HID/audio state right after pair completion.
void bt_blacklist_persist_if_dirty() {
    if (!bt_blacklist_dirty) return;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - bt_blacklist_dirty_ms < 5000) return;
    bt_blacklist_dirty = false;
    printf("[BLACKLIST] Settle window elapsed, persisting deferred change\n");
    bt_blacklist_persist();
}

// BOOTSEL click action: trigger a fresh inquiry to pair another controller.
// If currently connected, disconnect (which triggers inquiry restart via the
// disconnect handler) - link key is preserved so the disconnected controller
// can still reconnect later.
void bt_bootsel_click_action() {
    printf("[BT] BOOTSEL click - fresh inquiry\n");
    if (hid_interrupt_cid != 0) {
        bt_disconnect();
    } else {
        gap_inquiry_start(30);
        bt_inquiring = true;
    }
}

// BOOTSEL hold action: disconnect current controller and delete all link keys.
// Snapshots the cleared addresses (from stored keys and the currently-connected
// MAC) into the persistent blacklist so PS-only auto-reconnect is blocked even
// across power-cycles. The MAC is removed from the blacklist when the user
// explicitly re-pairs the controller (in PS+Share mode) and L2CAP HID opens.
// Triggers a six-flash LED confirmation via bt_inquiring_led().
void bt_bootsel_hold_action() {
    printf("[BT] BOOTSEL held - clearing all pairings\n");

    // Additive + de-duped: merge the currently-stored controllers into the
    // EXISTING blacklist. Do NOT reset the list first -- on a second hold no link
    // keys remain, so a rebuild would produce an empty list, and
    // bt_blacklist_persist() delete_tag's an empty list, silently un-blacklisting
    // the controller that was just cleared.
    btstack_link_key_iterator_t it;
    if (gap_link_key_iterator_init(&it)) {
        bd_addr_t addr;
        link_key_t key;
        link_key_type_t type;
        while (gap_link_key_iterator_get_next(&it, addr, key, &type)) {
            bt_blacklist_add_unique(addr);
        }
        gap_link_key_iterator_done(&it);
    }

    // Belt + suspenders: if connected, blacklist the live controller's MAC too
    // (its key may not be persisted yet), then drop the link.
    if (hid_interrupt_cid != 0) {
        bt_blacklist_add_unique(current_device_addr);
        bt_disconnect();
    }
    gap_delete_all_link_keys();
    bt_blacklist_persist();
    printf("[BT] All link keys deleted; %d MAC(s) blacklisted persistently\n",
           bt_cleared_addrs_count);

    bt_clear_flash_toggles_remaining = 12;
    bt_clear_flash_last_toggle_ms = to_ms_since_boot(get_absolute_time());
}

void bt_inquiring_led() {
    // BOOTSEL clear-confirmation triple-flash takes priority over inquiry blink
    if (bt_clear_flash_toggles_remaining > 0) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (now - bt_clear_flash_last_toggle_ms >= 100) {
            bt_clear_flash_last_toggle_ms = now;
            bt_clear_flash_toggles_remaining--;
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, (bt_clear_flash_toggles_remaining % 2) == 1);
        }
        return;
    }

    if (hid_interrupt_cid != 0) {
        return;
    }
    static bool led_status = false;
    if (!bt_inquiring) {
        if (led_status) {
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
        }
        return;
    }
    static auto last_time = time_us_32();
    if (time_us_32() - last_time > 200 * 1000) {
        last_time = time_us_32();
        led_status = !led_status;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, led_status);
    }
}

// Returns true when the advertised device name starts with "DualSense"
// (covers both "DualSense Wireless Controller" and "DualSense Edge Wireless
// Controller"). The name comes from the EIR payload and is not NUL-terminated.
static bool inquiry_name_is_dualsense(const uint8_t *name, uint8_t name_len) {
    static const char prefix[] = "DualSense";
    const uint8_t prefix_len = sizeof(prefix) - 1;
    return name_len >= prefix_len && memcmp(name, prefix, prefix_len) == 0;
}

static bool inquiry_name_is_wireless_controller(const uint8_t *name, uint8_t name_len) {
    static const char name_prefix[] = "Wireless Controller";
    const uint8_t prefix_len = sizeof(name_prefix) - 1;
    return name_len >= prefix_len && memcmp(name, name_prefix, prefix_len) == 0;
}

static bool class_of_device_is_peripheral(uint32_t cod) {
    return (cod & 0x00001f00) == 0x00000500;
}

// Major class Peripheral + minor Gamepad (DualSense advertises CoD 0x002508).
// Used to accept controllers in the multi-slot pairing mode (PS + action
// button) whatever name they advertise; identity is then checked via SDP.
static bool class_of_device_is_gamepad(uint32_t cod) {
    return (cod & 0x00001ffc) == 0x00000508;
}

static void request_authentication(btstack_timer_source_t *ts);

static void sdp_device_id_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void) channel;
    (void) size;

    if (packet_type != HCI_EVENT_PACKET) return;

    switch (hci_event_packet_get_type(packet)) {
        case SDP_EVENT_QUERY_ATTRIBUTE_VALUE: {
            const uint16_t attribute_id = sdp_event_query_attribute_byte_get_attribute_id(packet);
            const uint16_t attribute_length = sdp_event_query_attribute_byte_get_attribute_length(packet);
            const uint16_t data_offset = sdp_event_query_attribute_byte_get_data_offset(packet);
            const uint8_t value = sdp_event_query_attribute_byte_get_data(packet);
            if (attribute_length != 3 || data_offset >= 3) break;
            if (data_offset == 0) {
                if (value != 0x09) break;
                if (attribute_id == 0x0201) {
                    sdp_device_id.vendor_id = 0;
                } else if (attribute_id == 0x0202) {
                    sdp_device_id.product_id = 0;
                    sdp_device_id.product_id_available = false;
                } else if (attribute_id == 0x0205) {
                    sdp_device_id.vendor_id_source = 0;
                }
                break;
            }

            const uint16_t part = data_offset == 1 ? static_cast<uint16_t>(value) << 8 : value;
            if (attribute_id == 0x0201) {
                sdp_device_id.vendor_id |= part;
            } else if (attribute_id == 0x0202) {
                sdp_device_id.product_id |= part;
                if (data_offset == 2) sdp_device_id.product_id_available = true;
            } else if (attribute_id == 0x0205) {
                sdp_device_id.vendor_id_source |= part;
            }
            break;
        }
        case SDP_EVENT_QUERY_COMPLETE: {
            const uint8_t status = sdp_event_query_complete_get_status(packet);
            const bool is_dualsense =
                status == ERROR_CODE_SUCCESS &&
                sdp_device_id.product_id_available &&
                sdp_device_id.vendor_id_source == DEVICE_ID_VENDOR_ID_SOURCE_USB &&
                sdp_device_id.vendor_id == 0x054c &&
                (sdp_device_id.product_id == 0x0ce6 ||   // DualSense
                 sdp_device_id.product_id == 0x0df2);    // DualSense Edge
            printf("[SDP] Device ID result status=0x%02X vendor=0x%04X product=0x%04X source=0x%04X\n",
                   status, sdp_device_id.vendor_id, sdp_device_id.product_id, sdp_device_id.vendor_id_source);
            candidate_requires_sdp = false;
            if (acl_handle == HCI_CON_HANDLE_INVALID || !new_pair) break;
            if (is_dualsense) {
                printf("[SDP] DualSense identified, request authentication\n");
                request_authentication(&step_timer);
            } else {
                printf("[SDP] Device ID did not match DualSense, disconnect\n");
                hci_send_cmd(&hci_disconnect, acl_handle, 0x05);
            }
            break;
        }
    }
}

static void run_after(btstack_timer_source_t *ts, uint32_t ms, void (*handler)(btstack_timer_source_t *)) {
    btstack_run_loop_remove_timer(ts);
    btstack_run_loop_set_timer_handler(ts, handler);
    btstack_run_loop_set_timer(ts, ms);
    btstack_run_loop_add_timer(ts);
}

// With AFH channel assessment on, the CYW43 leaves the link for ~25 ms every 4 s.
static void afh_assessment_off(btstack_timer_source_t *ts) {
    if (hci_send_cmd(&hci_write_afh_channel_assessment_mode, 0) == ERROR_CODE_SUCCESS) return;
    // another HCI command is in flight
    run_after(ts, 50, afh_assessment_off);
}

// BTstack refuses a command while another one is in flight, so these steps try again.
static void connect_found_controller(btstack_timer_source_t *ts) {
    if (!device_found || acl_handle != HCI_CON_HANDLE_INVALID) return;
    const uint8_t status = hci_send_cmd(&hci_create_connection, found_addr,
                                        hci_usable_acl_packet_types(), 0, 0, 0, 1);
    if (status == ERROR_CODE_COMMAND_DISALLOWED) run_after(ts, 10, connect_found_controller);
}

static void request_authentication(btstack_timer_source_t *ts) {
    if (acl_handle == HCI_CON_HANDLE_INVALID) return;
    const uint8_t status = hci_send_cmd(&hci_authentication_requested, acl_handle);
    if (status == ERROR_CODE_COMMAND_DISALLOWED) run_after(ts, 10, request_authentication);
}

// There is room for one controller, so a connection that hangs would lock everyone out.
static void setup_timed_out(btstack_timer_source_t *ts) {
    (void) ts;
    printf("[HCI] No input from the controller, disconnecting\n");
    bt_disconnect();
}

static void handle_link_event(uint8_t event_type, uint8_t *packet, uint16_t size);

static void __not_in_flash_func(hci_packet_handler)(uint8_t packet_type, uint16_t channel, uint8_t *packet,
                                                    uint16_t size) {
    (void) channel;

    const uint8_t event_type = hci_event_packet_get_type(packet);
    // BTstack's own events do not show that the chip works.
    if (event_type < BTSTACK_EVENT_FIRST || event_type == HCI_EVENT_VENDOR_SPECIFIC) radio_heard();

    // The two steady-state output events need only the bookkeeping above.
    if (event_type == HCI_EVENT_NUMBER_OF_COMPLETED_PACKETS ||
        event_type == HCI_EVENT_TRANSPORT_PACKET_SENT) return;
    handle_link_event(event_type, packet, size);
}

// Keep inquiry, pairing, link changes and command replies in flash even at -O3.
static __noinline void handle_link_event(uint8_t event_type, uint8_t *packet, uint16_t size) {
    switch (event_type) {
        case BTSTACK_EVENT_STATE: {
            const uint8_t state = btstack_event_state_get_state(packet);
            printf("[BT] State: %u\n", state);
            if (state == HCI_STATE_WORKING) {
                gap_set_page_scan_activity(0x0012, 0x0012); // 11.25ms
                gap_set_page_scan_type(PAGE_SCAN_MODE_INTERLACED);
                printf("[BT] Stack ready, start inquiry\n");
                bt_blacklist_load();
                gap_inquiry_start(30);
                bt_inquiring = true;
                btstack_run_loop_remove_timer(&afh_timer);
                afh_assessment_off(&afh_timer);
            }
            break;
        }
        // BTstack's GAP layer parses the Extended Inquiry Response (EIR) of
        // every inquiry response and republishes it as GAP_EVENT_INQUIRY_RESULT
        // with the advertised device name attached (BTstack also still forwards
        // the raw HCI event, but only this event carries the name). Only a
        // DualSense names are accepted directly. Generic controller names
        // require a peripheral CoD and are verified through the SDP Device ID.
        case GAP_EVENT_INQUIRY_RESULT: {
            if (device_found) break; // already latched a target, keep first match

            bd_addr_t addr;
            gap_event_inquiry_result_get_bd_addr(packet, addr);
            const uint8_t name_len = gap_event_inquiry_result_get_name_len(packet);
            const uint8_t *name = gap_event_inquiry_result_get_name(packet);
            const uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);

            // Without an EIR name the device cannot be identified, so skip it
            // rather than connecting to something that might not be a DS5.
            if (!gap_event_inquiry_result_get_name_available(packet) || name_len == 0) {
                printf("[HCI] Inquiry result %s: no name in EIR, skip\n", bd_addr_to_str(addr));
                break;
            }

            printf("[HCI] Inquiry result %s name=\"%.*s\"\n",
                   bd_addr_to_str(addr), (int) name_len, reinterpret_cast<const char *>(name));

            // Blacklisted MACs are NOT filtered here so the user can intentionally
            // re-pair them in PS+Share mode (dongle-initiated path). PS-only
            // (controller-initiated) is blocked at CONNECTION_REQUEST.
            const bool is_dualsense_name = inquiry_name_is_dualsense(name, name_len);
            const bool is_generic_controller =
                (inquiry_name_is_wireless_controller(name, name_len) && class_of_device_is_peripheral(cod)) ||
                (!is_dualsense_name && class_of_device_is_gamepad(cod));
            if (!is_dualsense_name && !is_generic_controller) {
                break;
            }

            candidate_requires_sdp = is_generic_controller;
            printf("[HCI] %s candidate found: %s cod=0x%06x\n",
                   is_generic_controller ? "Wireless Controller" : "DualSense",
                   bd_addr_to_str(addr), (unsigned int) cod);
            bd_addr_copy(found_addr, addr);
            device_found = true;
            gap_inquiry_stop();
            break;
        }
        case GAP_EVENT_INQUIRY_COMPLETE:
        case HCI_EVENT_INQUIRY_COMPLETE: {
            printf("[HCI] Inquiry complete.\n");
            bt_inquiring = false;
            if (device_found) {
                // BTstack can report the end of one inquiry with both events.
                if (new_pair || acl_handle != HCI_CON_HANDLE_INVALID) break;
                printf("[HCI] Connecting to %s...\n", bd_addr_to_str(found_addr));
                new_pair = true;
                connect_found_controller(&step_timer);
                break;
            }
            if (event_type == HCI_EVENT_INQUIRY_COMPLETE) {
                // gap_inquiry_start(30);
                gap_connectable_control(1);
                gap_discoverable_control(1);
            }
            break;
        }
        case HCI_EVENT_COMMAND_STATUS: {
            const uint8_t status = hci_event_command_status_get_status(packet);
            const uint16_t opcode = hci_event_command_status_get_command_opcode(packet);
            printf("[HCI] CmdStatus %s(0x%04X) status=0x%02X\n", opcode_to_str(opcode), opcode, status);
            if (opcode == HCI_OPCODE_HCI_CHANGE_CONNECTION_PACKET_TYPE && status != ERROR_CODE_SUCCESS)
                packet_policy.completed();
            if (opcode == HCI_OPCODE_HCI_CREATE_CONNECTION && status != ERROR_CODE_SUCCESS) {
                device_found = false;
                new_pair = false;
                candidate_requires_sdp = false;
                printf("[HCI] Create connection rejected\n");
                // gap_inquiry_start(30);
            }
            if (opcode == HCI_OPCODE_HCI_INQUIRY_CANCEL) {
                bt_inquiring = false;
            }
            break;
        }

        case HCI_EVENT_COMMAND_COMPLETE: {
            const uint8_t status = hci_event_command_complete_get_return_parameters(packet)[0];
            const uint16_t opcode = hci_event_command_complete_get_command_opcode(packet);
            if (opcode != HCI_OPCODE_HCI_READ_RSSI && opcode != HCI_OPCODE_HCI_READ_LOCAL_VERSION_INFORMATION) {
                printf("[HCI] CmdComplete %s(0x%04X) status=0x%02X\n", opcode_to_str(opcode), opcode, status);
            }
            if (opcode == HCI_OPCODE_HCI_READ_RSSI) {
                if (status != ERROR_CODE_SUCCESS || packet[1] < 7) {
                    printf("[HCI] RSSI complete failed status=0x%02X param_len=%u\n", status, packet[1]);
                }
            }
            break;
        }

        case HCI_EVENT_CONNECTION_PACKET_TYPE_CHANGED: {
            if (size < 7 || hci_event_connection_packet_type_changed_get_handle(packet) != acl_handle) break;
            packet_policy.completed();
            printf("[HCI] ACL packet types 0x%04X status=0x%02X\n",
                   hci_event_connection_packet_type_changed_get_packet_types(packet),
                   hci_event_connection_packet_type_changed_get_status(packet));
            break;
        }

        case HCI_EVENT_CONNECTION_COMPLETE: {
            const uint8_t status = hci_event_connection_complete_get_status(packet);
            bd_addr_t conn_addr;
            hci_event_connection_complete_get_bd_addr(packet, conn_addr);
            // A paired controller can call after a new one was found.
            if (device_found && bd_addr_cmp(conn_addr, found_addr) != 0) {
                if (status != 0) break;
                device_found = new_pair = candidate_requires_sdp = false;
            }
            if (status == 0) {
                const hci_con_handle_t handle = hci_event_connection_complete_get_connection_handle(packet);

                // BTstack auto-accepts incoming connections internally, so our
                // CONNECTION_REQUEST-time reject is racing with hci_run() and
                // doesn't reliably block. Catch the connection here, after it
                // has completed but before we set up any state or request auth,
                // and disconnect immediately.
                //
                // Only block INCOMING connections (controller PAGE'd us, e.g. PS-only
                // auto-reconnect). Outgoing connections that we initiated via inquiry
                // (PS+Share user-explicit re-pair) have new_pair == true and are
                // allowed through so the blacklist entry can be removed at HID open.
                if (!new_pair && bt_blacklist_contains(conn_addr)) {
                    printf("[HCI] Incoming connection from blacklisted %s on handle=0x%04X - disconnecting\n",
                           bd_addr_to_str(conn_addr), handle);
                    gap_disconnect(handle);
                    break;
                }

                acl_handle = handle;
                packet_policy.connected(time_us_64());
                input_seen = false;
                run_after(&setup_timer, new_pair ? 30'000 : 10'000, setup_timed_out);
                bt_rssi = 0;
                bd_addr_copy(current_device_addr, conn_addr);
                printf("[HCI] ACL connected handle=0x%04X\n", handle);
                if (new_pair && candidate_requires_sdp) {
                    sdp_device_id = {};
                    printf("[SDP] Query Device ID for %s\n", bd_addr_to_str(conn_addr));
                    const uint8_t status = sdp_client_query_uuid16(
                        sdp_device_id_packet_handler, conn_addr, BLUETOOTH_SERVICE_CLASS_PNP_INFORMATION);
                    if (status != ERROR_CODE_SUCCESS) {
                        printf("[SDP] Query could not start status=0x%02X, disconnect\n", status);
                        candidate_requires_sdp = false;
                        hci_send_cmd(&hci_disconnect, handle, 0x05);
                    }
                } else {
                    printf("[HCI] Request authentication on handle=0x%04X\n", handle);
                    request_authentication(&step_timer);
                }
            } else {
                device_found = false;
                new_pair = false;
                candidate_requires_sdp = false;
                printf("[HCI] ACL connect failed status=0x%02X\n", status);
                // gap_inquiry_start(30);
            }
            break;
        }

        case HCI_EVENT_LINK_KEY_REQUEST: {
            bd_addr_t addr;
            hci_event_link_key_request_get_bd_addr(packet, addr);
            link_key_t link_key;
            link_key_type_t link_key_type;
            bool link = gap_get_link_key_for_bd_addr(addr, link_key, &link_key_type);
            printf("[HCI] Link key: ");
            for (int i = 0; i < sizeof(link_key_t); i++) {
                printf("%02X", link_key[i]);
            }
            printf("\n");
            if (link) {
                printf("[HCI] Link key request from %s, reply stored key type=%u\n", bd_addr_to_str(addr),
                       (unsigned int) link_key_type);
                hci_send_cmd(&hci_link_key_request_reply, addr, link_key);
            } else {
                printf("[HCI] Link key request from %s, no key, force re-pair\n", bd_addr_to_str(addr));
                hci_send_cmd(&hci_link_key_request_negative_reply, addr);
            }
            break;
        }

        case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
            bd_addr_t addr;
            hci_event_user_confirmation_request_get_bd_addr(packet, addr);
            printf("[HCI] User confirmation request from %s, accept\n", bd_addr_to_str(addr));
            hci_send_cmd(&hci_user_confirmation_request_reply, addr);
            break;
        }

        case HCI_EVENT_PIN_CODE_REQUEST: {
            bd_addr_t addr;
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            printf("[HCI] Legacy pin request from %s, reply 0000\n", bd_addr_to_str(addr));
            gap_pin_code_response(addr, "0000");
            break;
        }

        case HCI_EVENT_AUTHENTICATION_COMPLETE: {
            const uint8_t status = hci_event_authentication_complete_get_status(packet);
            const hci_con_handle_t handle = hci_event_authentication_complete_get_connection_handle(packet);
            printf("[HCI] Authentication complete handle=0x%04X status=0x%02X\n", handle, status);
            if (status != ERROR_CODE_SUCCESS) {
                // Only a rejected or missing key means the pairing is gone. Other
                // failures (a timeout, the link dropping mid-way) keep the key,
                // so the controller can reconnect with PS without pairing again.
                if (status == ERROR_CODE_AUTHENTICATION_FAILURE || status == ERROR_CODE_PIN_OR_KEY_MISSING) {
                    printf("[HCI] Authentication failed, drop stored key for %s\n", bd_addr_to_str(current_device_addr));
                    gap_drop_link_key_for_bd_addr(current_device_addr);
                } else {
                    printf("[HCI] Authentication failed (status 0x%02X), key kept\n", status);
                }
                bt_disconnect();
                gap_inquiry_start(30);
            } else {
                hci_send_cmd(&hci_set_connection_encryption, handle, 1);
            }
            break;
        }

        case HCI_EVENT_ENCRYPTION_CHANGE: {
            const uint8_t status = hci_event_encryption_change_get_status(packet);
            const hci_con_handle_t handle = hci_event_encryption_change_get_connection_handle(packet);
            const uint8_t enabled = hci_event_encryption_change_get_encryption_enabled(packet);
            printf("[HCI] Encryption change handle=0x%04X status=0x%02X enabled=%u\n", handle, status, enabled);
            if (status == ERROR_CODE_SUCCESS && enabled) {
                printf("[L2CAP] Open HID channels\n");
                if (new_pair) {
                    if (hid_control_cid == 0) {
                        l2cap_create_channel(l2cap_packet_handler, current_device_addr, PSM_HID_CONTROL, MTU_CONTROL,
                                             &hid_control_cid);
                    }
                }
            }
            break;
        }

        case HCI_EVENT_CONNECTION_REQUEST: {
            bd_addr_t addr;
            hci_event_connection_request_get_bd_addr(packet, addr);
            const uint32_t cod = hci_event_connection_request_get_class_of_device(packet);
            // 这个是按 PS 键重连的时候才会触发
            printf("[HCI] Incoming ACL request from %s cod=0x%06x\n", bd_addr_to_str(addr), (unsigned int) cod);
            if (bt_blacklist_contains(addr)) {
                printf("[HCI] Rejecting connection from %s (MAC is on persistent blacklist; re-pair via PS+Share)\n",
                       bd_addr_to_str(addr));
                hci_send_cmd(&hci_reject_connection_request, addr, 0x0F);
                break;
            }
            if ((cod & 0x000F00) == 0x000500) {
                bd_addr_copy(current_device_addr, addr);
                // 这里的 stop 触发条件是：刚开机时，pico 处于 inquiry 模式，然后 DS5 通过 PS 键重连
                // 如果在连接上以后没有停止 inquiry，会导致回报率很低
                gap_inquiry_stop();
                hci_send_cmd(&hci_accept_connection_request, addr, 0x01);
            }
            break;
        }

        case HCI_EVENT_DISCONNECTION_COMPLETE: {
#if !ENABLE_SERIAL
            // Hide the USB device when no controller is paired (upstream behavior), EXCEPT when
            // wake is on (stay on the bus so a returning controller can signal a host wake) or
            // while the host is suspended -- hiding then re-showing re-enumerates, and a USB
            // re-connect wakes a sleeping host. Defer the hide until the host is awake.
            if (!get_config().enable_wake && !tud_suspended() && !host_sleep_in_progress()) {
                tud_disconnect();
            }
#endif
            gap_connectable_control(1);
            gap_discoverable_control(1);
            const uint8_t reason = hci_event_disconnection_complete_get_reason(packet);
            device_found = false;
            new_pair = false;
            candidate_requires_sdp = false;
            acl_handle = HCI_CON_HANDLE_INVALID;
            btstack_run_loop_remove_timer(&step_timer);
            btstack_run_loop_remove_timer(&setup_timer);
            bt_rssi = 0;
            hid_control_cid = 0;
            hid_interrupt_cid = 0;
            gpio_on_disconnect();
            wake_on_bt_disconnect();
            while (queue_try_remove(&send_fifo, NULL)) {
            }
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
#if ENABLE_BATT_LED
            battery_led_on_disconnect();
#endif
            printf("[HCI] Disconnected reason=0x%02X\n", reason);
            bt_data_callback(INTERRUPT, const_cast<uint8_t *>(state_init_data), sizeof(state_init_data));
            // gap_inquiry_start(30);
            // bt_inquiring = true;
            break;
        }

        case GAP_EVENT_RSSI_MEASUREMENT: {
            const hci_con_handle_t handle = gap_event_rssi_measurement_get_con_handle(packet);
            if (handle == acl_handle) {
                bt_rssi = static_cast<int8_t>(gap_event_rssi_measurement_get_rssi(packet));
            }
            break;
        }
    }
}

static void handle_channel_event(uint8_t event_type, uint8_t *packet);

// Keep the full TX frame off the RX stack. Release it before requesting the
// next event: after a failed send BTstack delivers that one synchronously.
static void __no_inline_not_in_flash_func(send_queued_packet)() {
    send_element send_packet; // queue_try_remove fills the entire element on success.
    if (queue_try_remove(&send_fifo, &send_packet)) {
        const uint8_t status = l2cap_send(hid_interrupt_cid, send_packet.data, send_packet.len);
        if (status != 0) {
            printf("[L2CAP] L2CAP Send Error, Status: 0x%02X\n", status);
        }
    }
}

static void __not_in_flash_func(l2cap_packet_handler)(uint8_t packet_type, uint16_t channel, uint8_t *packet,
                                                      uint16_t size) {
    (void) channel;

    if (packet_type == L2CAP_DATA_PACKET) {
        radio_heard();
        if (channel == hid_interrupt_cid) {
            // printf("[L2CAP] HID Interrupt data len=%u\n", size);
            // printf_hexdump(packet, size);
            if (!input_seen && size > 1 && packet[1] == 0x31) {
                input_seen = true;
                btstack_run_loop_remove_timer(&setup_timer);
            }
            bt_data_callback(INTERRUPT, packet, size);

            // 静默检测
            // reads packet[2..12]: skip frames shorter than that
            if (size < 13 || !(packet[2] & 1) || get_config().inactive_time == 0) {
                return;
            }
            if (packet[3] < 120 || packet[3] > 140 ||
                packet[4] < 120 || packet[4] > 140 ||
                packet[5] < 120 || packet[5] > 140 ||
                packet[6] < 120 || packet[6] > 140 ||
                packet[7] > 0 || packet[8] > 0 ||
                packet[10] != 0x08 || packet[11] != 0x00 ||
                packet[12] != 0x00) {
                inactive_time = get_absolute_time();
            } else if (absolute_time_diff_us(inactive_time, get_absolute_time()) >
                       static_cast<int64_t>(get_config().inactive_time) * 60 * 1000 * 1000) {
                printf("disconnect when inactive\n");
                inactive_time = get_absolute_time();
                bt_disconnect();
            }
        } else if (channel == hid_control_cid) {
            if (packet[0] == 0xA3) {
                const uint8_t report_id = packet[1];
                feature_data[report_id].assign(packet + 2, packet + size);
                feature_rx_epoch[report_id]++;
#if ENABLE_VERBOSE
                printf("[L2CAP] Stored Feature Report 0x%02X, len=%u\n", report_id, size - 2);
                printf("[L2CAP] HID Control data len=%u\n", size);
                printf_hexdump(packet, size);
#endif
                if (report_id == 0x20) {
                    if (packet[23] == 0x44) {
                        printf("Connected DSE Controller\n");
                        is_dse = true;

                        if (get_config().controller_mode == 0) {
                            feature_data[0x20].assign(report20,report20 + sizeof(report20));
                        }
                    } else {
                        printf("Connected DS5 Controller\n");
                        is_dse = false;
                    }
#if !ENABLE_SERIAL
                    if (!wake_defer_usb_reconnect()) {
                        usb_reconnect(false);
                    }
#endif
                }
            }

            bt_data_callback(CONTROL, packet, size);
        } else {
            printf("[L2CAP] Data on unknown channel 0x%04X (Interrupt: 0x%04X, Control: 0x%04X)\n",
                   channel, hid_interrupt_cid, hid_control_cid);
        }
        return;
    }

    const uint8_t event_type = hci_event_packet_get_type(packet);
    if (event_type == L2CAP_EVENT_CAN_SEND_NOW) {
        send_queued_packet();
        if (!queue_is_empty(&send_fifo)) {
            l2cap_request_can_send_now_event(hid_interrupt_cid);
        }
        return;
    }
    handle_channel_event(event_type, packet);
}

// Channel setup and teardown do not run in the steady-state data path.
static __noinline void handle_channel_event(uint8_t event_type, uint8_t *packet) {
    switch (event_type) {
        case L2CAP_EVENT_CHANNEL_OPENED: {
            const uint8_t status = l2cap_event_channel_opened_get_status(packet);
            const uint16_t local_cid = l2cap_event_channel_opened_get_local_cid(packet);
            if (status == 0) {
                const uint16_t psm = l2cap_event_channel_opened_get_psm(packet);
                if (psm == PSM_HID_CONTROL) {
                    printf("[L2CAP] HID Control opened cid=0x%04X\n", local_cid);
                    hid_control_cid = local_cid;

                    const auto mtu = l2cap_get_remote_mtu_for_local_cid(hid_control_cid);
                    printf("[L2CAP] Remote Control MTU: %d\n", mtu);

                    if (new_pair) {
                        printf("[L2CAP] Opening interrupt channel\n");
                        l2cap_create_channel(l2cap_packet_handler, current_device_addr, PSM_HID_INTERRUPT,
                                             MTU_INTERRUPT,
                                             &hid_interrupt_cid);
                    }
                } else if (psm == PSM_HID_INTERRUPT) {
                    printf("[L2CAP] HID Interrupt opened cid=0x%04X\n", local_cid);
                    hid_interrupt_cid = local_cid;
                    gpio_on_connect();
                    // Successful pair removes this specific MAC from the persistent
                    // blacklist (treated as user-explicit re-pair in PS+Share mode).
                    bt_blacklist_remove(current_device_addr);

                    if (!get_config().disable_pico_led) {
                        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, true);
                    }
                    inactive_time = get_absolute_time();

                    printf("Init DualSense\n");

                    init_feature();
                    SetStateData state = {
                        .AllowAudioControl = 1,
                        .MicSelect = get_config().mic_select,
                        .NoiseCancelEnable = 1,
                        .AllowLightBrightnessChange = 1,
                        .AllowColorLightFadeAnimation = 1,
                        .LightFadeAnimation = LightFadeAnimation::FadeOut,
                        .LightBrightness = LightBrightness::Bright,
                    };
                    apply_lightbar_color(state, get_config().lightbar);
                    update_state(state);

                    // Re-arm controller mic streaming for the new link. The 0x32
                    // mic-status packet is otherwise only sent when the host opens
                    // or closes the USB mic interface, so a controller that
                    // reconnects while the host still holds that interface open
                    // never gets told to stream and the mic stays silent.
                    update_mic_status();

                    const auto mtu = l2cap_get_remote_mtu_for_local_cid(hid_interrupt_cid);
                    printf("[L2CAP] Remote Interrupt MTU: %d\n", mtu);

                    wake_on_bt_connect();

                    gap_connectable_control(false);
                    gap_discoverable_control(false);
                    // tud_connect();
                } else {
                    printf("[L2CAP] Unknown Channel psm: 0x%02X", psm);
                }

                /*if (hid_control_cid != 0 && hid_interrupt_cid != 0) {
                    printf("[L2CAP] HID channels ready, request CAN_SEND_NOW for SET_PROTOCOL\n");
                    l2cap_request_can_send_now_event(hid_control_cid);
                }*/
            } else {
                const uint16_t psm = l2cap_event_channel_opened_get_psm(packet);
                hid_control_cid = 0;
                hid_interrupt_cid = 0;
                device_found = false;
                printf("[L2CAP] Open failed psm=0x%04X status=0x%02X\n", psm, status);
                bt_disconnect();
            }
            break;
        }

        case L2CAP_EVENT_INCOMING_CONNECTION: {
            const uint16_t local_cid = l2cap_event_incoming_connection_get_local_cid(packet);
            const uint16_t psm = l2cap_event_incoming_connection_get_psm(packet);
            printf("[L2CAP] Incoming connection psm=0x%04X cid=0x%04X\n", psm, local_cid);
            l2cap_accept_connection(local_cid);
            break;
        }

        case L2CAP_EVENT_CHANNEL_CLOSED: {
            const uint16_t local_cid = l2cap_event_channel_closed_get_local_cid(packet);
            if (local_cid != 0 && local_cid == hid_control_cid) {
                hid_control_cid = 0;
                printf("[L2CAP] HID Control closed cid=0x%04X\n", local_cid);
            } else if (local_cid != 0 && local_cid == hid_interrupt_cid) {
                hid_interrupt_cid = 0;
                printf("[L2CAP] HID Interrupt closed cid=0x%04X\n", local_cid);
            } else {
                printf("[L2CAP] Channel closed cid=0x%04X\n", local_cid);
                break;
            }
            bt_disconnect();
            break;
        }
    }
}

// Push one already-built feature-report frame onto the HID control channel.
// l2cap_send() fails when no ACL buffer is free, so retry while pumping the
// stack. Keeping this synchronous also guarantees ordering: the SET is on the
// wire before the host can issue the GET that follows it.
static bool control_send_wait(const uint8_t *data, uint16_t len, uint16_t timeout_ms) {
    if (hid_control_cid == 0) return false;

    const absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    do {
        if (l2cap_can_send_packet_now(hid_control_cid) &&
            l2cap_send(hid_control_cid, const_cast<uint8_t *>(data), len) == 0) {
            return true;
        }
        cyw43_arch_poll();
        tight_loop_contents();
    } while (!time_reached(deadline));

    return false;
}

bool __not_in_flash_func(bt_write)(const uint8_t *data, const uint16_t len) {
    if (hid_interrupt_cid == 0) return false;
    static send_element packet{};
    packet.len = len + 1;
    packet.data[0] = 0xA2;
    memcpy(packet.data + 1, data, len);
    fill_output_report_checksum(packet.data + 1, len);

    if (!queue_try_add(&send_fifo, &packet)) {
        printf("[L2CAP bt_write] Error: Failed to add packet to send FIFO\n");
        return false;
    }
    const uint16_t depth = queue_get_level(&send_fifo);
    packet_policy.queued(time_us_64(), len, depth);
    if (depth == 1) {
        l2cap_request_can_send_now_event(hid_interrupt_cid);
    }
    return true;
}

vector<uint8_t> get_feature_data(uint8_t reportId, uint16_t len) {
    (void) len;
    // Fire-and-forget refresh for reports that change on the controller side;
    // callers that need a synchronous answer use get_feature_data_live().
    auto ret = vector<uint8_t>{};
    const bool has_cached_report = feature_data.contains(reportId);
    if (has_cached_report) {
        ret = feature_data[reportId];
    }
    if (!has_cached_report ||
        // DSE: Set Profile Save?
        reportId == 0x63 ||
        reportId == 0x65 ||
        reportId == 0x64) {
        if (hid_control_cid != 0) {
            uint8_t get_feature[] = {0x43, reportId};
            if (!control_send_wait(get_feature, sizeof(get_feature), 100)) {
                printf("[L2CAP] Request Get Feature Report 0x%02X failed\n", reportId);
            }
#if ENABLE_VERBOSE
            printf("[L2CAP] Requesting Get Feature Report 0x%02X\n", reportId);
#endif
        }
    }
    return ret;
}

vector<uint8_t> get_feature_data_live(uint8_t reportId, uint16_t timeout_ms) {
    auto cached = vector<uint8_t>{};
    auto it = feature_data.find(reportId);
    if (it != feature_data.end()) {
        cached = it->second;
    }

    if (hid_control_cid == 0) {
        return cached;
    }

    // Ask the controller for the report, then drive the BT stack until the
    // matching 0xA3 response shows up. This is the rendezvous that turns the
    // asynchronous BT reply into the synchronous USB control-transfer answer:
    // TinyUSB is still waiting in tud_hid_get_report_cb() while we pump.
    const absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    uint8_t get_feature[] = {0x43, reportId};
    bool sent = false;
    uint32_t epoch = 0;

    while (!time_reached(deadline)) {
        if (!sent) {
            if (l2cap_can_send_packet_now(hid_control_cid) &&
                l2cap_send(hid_control_cid, get_feature, sizeof(get_feature)) == 0) {
                sent = true;
                epoch = feature_rx_epoch[reportId];
#if ENABLE_VERBOSE
                printf("[L2CAP] Get Feature Report 0x%02X (live)\n", reportId);
#endif
            }
        }

        cyw43_arch_poll();

        if (sent && feature_rx_epoch[reportId] != epoch) {
            break;
        }
        tight_loop_contents();
    }

    it = feature_data.find(reportId);
    return it != feature_data.end() ? it->second : cached;
}

void set_feature_data(uint8_t reportId, uint8_t *data, uint16_t len) {
    if (hid_control_cid == 0) return;
    // The trailer carries the CRC, so anything shorter than 4 bytes cannot be
    // checksummed (and would underflow the helper).
    if (len < 4) return;

    uint8_t get_feature[len + 2];
    get_feature[0] = 0x53;
    get_feature[1] = reportId;
    memcpy(get_feature + 2, data, len);
    // The host sends feature reports with a zero CRC field over USB (the USB
    // path does not validate it); the BT link does, so compute it over
    // [report id + first len-4 payload bytes] for the full-length report.
    fill_feature_report_checksum(get_feature + 1, len + 1);
#if ENABLE_VERBOSE
    printf("[L2CAP] Requesting Set Feature Report 0x%02X\n", reportId);
    printf_hexdump(get_feature, len + 2);
#endif
    if (!control_send_wait(get_feature, len + 2, 100)) {
        printf("[L2CAP] Set Feature Report 0x%02X failed\n", reportId);
    }
}

void init_feature() {
    feature_data.clear();
    get_feature_data(0x09, 20);
    get_feature_data(0x20, 64);
    get_feature_data(0x22, 64);
    get_feature_data(0x05, 41);
}

bool update_state(const SetStateData &state) {
    uint8_t pkt[142]{};
    pkt[0] = 0x32;
    pkt[1] = 0x10;
    pkt[2] = 0x90;
    pkt[3] = 0x3f;
    memcpy(pkt + 4, &state, sizeof(SetStateData));
    return bt_write(pkt, sizeof(pkt));
}
