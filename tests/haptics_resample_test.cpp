// Host check of src/haptics_resample.cpp against WDL_Resampler, which it
// replaces on the haptics path. Built and run by tests/test_haptics_resample.py.
//
// WDL is set up exactly as audio_init() set it up, and both are called the way
// audio_loop() called WDL: feed what one USB read gave, ask for at most a
// quarter of that many frames out. Every read must give the same number of
// frames from both, and the same samples, bit for bit.
//
// Independently of the comparison, every frame WDL gives must be input frame
// 0, 16, 32, ... counted from the last reset, bit for bit: that is the claim
// the replacement rests on.
//
// The one place the two may part is when WDL holds back more outputs than
// HapticsResampler::kPendingMax because reads under four frames (which may
// emit nothing) kept coming. WDL's buffer grows without limit there; ours drops
// the oldest. A difference anywhere else fails the test.

#include "resample.h"
#include "haptics_resample.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

uint32_t lcg_state = 0x2468aceu;

uint32_t next_random() {
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return lcg_state;
}

int random_between(int lo, int hi) {
    return lo + static_cast<int>((next_random() >> 8) % static_cast<uint32_t>(hi - lo + 1));
}

// A sample as audio_loop() makes it from the USB stream: int16 / 32768.
float random_sample() {
    return static_cast<int16_t>(next_random() >> 16) / 32768.0f;
}

struct Totals {
    long long reads = 0;
    long long frames_in = 0;
    long long frames_out = 0;
    long long resets = 0;
    long long same_read = 0;      // out in the read that brought the kept frame
    long long next_read = 0;      // out one read later
    long long later = 0;          // out two or more reads later
    long long held_by_lookahead = 0; // not out in its own read: the frame after it had not come
    long long held_by_cap = 0;       // not out in its own read: the cap was reached
    int max_backlog = 0;
    long long mismatches = 0;          // reads whose output differs, backlog within kPendingMax
    long long overflow_mismatches = 0; // the same, with WDL holding more than kPendingMax
    long long not_on_grid = 0;         // WDL frames that are not input frame 16k
};

class Pair {
public:
    Pair() { reset(true); }

    void reset(bool first = false) {
        // As audio_init(): a WDL_Resampler is constructed reset, and these
        // calls are all audio.cpp ever made on it.
        if (first) {
            wdl_.SetMode(true, 0, false);
            wdl_.SetRates(48000, 3000);
            wdl_.SetFeedMode(true);
            wdl_.Prealloc(2, 48, 4);
        } else {
            wdl_.Reset();
        }
        haptics_resample_init(ours_);
        history_.clear();
        read_of_frame_.clear();
        emitted_ = 0;
        read_index_ = 0;
    }

    // One audio_loop() pass with `n` frames read.
    void read(int n, Totals &t) {
        static float in[256 * 2];
        static float out_wdl[256 * 2];
        static float out_ours[256 * 2];
        for (int i = 0; i < n; i++) {
            in[i * 2] = random_sample();
            in[i * 2 + 1] = random_sample();
            history_.push_back(in[i * 2]);
            history_.push_back(in[i * 2 + 1]);
            read_of_frame_.push_back(read_index_);
        }

        WDL_ResampleSample *wdl_in;
        const int nframes = wdl_.ResamplePrepare(n, 2, &wdl_in);
        if (nframes != n) {
            printf("WDL asked for %d frames, not %d\n", nframes, n);
            ++t.mismatches;
            return;
        }
        memcpy(wdl_in, in, sizeof(float) * 2 * n);
        const int n_wdl = wdl_.ResampleOut(out_wdl, nframes, nframes / 4, 2);
        const int n_ours = haptics_resample_process(ours_, in, nframes, out_ours, nframes / 4);

        // WDL's backlog: kept frames whose next frame has been fed, not yet out.
        const long long fed = static_cast<long long>(read_of_frame_.size());
        const long long ready = fed >= 2 ? (fed - 2) / HapticsResampler::kRatio + 1 : 0;
        const long long backlog_before = ready - emitted_;
        const bool overflowed = backlog_before > HapticsResampler::kPendingMax ||
                                max_backlog_since_reset_ > HapticsResampler::kPendingMax;

        bool same = n_wdl == n_ours &&
                    memcmp(out_wdl, out_ours, sizeof(float) * 2 * static_cast<size_t>(n_wdl)) == 0;
        if (!same) {
            if (overflowed) {
                ++t.overflow_mismatches;
            } else {
                if (t.mismatches < 10) {
                    printf("read %lld (%d frames): WDL gave %d, ours %d\n", t.reads, n, n_wdl, n_ours);
                }
                ++t.mismatches;
            }
        }

        for (int j = 0; j < n_wdl; j++) {
            const long long k = emitted_ + j;
            const long long src = k * HapticsResampler::kRatio;
            if (src >= fed || memcmp(&out_wdl[j * 2], &history_[src * 2], sizeof(float) * 2) != 0) {
                ++t.not_on_grid;
                continue;
            }
            const long long brought_in = read_of_frame_[src];
            const long long delay = read_index_ - brought_in;
            if (delay == 0) {
                ++t.same_read;
            } else {
                if (delay == 1) ++t.next_read; else ++t.later;
                // Was the frame after it in the same read as it?
                if (src + 1 < fed && read_of_frame_[src + 1] == brought_in) ++t.held_by_cap;
                else ++t.held_by_lookahead;
            }
        }
        emitted_ += n_wdl;

        const long long backlog_after = ready - emitted_;
        if (backlog_after > max_backlog_since_reset_) max_backlog_since_reset_ = backlog_after;
        if (backlog_after > t.max_backlog) t.max_backlog = static_cast<int>(backlog_after);

        t.reads++;
        t.frames_in += n;
        t.frames_out += n_wdl;
        ++read_index_;
    }

    void reset_backlog_record() { max_backlog_since_reset_ = 0; }

private:
    WDL_Resampler wdl_;
    HapticsResampler ours_{};
    std::vector<float> history_;
    std::vector<long long> read_of_frame_;
    long long emitted_ = 0;
    long long read_index_ = 0;
    long long max_backlog_since_reset_ = 0;
};

void print(const char *name, const Totals &t) {
    printf("%s: reads %lld, frames in %lld, out %lld, resets %lld\n", name, t.reads, t.frames_in,
           t.frames_out, t.resets);
    printf("  out in the kept frame's read %lld, one read later %lld, later %lld"
           " (held for the next frame %lld, held by the cap %lld)\n",
           t.same_read, t.next_read, t.later, t.held_by_lookahead, t.held_by_cap);
    printf("  WDL's largest backlog %d; reads that differ: %lld (%lld past kPendingMax);"
           " WDL frames not input frame 16k: %lld\n",
           t.max_backlog, t.mismatches, t.overflow_mismatches, t.not_on_grid);
}

bool check(const char *name, const Totals &t, bool expect_overflow) {
    print(name, t);
    bool ok = t.mismatches == 0 && t.not_on_grid == 0;
    if (!expect_overflow && t.overflow_mismatches != 0) ok = false;
    if (expect_overflow && t.overflow_mismatches == 0) {
        printf("  expected WDL to outgrow kPendingMax here and the two to part\n");
        ok = false;
    }
    if (!ok) printf("  FAIL\n");
    return ok;
}

void do_reset(Pair &p, Totals &t) {
    p.reset();
    p.reset_backlog_record();
    ++t.resets;
}

} // namespace

int main() {
    int failures = 0;

    // Every read size from 1 to 64, each for 2000 reads, with a reset between
    // sizes and one in the middle of each run.
    {
        Totals t;
        Pair p;
        for (int n = 1; n <= 64; n++) {
            do_reset(p, t);
            for (int r = 0; r < 2000; r++) {
                if (r == 1000 + n) do_reset(p, t);
                p.read(n, t);
            }
        }
        if (!check("each size 1..64", t, false)) failures++;
    }

    // Read sizes drawn from 1..64, resets now and then.
    {
        Totals t;
        Pair p;
        for (int r = 0; r < 400000; r++) {
            if (random_between(0, 4999) == 0) do_reset(p, t);
            p.read(random_between(1, 64), t);
        }
        if (!check("random 1..64", t, false)) failures++;
    }

    // What the firmware sees: tud_audio_read() of up to 48 frames. Full speed
    // delivers 48-frame packets with the odd 47 or 49 (a 49 is read as 48 then
    // 1); high speed delivers 6-frame packets, read one or several at a time.
    {
        Totals t;
        Pair p;
        int backlog = 0;
        for (int r = 0; r < 200000; r++) {
            if (random_between(0, 9999) == 0) do_reset(p, t);
            const int pick = random_between(0, 99);
            int packet = 48;
            if (r & 1) packet = 6 * random_between(1, 8);
            else if (pick == 0) packet = 47;
            else if (pick == 1) packet = 49;
            backlog += packet;
            while (backlog > 0) {
                const int n = backlog > 48 ? 48 : backlog;
                p.read(n, t);
                backlog -= n;
            }
        }
        if (!check("USB-like reads", t, false)) failures++;
    }

    // Bursts of reads under four frames, which can emit nothing, then reads of
    // four to seven, which can emit only one each: WDL's backlog builds and
    // drains. Kept within kPendingMax, so the two must still agree.
    {
        Totals t;
        Pair p;
        for (int burst = 0; burst < 20000; burst++) {
            if (random_between(0, 199) == 0) do_reset(p, t);
            const int tiny = random_between(0, 40);
            for (int i = 0; i < tiny; i++) p.read(random_between(1, 3), t);
            const int small = random_between(1, 60);
            for (int i = 0; i < small; i++) p.read(random_between(4, 7), t);
            const int big = random_between(0, 3);
            for (int i = 0; i < big; i++) p.read(random_between(8, 64), t);
        }
        if (!check("tiny-read bursts", t, false)) failures++;
    }

    // Where they part: 1000 one-frame reads leave WDL holding 63 outputs, more
    // than kPendingMax. Reads of four then drain it one per read.
    {
        Totals t;
        Pair p;
        do_reset(p, t);
        for (int i = 0; i < 1000; i++) p.read(1, t);
        for (int i = 0; i < 200; i++) p.read(4, t);
        if (!check("past kPendingMax (expected to part)", t, true)) failures++;
    }

    if (failures) return 1;
    printf("OK\n");
    return 0;
}
