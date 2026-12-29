// Use the pinned WDL allocation hook to verify both firmware configurations.
#include <algorithm>
#include <cassert>

static unsigned allocations, requested;
#define WDL_HEAPBUF__TRACE_ACTION(action) record_##action
#define record_heapbuf_malloc (++allocations, requested += newalloc)
#define record_heapbuf_realloc assert(false)
#define record_heapbuf_mallocfree assert(false)
#define record_heapbuf_free assert(false)
#define record_heapbuf_delete_free ((void)0)
#include "../src/wdl_resample.cpp"

int main() {
    WDL_Resampler haptics, speaker;
    haptics.SetMode(true, 0, false);
    haptics.SetRates(48000, 3000);
    haptics.SetFeedMode(true);
    haptics.Prealloc(2, 48, 4);
    assert(allocations == 1 && requested < 1024);

    speaker.SetMode(false, 0, true, 12, 15);
    speaker.SetRates(51200, 48000);
    speaker.SetFeedMode(true);
    speaker.Prealloc(2, 512, 480);
    assert(allocations == 3 && requested < 8500);

    float *input, out[480 * 2];
    // Feed a full USB packet and every possible two-part split of one.
    int total = 0;
    for (int split = 1; split <= 48; ++split) {
        for (int frames : {split, 48 - split}) {
            if (!frames) continue;
            const int n = haptics.ResamplePrepare(frames, 2, &input);
            assert(n == frames);
            std::fill_n(input, frames * 2, 0.25f);
            const int count = haptics.ResampleOut(out, frames, frames / 4, 2);
            total += count;
            for (int i = 0; i < count * 2; ++i) assert(out[i] == 0.25f);
        }
    }
    assert(total == 48 * 3);

    for (int block = 0; block < 128; ++block) {
        const int n = speaker.ResamplePrepare(512, 2, &input);
        assert(n == 512);
        std::fill_n(input, 512 * 2, 0.25f);
        // The first sinc block has seven frames of startup latency.
        const int count = speaker.ResampleOut(out, 512, 480, 2);
        assert(count == (block ? 480 : 473));
    }
    assert(allocations == 3);
}
