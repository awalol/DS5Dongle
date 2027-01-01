//
// Created by awalol on 2026/5/4.
//

#include "config.h"

#include <cmath>
#include <cstring>

#include "bt.h"
#include "button_shortcut.h"
#include "button_utils.h"
#include "lightbar.h"
#include "status_gpio.h"
#include "utils.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/btstack_flash_bank.h"
#include "pico/cyw43_arch.h"
#include "pico/flash.h"

constexpr uint32_t CONFIG_MAGIC = 0x66ccff00;
constexpr uint16_t CONFIG_VERSION = 5; // 如果想要强制重置配置，再更新 CONFIG_VERSION。
constexpr size_t LIGHTBAR_END = offsetof(Config_body, lightbar) + sizeof(LightbarConfig);
constexpr size_t PLAYER_LIGHT_END = offsetof(Config_body, player_light_battery_present) + 1;
constexpr size_t TOUCHPAD_MOUSE_TOGGLE_END = offsetof(Config_body, touchpad_mouse_toggle_button_present) + 1;
constexpr size_t DOCK_EVENTS_END = offsetof(Config_body, dock_events_present) + 1;
constexpr uint32_t CONFIG_FLASH_OFFSET = PICO_FLASH_BANK_STORAGE_OFFSET - FLASH_SECTOR_SIZE;
static ConfigStorage storage{};
static Config &config = storage.config;
bool is_dse = false;

// 编译期保护
// 判断完整配置存储结构是否能放进 flash 256 bytes
static_assert(sizeof(ConfigStorage) <= FLASH_PAGE_SIZE);
// 配置区起始地址必须按 flash sector 对齐。
static_assert(CONFIG_FLASH_OFFSET % FLASH_SECTOR_SIZE == 0);

static uint32_t calc_config_crc(const ConfigStorage &con) {
    return crc32(reinterpret_cast<const uint8_t *>(&con.config.body),
                 sizeof(ConfigStorage) - offsetof(Config, body));
}

static const ConfigStorage *get_xip_addr(uint32_t offset) {
    return reinterpret_cast<const ConfigStorage *>(XIP_BASE + offset);
}

static bool load_old_config() {
    const auto old_addr = get_xip_addr(PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE);
    uint32_t magic_header;
    memcpy(&magic_header, old_addr, sizeof(uint32_t));
    if (magic_header == CONFIG_MAGIC) {
        printf("[Config] Trying load old sector config\n");
        memset(&storage, 0xFF, sizeof(storage)); // 先进行 0xFF 填充，确保后续缺项能够正常初始化
        memcpy(&storage, old_addr, sizeof(storage));
        printf("[Config] Old Config loaded\n");
        return true;
    }
    return false;
}

void config_valid() {
    // valid config and set default value
    if (config.magic != CONFIG_MAGIC) {
        if (!load_old_config()) {
            config.magic = CONFIG_MAGIC;
            printf("[Config] Config Magic Header is invalid\n");
        }
    }
    if (config.size < LIGHTBAR_END) {
        config.body.lightbar = DEFAULT_LIGHTBAR;
    }
    if (config.size < PLAYER_LIGHT_END) {
        config.body.player_light_battery_present = 0;
    }
    if (config.size < TOUCHPAD_MOUSE_TOGGLE_END) {
        config.body.touchpad_mouse_toggle_button_present = 0;
    }
    if (config.size < DOCK_EVENTS_END) {
        config.body.dock_events_present = 0;
    }
    if (config.size != sizeof(Config_body)) {
        config.size = sizeof(Config_body);
        printf("[Config] Config Body size is invalid\n");
    }
    auto body = &config.body;
    if (body->config_version != CONFIG_VERSION) {
        memset(body, 0xFF, sizeof(Config_body));
        body->config_version = CONFIG_VERSION;
        printf("[Config] Warning: Config may breaking change. Reset to default\n");
    }
    if (std::isnan(body->haptics_gain) || body->haptics_gain < 1.0f || body->haptics_gain > 2.0f) {
        body->haptics_gain = 1.0f;
        printf("[Config] Haptics Gain value is invalid\n");
    }
    if (body->speaker_volume > 127) {
        body->speaker_volume = 100;
        printf("[Config] Speaker Volume is invalid\n");
    }
    if (body->headset_volume > 127) {
        body->headset_volume = 100;
        printf("[Config] Headset Volume is invalid\n");
    }
    if (body->speaker_gain > 7) {
        body->speaker_gain = 2;
        printf("[Config] speaker_gain is invalid\n");
    }
    if (body->inactive_time > 60) {
        body->inactive_time = 30;
        printf("[Config] Inactive time is invalid\n");
    }
    if (body->disable_pico_led > 1) {
        body->disable_pico_led = 0;
        printf("[Config] disable_pico_led is invalid\n");
    }
    if (body->polling_rate_mode > 3) {
        body->polling_rate_mode = 1;
        printf("[Config] polling_rate_mode is invalid\n");
    }
    if (body->audio_buffer_length < 16 || body->audio_buffer_length > 128) {
        body->audio_buffer_length = 48;
        printf("[Config] haptics_buffer_length is invalid\n");
    }
    if (body->controller_mode > 2) {
        body->controller_mode = 2;
        printf("[Config] controller_mode is invalid\n");
    }
    if (body->enable_usb_sn > 1) {
        body->enable_usb_sn = 0;
        printf("[Config] Warning: enable_usb_sn is invalid\n");
    }
    if (body->enable_keyboard > 1) {
        body->enable_keyboard = 0;
        printf("[Config] enable_keyboard is invalid\n");
    }
    if (body->mic_select > 3) {
        body->mic_select = 0;
        printf("[Config] mic_select is invalid\n");
    }
    if (body->speaker_select > 3) {
        body->speaker_select = 0;
        printf("[Config] speaker_select is invalid\n");
    }
    if (body->enable_wake > 1) {
        body->enable_wake = 0;
        printf("[Config] enable_wake is invalid\n");
    }
    if (body->trigger_reduce > 10) {
        body->trigger_reduce = 0;
        printf("[Config] trigger_reduce is invalid\n");
    }
    if (body->lock_volume > 2) {
        body->lock_volume = 0;
        printf("[Config] lock_volume is invalid\n");
    }
    if (!status_gpio_pin_valid(body->status_gpio_pin)) {
        body->status_gpio_pin = STATUS_GPIO_DISABLED;
        printf("[Config] status_gpio_pin is invalid\n");
    }
    if (body->status_gpio_mode > STATUS_GPIO_MODE_BUTTON) {
        body->status_gpio_mode = 0;
        printf("[Config] status_gpio_mode is invalid\n");
    }
    if (body->packet_mode > 1) {
        body->packet_mode = 0;
        printf("[Config] packet_mode is invalid\n");
    }
    if (body->disconnect_on_dock > 1) {
        body->disconnect_on_dock = 0;
        printf("[Config] disconnect_on_dock is invalid\n");
    }
    if (body->sleep_on_dock > 1) {
        body->sleep_on_dock = 0;
        printf("[Config] sleep_on_dock is invalid\n");
    }
    if (body->touchpad_mouse > TouchpadMouseExclusive) {
        body->touchpad_mouse = TouchpadMouseOff;
        printf("[Config] touchpad_mouse is invalid\n");
    }
    if (body->touchpad_mouse_speed < TOUCHPAD_MOUSE_SPEED_MIN ||
        body->touchpad_mouse_speed > TOUCHPAD_MOUSE_SPEED_MAX) {
        body->touchpad_mouse_speed = TOUCHPAD_MOUSE_SPEED_DEFAULT;
        printf("[Config] touchpad_mouse_speed is invalid\n");
    }
    if (body->touchpad_mouse_scroll_speed < TOUCHPAD_MOUSE_SPEED_MIN ||
        body->touchpad_mouse_scroll_speed > TOUCHPAD_MOUSE_SPEED_MAX) {
        body->touchpad_mouse_scroll_speed = TOUCHPAD_MOUSE_SPEED_DEFAULT;
        printf("[Config] touchpad_mouse_scroll_speed is invalid\n");
    }
    if (body->touchpad_mouse_scroll_invert > 1) {
        body->touchpad_mouse_scroll_invert = 0;
        printf("[Config] touchpad_mouse_scroll_invert is invalid\n");
    }
    if (body->touchpad_mouse_tap_disable > 1) {
        body->touchpad_mouse_tap_disable = 0;
        printf("[Config] touchpad_mouse_tap_disable is invalid\n");
    }
    if (body->touchpad_mouse_accel > TOUCHPAD_MOUSE_ACCEL_MAX) {
        body->touchpad_mouse_accel = TOUCHPAD_MOUSE_ACCEL_DEFAULT;
        printf("[Config] touchpad_mouse_accel is invalid\n");
    }
    auto &lightbar = body->lightbar;
    if (lightbar.present != 1) {
        lightbar = DEFAULT_LIGHTBAR;
    }
    lightbar.reset_on_exit = lightbar.reset_on_exit == 1;
    lightbar.locked = lightbar.locked == 1;
    body->player_light_battery = body->player_light_battery_present == 1 && body->player_light_battery == 1;
    body->player_light_battery_present = 1;
    if (body->touchpad_mouse_toggle_button_present != 1 ||
        !touchpad_mouse_toggle_button_valid(body->touchpad_mouse_toggle_button)) {
        if (body->touchpad_mouse_toggle_button_present == 1) {
            printf("[Config] touchpad_mouse_toggle_button is invalid\n");
        }
        body->touchpad_mouse_toggle_button = TOUCHPAD_MOUSE_TOGGLE_BUTTON_DEFAULT;
    }
    body->touchpad_mouse_toggle_button_present = 1;
    body->dock_events = body->dock_events_present == 1 && body->dock_events == 1;
    body->dock_events_present = 1;
    button_remap_valid();
    shortcut_valid();
}

void button_remap_valid() {
    for (uint8_t i = 0; i < BUTTON_REMAP_COUNT; i++) {
        if (storage.button.button_remap[i] > Disable) {
            printf("[Config] Button remap value is invalid %u\n", storage.button.button_remap[i]);
            storage.button.button_remap[i] = i;
        }
    }
    for (auto &target : storage.button.touchpad_remap) {
        if (target > Disable) {
            target = Disable;
        }
    }
    if (storage.button.stick_remap_present != STICK_REMAP_MARKER) {
        memset(storage.button.stick_remap, Disable, sizeof(storage.button.stick_remap));
        memset(storage.button.stick_threshold, STICK_REMAP_THRESHOLD_DEFAULT,
               sizeof(storage.button.stick_threshold));
        storage.button.stick_hold_mask = 0;
        storage.button.stick_remap_present = STICK_REMAP_MARKER;
    } else {
        for (uint8_t i = 0; i < STICK_REMAP_COUNT; ++i) {
            if (storage.button.stick_remap[i] > Disable) {
                storage.button.stick_remap[i] = Disable;
            }
            if (storage.button.stick_threshold[i] < STICK_REMAP_THRESHOLD_MIN ||
                storage.button.stick_threshold[i] > STICK_REMAP_THRESHOLD_MAX) {
                storage.button.stick_threshold[i] = STICK_REMAP_THRESHOLD_DEFAULT;
            }
        }
    }
}

void shortcut_valid() {
    for (auto &shortcut : storage.button.shortcuts) {
        if (!shortcut_slot_valid(shortcut)) {
            // Slot enablement is represented only by trigger_a; normalize every
            // invalid or disabled slot to one deterministic byte representation.
            shortcut.trigger_a = BUTTON_SHORTCUT_DISABLED;
            shortcut.trigger_b = BUTTON_SHORTCUT_DISABLED;
            shortcut.action = ShortcutActionKeyboard;
            shortcut.flags = 0;
            memset(shortcut.payload, 0, sizeof(shortcut.payload));
            continue;
        }
        switch (shortcut.action) {
            case ShortcutActionKeyboard:
                shortcut.keyboard.reserved = 0;
                break;
            case ShortcutActionConsumer:
                shortcut.consumer.reserved = 0;
                break;
            default:
                // Firmware actions do not consume the payload bytes.
                memset(shortcut.payload, 0, sizeof(shortcut.payload));
                break;
        }
    }
}

void config_load() {
    memcpy(&storage, get_xip_addr(CONFIG_FLASH_OFFSET), sizeof(storage));

    config_valid();
}

// Runs with core1 parked (flash_safe_execute) and core0 interrupts disabled, so
// neither core touches XIP flash while the sector is erased/programmed. Without
// the core1 park this races the audio core and corrupts audio (buzzing).
static void config_save_flash_op(void *param) {
    const auto *page = static_cast<const uint8_t *>(param);
    const uint32_t interrupts = save_and_disable_interrupts();
    flash_range_erase(CONFIG_FLASH_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(CONFIG_FLASH_OFFSET, page, FLASH_PAGE_SIZE);
    restore_interrupts(interrupts);
}

bool config_save() {
    config.crc32 = calc_config_crc(storage);
    alignas(4) uint8_t page[FLASH_PAGE_SIZE];
    memset(page, 0xff, sizeof(page));
    memcpy(page, &storage, sizeof(storage));

    const int rc = flash_safe_execute(config_save_flash_op, page, 1000);
    if (rc != PICO_OK) {
        printf("[Config] config_save flash_safe_execute failed: %d\n", rc);
        return false;
    }

    ConfigStorage verify{};
    memcpy(&verify, get_xip_addr(CONFIG_FLASH_OFFSET), sizeof(verify));
    const auto verify_crc32 = calc_config_crc(verify);
    if (verify_crc32 == config.crc32) {
        printf("[Config] Config write flash verify success\n");
        return true;
    }
    printf("[Config] Config write flash verify failed\n");
    return false;
}

Config_body& get_config() {
    return config.body;
}

Button& get_button() {
    return storage.button;
}

void set_button_remap(const uint8_t *new_remap, const uint16_t len) {
    const auto copy_len = len < BUTTON_REMAP_COUNT ? len : BUTTON_REMAP_COUNT;
    memcpy(storage.button.button_remap, new_remap, copy_len);
    if (len >= TOUCHPAD_REMAP_REPORT_SIZE &&
        new_remap[TOUCHPAD_REMAP_REPORT_SIZE - 1] == TOUCHPAD_REMAP_MARKER) {
        memcpy(storage.button.touchpad_remap, new_remap + BUTTON_REMAP_COUNT, TOUCHPAD_REMAP_COUNT);
    }
    if (len >= REMAP_REPORT_SIZE &&
        new_remap[REMAP_REPORT_SIZE - 1] == STICK_REMAP_MARKER) {
        const size_t stick_offset = TOUCHPAD_REMAP_REPORT_SIZE;
        memcpy(storage.button.stick_remap, new_remap + stick_offset, STICK_REMAP_COUNT);
        memcpy(storage.button.stick_threshold, new_remap + stick_offset + STICK_REMAP_COUNT, STICK_REMAP_COUNT);
        storage.button.stick_hold_mask = new_remap[stick_offset + 2 * STICK_REMAP_COUNT];
        storage.button.stick_remap_present = STICK_REMAP_MARKER;
    }
    button_remap_valid();
    button_remap_reset();
}

void set_shortcut(const uint8_t *new_shortcuts, const uint16_t len) {
    button_shortcut_reset();
    constexpr auto room = sizeof(Button::shortcuts);
    const auto copy_len = len < room ? len : room;
    memcpy(storage.button.shortcuts, new_shortcuts, copy_len);
    shortcut_valid();
}

void set_config(const uint8_t *new_config, const uint16_t len) {
    const bool controller_connected = bt_is_connected();
    gpio_on_disconnect();

    const auto previous = config.body.lightbar;
    const auto previous_player_light = config.body.player_light_battery;
    const auto previous_touchpad_toggle = config.body.touchpad_mouse_toggle_button;
    const auto previous_dock_events = config.body.dock_events;
    const auto copy_len = len < sizeof(Config_body) ? len : sizeof(Config_body);
    memcpy(&config.body, new_config, copy_len);
    // Older clients pad HID reports with zeros; only an explicit marker can request black.
    if (copy_len < LIGHTBAR_END || config.body.lightbar.present != 1) {
        config.body.lightbar = previous;
    }
    if (copy_len < PLAYER_LIGHT_END || config.body.player_light_battery_present != 1) {
        config.body.player_light_battery = previous_player_light;
        config.body.player_light_battery_present = 1;
    }
    if (copy_len < TOUCHPAD_MOUSE_TOGGLE_END || config.body.touchpad_mouse_toggle_button_present != 1) {
        config.body.touchpad_mouse_toggle_button = previous_touchpad_toggle;
        config.body.touchpad_mouse_toggle_button_present = 1;
    }
    if (copy_len < DOCK_EVENTS_END || config.body.dock_events_present != 1) {
        config.body.dock_events = previous_dock_events;
        config.body.dock_events_present = 1;
    }
    config_valid();

    if (controller_connected && config.body.status_gpio_mode != STATUS_GPIO_MODE_BUTTON) {
        gpio_on_connect();
    } else {
        gpio_on_disconnect();
    }

    if (config.body.disable_pico_led) {
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
    }else {
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, true);
    }
    SetStateData state{};
    const auto &lightbar = config.body.lightbar;
    if (previous.red != lightbar.red || previous.green != lightbar.green ||
        previous.blue != lightbar.blue || (!previous.locked && lightbar.locked)) {
        apply_lightbar_color(state, lightbar);
    }
    if (config.body.trigger_reduce > 0) {
        state.AllowMotorPowerLevel = 1;
        state.TriggerMotorPowerReduction = config.body.trigger_reduce;
    }
    if (config.body.speaker_gain > 0) {
        state.AllowAudioControl2 = 1;
        state.SpeakerCompPreGain = config.body.speaker_gain;
    }
    state.AllowAudioControl = 1;
    state.MicSelect = config.body.mic_select;
    state.NoiseCancelEnable = 1;
    update_state(state);
}

void set_config(const Config_body &new_config) {
    const bool controller_connected = bt_is_connected();
    gpio_on_disconnect();

    config.body = new_config;
    config_valid();

    if (controller_connected && config.body.status_gpio_mode != STATUS_GPIO_MODE_BUTTON) {
        gpio_on_connect();
    } else {
        gpio_on_disconnect();
    }
}
