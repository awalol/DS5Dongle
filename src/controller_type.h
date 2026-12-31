#pragma once

#include <cstdint>

// Bluetooth HIDP DATA, report ID and the 63-byte feature advertised over
// USB. Never cache a truncated reply or use its padding as a model byte.
inline bool decode_controller_type(const uint8_t *packet, uint16_t size, bool &edge) {
    if (size < 2 + 63 || packet[0] != 0xa3 || packet[1] != 0x20) return false;
    edge = packet[23] == 0x44;
    return true;
}
