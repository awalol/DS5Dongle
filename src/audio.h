//
// Created by awalol on 2026/3/5.
//

#ifndef DS5_BRIDGE_AUDIO_H
#define DS5_BRIDGE_AUDIO_H

#include <cstdint>

void audio_init();
void audio_loop();
void core1_entry();
void set_headset(bool state);
void set_mic_active(bool active);
bool audio_mic_active();
void mic_add_queue(uint8_t *data, uint16_t len);
void update_mic_status();
#ifdef ENABLE_WOL
extern volatile bool audio_core1_idle; // no audio possible: let core1 sleep
#endif

#endif //DS5_BRIDGE_AUDIO_H