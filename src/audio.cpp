//
// Created by awalol on 2026/3/5.
//

/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "audio.h"
#include "bt.h"
#if ENABLE_DEBUG
#include "debug.h"
#endif
#include "resample.h"
#include "tusb.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include "opus.h"
#include "utils.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico/util/queue.h"
#include "config.h"
#include "elastic.h"
#include "pico/time.h"

#define INPUT_CHANNELS    4
#define OUTPUT_CHANNELS   2
#define SAMPLE_SIZE       64
#define SPEAKER_OPUS_SIZE 200
#define REPORT_ID_SINGLE  0x36
#define REPORT_SIZE_SINGLE 398
#define REPORT_ID_DOUBLE  0x39
#define REPORT_SIZE_DOUBLE 547
#define REPORT_ID_HAPTICS_ONLY 0x32
#define REPORT_SIZE_HAPTICS_ONLY 142
// #define VOLUME_GAIN       2
// #define BUFFER_LENGTH     48
#define MIC_CHANNELS      1
#define MIC_FRAMES        480
#define MIC_OPUS_SIZE     71   // bytes per opus-encoded mic frame from the DualSense

using std::clamp;
using std::max;

static WDL_Resampler resampler;
extern uint8_t reportSeqCounter;
extern uint8_t packetCounter;
static bool plug_headset = false;
static bool mic_active = false; // host has opened the mic IN interface (alt != 0)
alignas(8) static uint32_t audio_core1_stack[7000];
queue_t audio_fifo; // raw pcm data
queue_t mic_fifo;
queue_t mic_decode_fifo;
queue_t audio_spk_fifo; // opus data

struct audio_raw_element {
    float data[512 * 2];
    uint32_t block;
};

struct mic_element {
    uint8_t data[MIC_OPUS_SIZE];
};

struct mic_decode_element {
    int16_t data[MIC_FRAMES * MIC_CHANNELS];
    uint16_t len;
};

struct audio_spk_element {
    uint8_t data[SPEAKER_OPUS_SIZE];
    uint32_t block;
};

void set_headset(bool state) {
    plug_headset = state;
}

// Called from tud_audio_set_itf_cb when the host opens/closes the mic IN
// interface. Gates controller-mic streaming so it only runs while recording.
void set_mic_active(bool active) {
    mic_active = active;
    update_mic_status();
}

bool audio_mic_active() {
    return mic_active;
}

void update_mic_status() {
    uint8_t pkt[142]{};
    pkt[0] = 0x32;
    pkt[1] = reportSeqCounter << 4;
    reportSeqCounter = (reportSeqCounter + 1) & 0x0F;
    pkt[2] = 0x11 | 0 << 6 | 1 << 7;
    pkt[3] = 1;
    pkt[4] = (mic_active && get_config().mic_select != 3) ? 0b00000011 : 0b00000010;
    bt_write(pkt, sizeof(pkt));
}

// Single-packet audio report (the v0.7.2 layout without its SetStateData
// block): one haptics frame followed by one Opus speaker frame.
// `haptics` holds SAMPLE_SIZE bytes, `speaker` SPEAKER_OPUS_SIZE bytes.
static void __not_in_flash_func(audio_send_single)(const uint8_t *haptics, const uint8_t *speaker) {
    const Config_body &cfg = get_config();
    const bool mic_enabled = mic_active && cfg.mic_select != 3;

    uint8_t pkt[REPORT_SIZE_SINGLE]{};
    pkt[0] = REPORT_ID_SINGLE;
    pkt[1] = reportSeqCounter << 4;
    reportSeqCounter = (reportSeqCounter + 1) & 0x0F;
    pkt[2] = 0x11 | 0 << 6 | 1 << 7;
    // pkt[3] 是 pkt[4] 中置 1 的位数。bit 6 是必须的且不占用后面的字节，
    // 其余每多置 1 位，就在下面多放一个字节。最终实测可以只保留一个
    // buf_len + packetCounter，这里沿用 v0.7.2 的 5 个 buf_len。
    pkt[3] = 7;
    pkt[4] = mic_enabled ? 0b11111111 : 0b11111110; // bit0: 手柄麦克风
    const auto buf_len = cfg.audio_buffer_length;
    pkt[5] = buf_len; // VolumeHeadphones - guess but no work
    pkt[6] = buf_len; // VolumeMic - guess but no work
    pkt[7] = buf_len; // VolumeSpeaker - guess but no work
    pkt[8] = buf_len; // AudioBufferLength
    pkt[9] = buf_len; // AudioBufferLength
    pkt[10] = packetCounter++;

    // Haptics Audio Data（单帧）：2 字节块头 + SAMPLE_SIZE 字节数据。
    // v0.7.2 里它前面还有一个 0x10 SetStateData 块（2+63 字节），现在 state
    // 走独立的 0x31 报文，所以整包前移到 pkt[11]（若以后要重新内嵌 state，
    // 需要在这里插回 0x90 块，并把后面的偏移整体 +65）。
    pkt[11] = 0x12 | 0 << 6 | 1 << 7;
    pkt[12] = SAMPLE_SIZE;
    memcpy(pkt + 13, haptics, SAMPLE_SIZE);

#if !DISABLE_SPEAKER_PROC
    if (cfg.speaker_select != 3) {
        pkt[77] = ((
            cfg.speaker_select == 2 || // lock headphone
            (cfg.speaker_select == 0 && plug_headset) // auto
            ) ? 0x16 : 0x13) | 0 << 6 | 1 << 7;
        pkt[78] = SPEAKER_OPUS_SIZE;
        memcpy(pkt + 79, speaker, SPEAKER_OPUS_SIZE);
    }
#endif
    bt_write(pkt, sizeof(pkt));
}

// Double-packet audio report: two haptics frames and two Opus speaker frames in
// one 0x39 report. `haptics` holds 2 * SAMPLE_SIZE bytes, `speaker`
// 2 * SPEAKER_OPUS_SIZE bytes (the two frames are contiguous).
static void __not_in_flash_func(audio_send_double)(const uint8_t *haptics, const uint8_t *speaker) {
    const Config_body &cfg = get_config();
    const bool mic_enabled = mic_active && cfg.mic_select != 3;

    uint8_t pkt[REPORT_SIZE_DOUBLE]{};
    pkt[0] = REPORT_ID_DOUBLE;
    pkt[1] = reportSeqCounter << 4;
    reportSeqCounter = (reportSeqCounter + 1) & 0x0F;
    pkt[2] = 0x11 | 0 << 6 | 1 << 7;
    // 见 audio_send_single 里对 pkt[3]/pkt[4] 的说明。双包模式只保留
    // 4 个 buf_len，因此 bit7 置 0、pkt[3] 减 1。
    pkt[3] = 6;
    pkt[4] = mic_enabled ? 0b01111111 : 0b01111110; // bit0: 手柄麦克风
    const auto buf_len = cfg.audio_buffer_length;
    pkt[5] = buf_len; // VolumeHeadphones - guess but no work
    pkt[6] = buf_len; // VolumeMic - guess but no work
    pkt[7] = buf_len; // VolumeSpeaker - guess but no work
    pkt[8] = buf_len; // AudioBufferLength
    pkt[9] = packetCounter += 2;

    // Haptics Audio Data（双帧）：块头 bit6 置 1 表示这一块带两帧数据，
    // 长度字节仍然是一帧的大小。
    pkt[10] = 0x12 | 1 << 6 | 1 << 7;
    pkt[11] = SAMPLE_SIZE;
    memcpy(pkt + 12, haptics, 2 * SAMPLE_SIZE);

#if !DISABLE_SPEAKER_PROC
    if (cfg.speaker_select != 3) {
        pkt[140] = ((
            cfg.speaker_select == 2 || // lock headphone
            (cfg.speaker_select == 0 && plug_headset) // auto
            ) ? 0x16 : 0x13) | 1 << 6 | 1 << 7;
        pkt[141] = SPEAKER_OPUS_SIZE;
        memcpy(pkt + 142, speaker, 2 * SPEAKER_OPUS_SIZE);
    }
#endif
    bt_write(pkt, sizeof(pkt));
}

static void __not_in_flash_func(audio_send_haptics_only)(const uint8_t *haptics, const bool double_frame) {
    const Config_body &cfg = get_config();
    const bool mic_enabled = mic_active && cfg.mic_select != 3;
    const auto buf_len = cfg.audio_buffer_length;

    uint8_t pkt[REPORT_SIZE_HAPTICS_ONLY]{};
    pkt[0] = REPORT_ID_HAPTICS_ONLY;
    pkt[1] = reportSeqCounter << 4;
    reportSeqCounter = (reportSeqCounter + 1) & 0x0F;
    pkt[2] = 0x11 | 0 << 6 | 1 << 7;
    pkt[3] = 4;
    // bit 5 - buf_len adjust
    // guess: bit 3 - mic vol?
    pkt[4] = mic_enabled ? 0b01100111 : 0b01100110; // bit0: 手柄麦克风
    pkt[5] = buf_len; // AudioBufferLength
    pkt[6] = buf_len; // AudioBufferLength
    pkt[7] = packetCounter++;
    if (double_frame) {
        packetCounter++;
    }

    pkt[8] = 0x12 | (double_frame ? 1 : 0) << 6 | 1 << 7;
    pkt[9] = SAMPLE_SIZE;
    memcpy(pkt + 10, haptics, SAMPLE_SIZE * (double_frame ? 2 : 1));
    bt_write(pkt, sizeof(pkt));
}

// Silence gates. A game holds its audio stream open the whole time it runs, and
// while the host plays into it the controller would get an audio report every
// ~21 ms whether or not there is anything in it. Each one takes the radio link
// away from the controller's input reports.
//  - Nothing on any channel for AUDIO_HANGOVER_US: no reports at all.
//  - Nothing on the speaker channels for SPEAKER_HANGOVER_US: the 142-byte
//    haptics-only report instead of the 547-byte one carrying Opus silence.
//    The hangover is longer so pauses in a sound don't switch the report type
//    back and forth.
// Both end with the first sample that isn't silent (audio_loop).
#define AUDIO_HANGOVER_US 300000
#define SPEAKER_HANGOVER_US 2000000
#define SILENCE_LEVEL 2
static uint64_t audio_active_until_us = 0;
static uint64_t speaker_active_until_us = 0;
static inline bool speaker_wanted(const Config_body &cfg) {
    return cfg.speaker_select != 3 && time_us_64() <= speaker_active_until_us;
}

// Both paths share one 512-frame USB clock, even with the speaker gated.
// Only core 0 owns this packet. Block numbers associate asynchronous Opus
// results with their haptics, including across a stream restart.
static constexpr unsigned USB_BLOCK = 512;
static constexpr unsigned DECIMATION = 16;
static_assert(USB_BLOCK / DECIMATION * OUTPUT_CHANNELS == SAMPLE_SIZE);
static unsigned usb_phase;
static uint32_t usb_block;
static uint64_t last_pcm_us;
static int8_t haptic_buf[SAMPLE_SIZE];
static struct {
    uint8_t haptics[2 * SAMPLE_SIZE];
#if !DISABLE_SPEAKER_PROC
    uint8_t speaker[2 * SPEAKER_OPUS_SIZE];
#endif
    uint32_t first_block;
    uint8_t count, target;
    uint8_t wanted, ready; // one bit per half of the packet
} pending;

// Prepared once by core 1 before publishing its first result through the FIFO.
static uint8_t opus_silence[SPEAKER_OPUS_SIZE];
static bool silence_valid;

void audio_reset_output() {
    // USB callbacks can run before audio_init in the serial build.
    if (!last_pcm_us) return;
    usb_phase = 0;
    ++usb_block; // break continuity with any encode still running on core 1
    last_pcm_us = audio_active_until_us = speaker_active_until_us = 0;
    pending.count = 0;
    resampler.Reset();
#if !DISABLE_SPEAKER_PROC
    while (queue_try_remove(&audio_fifo, nullptr)) {}
    while (queue_try_remove(&audio_spk_fifo, nullptr)) {}
#endif
}

static void __not_in_flash_func(audio_bt_task)(bool deadline = false) {
    if (!pending.count) return;
    if (time_us_64() > audio_active_until_us) {
        pending.count = 0;
        return;
    }
#if !DISABLE_SPEAKER_PROC
    if (!speaker_wanted(get_config())) pending.ready = pending.wanted = 0;
    static audio_spk_element encoded;
    while (pending.ready != pending.wanted && queue_try_remove(&audio_spk_fifo, &encoded)) {
        const uint32_t slot = encoded.block - pending.first_block;
        if (slot >= pending.count || !(pending.wanted & (1u << slot))) continue;
        memcpy(pending.speaker + slot * SPEAKER_OPUS_SIZE, encoded.data, SPEAKER_OPUS_SIZE);
        pending.ready |= 1u << slot;
    }
#endif
    if (pending.count < pending.target) return;
#if !DISABLE_SPEAKER_PROC
    // Never overwrite a complete haptic packet if the encoder misses its
    // deadline. Its late result cannot be used for a different block.
    if (pending.wanted && pending.ready != pending.wanted && !deadline) return;
    if (pending.wanted && pending.ready == pending.wanted) {
        if (pending.count == 1) {
            audio_send_single(pending.haptics, pending.speaker);
        } else if (pending.wanted == 3 || silence_valid) {
            // The speaker may have started halfway through this pair. The
            // earlier half really was silent. Do not wait for a third block.
            for (unsigned i = 0; i < 2; ++i) {
                if (!(pending.wanted & (1u << i))) {
                    memcpy(pending.speaker + i * SPEAKER_OPUS_SIZE, opus_silence, SPEAKER_OPUS_SIZE);
                }
            }
            audio_send_double(pending.haptics, pending.speaker);
        } else {
            audio_send_haptics_only(pending.haptics, true);
        }
    } else
#endif
    {
        audio_send_haptics_only(pending.haptics, pending.count == 2);
    }
    pending.count = 0;
}

static void __not_in_flash_func(finish_block)(bool speaker_enabled) {
    if (!pending.count) {
        pending.first_block = usb_block;
        pending.target = get_config().packet_mode == 1 ? 1 : 2;
        pending.wanted = pending.ready = 0;
    }
    if (speaker_enabled) pending.wanted |= 1u << pending.count;
    memcpy(pending.haptics + pending.count * SAMPLE_SIZE, haptic_buf, SAMPLE_SIZE);
    ++pending.count;
    ++usb_block;
}

void __not_in_flash_func(audio_loop)() {
    const Config_body &cfg = get_config();
    const bool mic_enabled = mic_active && cfg.mic_select != 3;

    // Mic: one 1 ms slice per millisecond of the dongle clock, which the
    // controller's mic follows. Refilling the IN FIFO whenever it has room
    // instead makes TinyUSB's flow control read the full FIFO as a fast device
    // clock and send 49 frames per USB frame, 2% more than the mic delivers,
    // so about 20 ms of silence would go in every second. A slice is still
    // sent while the elastic buffer refills (silence then), which keeps the
    // stream alive for hosts such as macOS CoreAudio.
    static bool mic_clock_running = false;
    static uint64_t mic_t0_us = 0;
    static uint64_t mic_slices = 0;
    if (mic_enabled) {
        static mic_decode_element decoded{};
        while (queue_try_remove(&mic_decode_fifo, &decoded)) {
            mic_elastic_write(decoded.data, decoded.len / sizeof(int16_t));
        }
        tu_fifo_t* tx_fifo = tud_audio_get_ep_in_ff();
        const uint64_t now = time_us_64();
        if (!mic_clock_running && tx_fifo) {
            // Start at TinyUSB's flow-control threshold so it sends nominal packets.
            int16_t silence[96] = {0};
            while (tu_fifo_count(tx_fifo) + 192 <= tud_audio_get_ep_in_fifo_threshold()) {
                tud_audio_write(silence, sizeof(silence));
            }
            mic_clock_running = true;
            mic_t0_us = now;
            mic_slices = 0;
        }
        while (tx_fifo && mic_slices < (now - mic_t0_us) / 1000) {
            if (tu_fifo_remaining(tx_fifo) < 192) {
                // The host stopped reading: start over once it reads again.
                mic_clock_running = false;
                break;
            }
            mic_slices++;
            int16_t mono[48];
            int16_t usb_tx_buf[96]; // 48 stereo frames (192 bytes)
            if (mic_elastic_read(mono, 48)) {
                for (int i = 0; i < 48; i++) {
                    usb_tx_buf[i * 2] = mono[i];     // Duplicate mono to Left
                    usb_tx_buf[i * 2 + 1] = mono[i]; // Duplicate mono to Right
                }
            } else {
                memset(usb_tx_buf, 0, sizeof(usb_tx_buf));
            }
            tud_audio_write(usb_tx_buf, sizeof(usb_tx_buf));
        }
    } else {
        mic_clock_running = false;
    }

    audio_bt_task();

    // 1. 读取 USB 音频数据
    if (!tud_audio_available()) return;

    static int16_t raw[192]; // core 0 only, keep the transmit call chain off the stack
    uint32_t bytes_read = tud_audio_read(raw, sizeof(raw)); // 每次读入 384 bytes
    int frames = bytes_read / (INPUT_CHANNELS * sizeof(int16_t));
    if (frames == 0) {
        return;
    }
    const uint64_t now = time_us_64();
    // No USB data for a full hangover indicates a stream gap, unlike a game
    // continuously sending zero PCM. Never splice a stale partial block in.
    if (last_pcm_us && now - last_pcm_us > AUDIO_HANGOVER_US) audio_reset_output();
    last_pcm_us = now;
    for (int i = 0; i < frames; i++) {
        const int16_t *s = raw + i * INPUT_CHANNELS;
        const bool spk = s[0] > SILENCE_LEVEL || s[0] < -SILENCE_LEVEL || s[1] > SILENCE_LEVEL || s[1] < -SILENCE_LEVEL;
        const bool hap = s[2] > SILENCE_LEVEL || s[2] < -SILENCE_LEVEL || s[3] > SILENCE_LEVEL || s[3] < -SILENCE_LEVEL;
        if (spk || hap) audio_active_until_us = now + AUDIO_HANGOVER_US;
        if (spk) {
            speaker_active_until_us = now + SPEAKER_HANGOVER_US;
            break;
        }
    }

    WDL_ResampleSample *in_buf;
    const int nframes = resampler.ResamplePrepare(frames, OUTPUT_CHANNELS, &in_buf);
    // Finish the previous packet before publishing a new job. A fast
    // encoder must not have its result consumed by the old packet.
    if (usb_phase + nframes >= USB_BLOCK && pending.count && pending.count == pending.target) {
        audio_bt_task(true);
    }
    const float haptics_gain = cfg.haptics_gain;
    bool queued = false;
#if !DISABLE_SPEAKER_PROC
    const bool speaker_enabled = speaker_wanted(cfg);
    static audio_raw_element pcm;
#endif
    for (int i = 0; i < nframes; i++) {
#if !DISABLE_SPEAKER_PROC
        const unsigned pos = (usb_phase + i) % USB_BLOCK;
        pcm.data[2 * pos] = speaker_enabled ? raw[i * INPUT_CHANNELS] / 32768.0f : 0.0f;
        pcm.data[2 * pos + 1] = speaker_enabled ? raw[i * INPUT_CHANNELS + 1] / 32768.0f : 0.0f;
        if (speaker_enabled && pos == USB_BLOCK - 1) {
            pcm.block = usb_block;
            if (queue_is_full(&audio_fifo)) queue_try_remove(&audio_fifo, nullptr);
            queued = queue_try_add(&audio_fifo, &pcm);
        }
#endif
        in_buf[i * 2] = raw[i * INPUT_CHANNELS + 2]  / 32768.0f;
        in_buf[i * 2 + 1] = raw[i * INPUT_CHANNELS + 3]  / 32768.0f;
    }

    // 3. 48kHz -> 3kHz 重采样
    static WDL_ResampleSample out_buf[SAMPLE_SIZE]; // 64 floats = 32帧 × 2ch
    // Consume whole 16:1 groups only. Short USB reads must not complete
    // a haptic frame before the corresponding 512th speaker sample.
    const unsigned groups = (usb_phase % DECIMATION + nframes) / DECIMATION;
    const int out_frames = resampler.ResampleOut(out_buf, nframes, groups, OUTPUT_CHANNELS);
    unsigned haptic_buf_pos = (usb_phase / DECIMATION) * OUTPUT_CHANNELS;
    usb_phase = (usb_phase + nframes) % USB_BLOCK;

    // 4. 转换为int8并缓冲，满64字节即组包发送
    for (int i = 0; i < out_frames; i++) {
        // Round to the nearest signed code instead of erasing weak effects
        // by truncating toward zero. On RP2350 this maps to VCVTA.S32.F32.
        const int val_l = static_cast<int>(std::lround(out_buf[i * 2] * 127.0f * haptics_gain));
        const int val_r = static_cast<int>(std::lround(out_buf[i * 2 + 1] * 127.0f * haptics_gain));
        haptic_buf[haptic_buf_pos++] = static_cast<int8_t>(clamp(val_l, -128, 127));
        haptic_buf[haptic_buf_pos++] = static_cast<int8_t>(clamp(val_r, -128, 127));

        if (haptic_buf_pos != SAMPLE_SIZE) {
            continue;
        }
        finish_block(queued);
        haptic_buf_pos = 0;
    }
}

void audio_init() {
    resampler.SetMode(true, 0, false);
    // 在有线连接的 DS5，其内部的 hd 震动也是工作在 3000Hz 的音频
    // 怎么发现的呢？打开频率发生器，发现在 0-3000 以及 3000-6000
    // 以及往后相同范围的区域，声音都是先升后降
    // 因此推断，DS5内部也是 3000Hz 的工作频率，并且没有低通滤波
    // 但是SetStateData有一个开关？还没进行测试
    // ------
    // resampler.SetMode(true, 2, false);
    // resampler.SetFilterParms(0.85f, 0.707f);
    // ------
    resampler.SetRates(48000, 3000);
    resampler.SetFeedMode(true);
    resampler.Prealloc(2, 48 + DECIMATION - 1, 4);
    // Mic queues are read from audio_loop on core0 every iteration, so they
    // must exist regardless of the speaker-proc build flag.
    //
    // BUGFIX: ELASTIC BUFFER EXTENSION:
    // Increased microphone queues to depth 8 (~80ms buffer size).
    // This absorbs initial Opus encoder/decoder warm-up delays and mitigates
    // startup crackling/stuttering under Core 1 task schedulers.
    // queue_init(&mic_fifo, sizeof(mic_element), 2);
    // queue_init(&mic_decode_fifo, sizeof(mic_decode_element), 2);
    queue_init(&mic_fifo, sizeof(mic_element), 8);
    queue_init(&mic_decode_fifo, sizeof(mic_decode_element), 8);
#if !DISABLE_SPEAKER_PROC
    queue_init(&audio_fifo, sizeof(audio_raw_element), 2);
    queue_init(&audio_spk_fifo, sizeof(audio_spk_element), 2);
#if ENABLE_DEBUG
    // 通常 stack 最大使用 25836 bytes 即 stack[6459]
    debug_fill_core1_stack_watermark(audio_core1_stack,
                                     sizeof(audio_core1_stack) / sizeof(audio_core1_stack[0]));
#endif
    multicore_launch_core1_with_stack(core1_entry, audio_core1_stack, sizeof(audio_core1_stack));
#endif
}

static OpusEncoder *encoder;
static OpusDecoder *decoder; // mic decoder
static WDL_Resampler resampler_audio;
static WDL_ResampleSample speaker_pcm[480 * 2];

static bool __not_in_flash_func(encode_speaker)(uint8_t *dest) {
    const int len = opus_encode_float(encoder, speaker_pcm, 480, dest, SPEAKER_OPUS_SIZE);
    if (len <= 0) return false;
    return len == SPEAKER_OPUS_SIZE || opus_packet_pad(dest, len, SPEAKER_OPUS_SIZE) == OPUS_OK;
}

static bool init_speaker() {
    int error = 0;
    encoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &error);
    if (error != 0) {
        printf("[Audio] OpusEncoder create failed\n");
        return false;
    }
    opus_encoder_ctl(encoder, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(SPEAKER_OPUS_SIZE * 8 * 100));
    opus_encoder_ctl(encoder, OPUS_SET_VBR(false));
    opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(0)); // max 4
    // A real constant-rate 10 ms Opus packet, not a zeroed encoded buffer.
    silence_valid = encode_speaker(opus_silence); // speaker_pcm is initially silent
    opus_encoder_ctl(encoder, OPUS_RESET_STATE);
    resampler_audio.SetMode(false, 0, true, 12, 15);
    resampler_audio.SetRates(51200, 48000);
    resampler_audio.SetFeedMode(true);
    resampler_audio.Prealloc(2, 512, 480);
    return true;
}

// Speaker path: USB OUT PCM (core0 audio_fifo) -> resample -> opus encode ->
// opus_buf for the haptics/speaker BT report. Non-blocking so core1 can also
// service the mic path. Kept in RAM to remove XIP miss latency from the loop.
static void __not_in_flash_func(speaker_proc)() {
    static audio_raw_element audio_element{};
    if (!queue_try_remove(&audio_fifo, &audio_element)) {
        return;
    }
    static bool have_previous;
    static uint32_t last_block;
    const bool restart = !have_previous || audio_element.block != last_block + 1;
    if (restart) {
        resampler_audio.Reset();
        opus_encoder_ctl(encoder, OPUS_RESET_STATE);
        // The receiver may have just decoded the cached silence frame.
        // Its CELT energy history differs from that of a fresh encoder.
        opus_encoder_ctl(encoder, OPUS_SET_PREDICTION_DISABLED(1));
    }
    last_block = audio_element.block;
    // 将 512 frames 重采样成 480 frames 以解决噪音问题。感谢 @Junhoo
    WDL_ResampleSample *in_buf;
    int nframes = resampler_audio.ResamplePrepare(512, 2, &in_buf);
    for (int i = 0; i < nframes * 2; i++) {
        in_buf[i] = audio_element.data[i];
    }
    const int produced = resampler_audio.ResampleOut(speaker_pcm, nframes, 480, 2);
    if (produced < 480) {
        // WDL returns a short first block while priming its sinc filter.
        // Keep the original onset and clear the unused tail after a restart.
        memset(speaker_pcm + produced * 2, 0, (480 - produced) * 2 * sizeof(float));
    }

    static audio_spk_element spk_ele{};
    have_previous = encode_speaker(spk_ele.data);
    if (restart) opus_encoder_ctl(encoder, OPUS_SET_PREDICTION_DISABLED(0));
    if (!have_previous) return;
    spk_ele.block = audio_element.block;
    if (queue_is_full(&audio_spk_fifo)) {
        queue_try_remove(&audio_spk_fifo, NULL);
    }
    if (!queue_try_add(&audio_spk_fifo, &spk_ele)) {
        printf("[Audio] Warning: audio_spk_fifo add failed\n");
    }
}

// Mic path: opus packets from the controller (core0 mic_fifo) -> opus decode ->
// PCM into mic_decode_fifo for audio_loop to push to the USB IN endpoint.
static void __not_in_flash_func(mic_proc)() {
    static mic_element mic_packet{};
    if (!queue_try_remove(&mic_fifo, &mic_packet)) {
        return;
    }
    if (!mic_active || get_config().mic_select == 3) {
        return;
    }
    static mic_decode_element decode_element{};
    auto decoded_samples = opus_decode(decoder, mic_packet.data, MIC_OPUS_SIZE, decode_element.data, MIC_FRAMES, false);
    if (decoded_samples <= 0) {
        // Gated behind ENABLE_VERBOSE: printf pulls the newlib formatting chain
        // (flash) onto core1's path. Release builds compile it out so core1's
        // audio loop stays fully RAM-resident (no XIP fetches on this core).
#if ENABLE_VERBOSE
        printf("[Audio] OpusDecoder decode failed: %d\n", decoded_samples);
#endif
        return;
    }
    decode_element.len = decoded_samples * MIC_CHANNELS * sizeof(int16_t);
    if (queue_is_full(&mic_decode_fifo)) {
        queue_try_remove(&mic_decode_fifo, NULL);
    }
    queue_try_add(&mic_decode_fifo, &decode_element);
}

void __not_in_flash_func(core1_entry)() {
    // Register core1 as a flash-safe victim so core0's flash_safe_execute() really
    // parks this core while flash is accessed, instead of letting it fault on XIP.
    // Used by config_save() (flash erase/program) and the BOOTSEL poll (which briefly
    // floats QSPI CSn) - the latter makes polling BOOTSEL safe while audio streams on
    // core1. Requires PICO_FLASH_ASSUME_CORE1_SAFE=0.
    flash_safe_execute_core_init();
    
    // Allow Core 0 to fully initialize Bluetooth and USB stacks before Core 1 starts processing
    // otherwise the dongle could shut down at initialization
    // TODO: Search for initialization callbacks of core 0
    sleep_ms(300);

    if (!init_speaker()) return;
    int error = 0;
    decoder = opus_decoder_create(48000, MIC_CHANNELS, &error);
    if (error != 0) {
        printf("[Audio] OpusDecoder create failed\n");
    }

    while (true) {
        bool work_done = false;
        
        // Read the levels without the lock: on RP2350 taking it sets the event flag of
        // this core, and __wfe() below would return at once.
        if (queue_get_level_unsafe(&audio_fifo) > 0) {
            speaker_proc();
            work_done = true;
        }
        if (queue_get_level_unsafe(&mic_fifo) > 0) {
            mic_proc();
            work_done = true;
        }
        
        // Every queue_try_add() on core 0 ends with an event that wakes this core.
        // Not sleep_us(): its alarms interrupt core 0.
        if (!work_done) {
            __wfe();
            __mem_fence_acquire();
        }
    }
}

// data points at the opus mic payload, len is the bytes available there.
// In RAM (consistent with the BT-receive path) and validates len so a short
// or malformed report can't over-read past the packet buffer.
void __not_in_flash_func(mic_add_queue)(uint8_t *data, uint16_t len) {
    if (!mic_active || get_config().mic_select == 3) return;
    if (len < MIC_OPUS_SIZE) return;
    static mic_element mic_packet{};
    memcpy(mic_packet.data, data, MIC_OPUS_SIZE);
    if (queue_is_full(&mic_fifo)) {
        queue_try_remove(&mic_fifo, NULL);
    }
    queue_try_add(&mic_fifo, &mic_packet);
}
