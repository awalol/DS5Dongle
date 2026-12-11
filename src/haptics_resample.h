//
// The haptics path's resampler: 48 kHz stereo in, 3 kHz stereo out.
//
// It replaces WDL_Resampler in linear-interpolation mode (SetMode(true, 0,
// false), no filter) fed by input count (SetFeedMode(true)). At exactly 16 to
// 1 every output position lands on an input frame, so the interpolation never
// weighs in a second frame: WDL's output is input frame 0, 16, 32, ... counted
// from the last reset, and nothing else. What WDL spends on it is a running
// double-precision position, plus the conversions to an index and a fraction,
// for every output sample. On a processor without a double-precision FPU (the
// ESP32-S31's is single precision) each of those is a library call.
//
// Here the position is a whole-number count of input frames, 0 to 15. The
// kept frame is copied, bit for bit.
//
// Two details of WDL's timing are kept as well, so the output matches it call
// for call and not only in the long run:
//
//  - Linear interpolation reads the frame after the output position, so WDL
//    emits a kept frame only once the frame after it has been fed. A kept frame
//    that is the last one of a read comes out with the next read.
//  - The caller caps the output count per call (audio.cpp asks for at most a
//    quarter of the frames it feeds). WDL holds back what does not fit and
//    emits it first on the next call; so does this, in `pending`.
//
// tests/test_haptics_resample.py runs both side by side.
//

#pragma once

struct HapticsResampler {
    static constexpr int kRatio = 16;
    // Outputs held back by the caller's cap. WDL's buffer has no such limit;
    // filling this takes hundreds of input frames fed one to three at a time
    // (a read under four frames may emit nothing). The oldest is dropped then.
    static constexpr int kPendingMax = 32;

    int phase;      // where the next input frame falls in the 16, 0 = kept
    float kept[2];  // the last kept frame, until the frame after it arrives
    float pending[kPendingMax * 2];
    int pending_head;
    int pending_count;
};

// Start from the beginning: the next input frame is kept. Call once before the
// first read, and again wherever WDL_Resampler::Reset() would have been called.
void haptics_resample_init(HapticsResampler &r);

// Feed `frames` interleaved stereo frames and write at most `max_out`
// interleaved stereo frames to `out`. Returns how many were written.
int haptics_resample_process(HapticsResampler &r, const float *in, int frames,
                             float *out, int max_out);
