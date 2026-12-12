//
// Created by awalol on 2026/8/14.
//

#ifndef DS5_BRIDGE_BUTTON_MAP_H
#define DS5_BRIDGE_BUTTON_MAP_H

#include <cstdint>

constexpr uint8_t BUTTON_REMAP_COUNT = 28;
constexpr uint8_t TOUCHPAD_ZONE_COUNT = 4;
constexpr uint8_t TOUCHPAD_REMAP_COUNT = 2 * TOUCHPAD_ZONE_COUNT;
constexpr uint8_t REMAP_REPORT_SIZE = BUTTON_REMAP_COUNT + TOUCHPAD_REMAP_COUNT + 1;
constexpr uint8_t TOUCHPAD_REMAP_MARKER = 0xa1;

struct USBGetStateData;
void button_remap_apply(USBGetStateData& state_data);


#endif //DS5_BRIDGE_BUTTON_MAP_H
