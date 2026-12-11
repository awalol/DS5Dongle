//
// See haptics_resample.h.
//

#include "haptics_resample.h"

// A host test builds this file without the platform layer and defines the
// placement macro itself.
#ifndef PORT_FAST_FUNC
#include "port/port_mem.h"
#endif

namespace {

constexpr int kRatio = HapticsResampler::kRatio;
constexpr int kPendingMax = HapticsResampler::kPendingMax;

static_assert((kRatio & (kRatio - 1)) == 0, "the phase wraps with a mask");
static_assert((kPendingMax & (kPendingMax - 1)) == 0, "the ring wraps with a mask");

} // namespace

void haptics_resample_init(HapticsResampler &r) {
    r.phase = 0;
    r.kept[0] = r.kept[1] = 0.0f;
    r.pending_head = 0;
    r.pending_count = 0;
}

int PORT_FAST_FUNC(haptics_resample_process)(HapticsResampler &r, const float *in, int frames,
                                             float *out, int max_out) {
    int produced = 0;

    // What the cap held back last time goes first, oldest first.
    while (r.pending_count > 0 && produced < max_out) {
        out[produced * 2] = r.pending[r.pending_head * 2];
        out[produced * 2 + 1] = r.pending[r.pending_head * 2 + 1];
        ++produced;
        r.pending_head = (r.pending_head + 1) & (kPendingMax - 1);
        --r.pending_count;
    }

    int phase = r.phase;
    for (int i = 0; i < frames; i++, in += 2) {
        if (phase == 0) {
            r.kept[0] = in[0];
            r.kept[1] = in[1];
        } else if (phase == 1) {
            // The frame after the kept one is here: WDL emits the kept one now.
            if (r.pending_count == 0 && produced < max_out) {
                out[produced * 2] = r.kept[0];
                out[produced * 2 + 1] = r.kept[1];
                ++produced;
            } else {
                if (r.pending_count == kPendingMax) {
                    // Full: drop the oldest so the newest still goes out.
                    r.pending_head = (r.pending_head + 1) & (kPendingMax - 1);
                    --r.pending_count;
                }
                const int tail = (r.pending_head + r.pending_count) & (kPendingMax - 1);
                r.pending[tail * 2] = r.kept[0];
                r.pending[tail * 2 + 1] = r.kept[1];
                ++r.pending_count;
            }
        }
        phase = (phase + 1) & (kRatio - 1);
    }
    r.phase = phase;
    return produced;
}
