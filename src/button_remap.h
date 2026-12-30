//
// Created by awalol on 2026/8/14.
//

#ifndef DS5_BRIDGE_BUTTON_MAP_H
#define DS5_BRIDGE_BUTTON_MAP_H

#include <cstdint>

constexpr uint8_t BUTTON_REMAP_COUNT = 28;
constexpr uint8_t TOUCHPAD_ZONE_COUNT = 4;
constexpr uint8_t TOUCHPAD_REMAP_COUNT = 2 * TOUCHPAD_ZONE_COUNT;
constexpr uint8_t TOUCHPAD_REMAP_REPORT_SIZE = BUTTON_REMAP_COUNT + TOUCHPAD_REMAP_COUNT + 1;
constexpr uint8_t TOUCHPAD_REMAP_MARKER = 0xa1;

constexpr uint8_t STICK_REMAP_COUNT = 8;
constexpr uint8_t STICK_REMAP_THRESHOLD_MIN = 10;
constexpr uint8_t STICK_REMAP_THRESHOLD_MAX = 100;
constexpr uint8_t STICK_REMAP_THRESHOLD_DEFAULT = 95;
constexpr uint32_t STICK_REMAP_PULSE_MS = 60;
constexpr uint8_t STICK_REMAP_MARKER = 0xa2;
constexpr uint8_t REMAP_REPORT_SIZE =
    TOUCHPAD_REMAP_REPORT_SIZE + STICK_REMAP_COUNT + STICK_REMAP_COUNT + 1 + 1;

struct USBGetStateData;
void button_remap_configured();
void button_remap_apply(USBGetStateData& state_data, uint32_t now_ms = 0);
void button_remap_reset();


#endif //DS5_BRIDGE_BUTTON_MAP_H
