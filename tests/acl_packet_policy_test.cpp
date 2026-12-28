#include "acl_packet_policy.h"

#include <cassert>

using Policy = AclPacketPolicy;

// Model a game sending 78-byte state updates alongside audio. Frame
// boundaries are multiples of 32 samples at 3 kHz.
static void stream(unsigned hz, unsigned bytes, unsigned frames, bool overload) {
    Policy policy;
    policy.connected(0);
    const uint64_t start = 5'000'000;
    assert(policy.change(start, true) == Policy::ONE_SLOT);
    policy.requested(start, Policy::ONE_SLOT);
    policy.completed();

    unsigned controls = 0, audio = 0;
    bool changed = false;
    while (true) {
        const uint64_t control_at = controls * 1'000'000ull / hz;
        const uint64_t audio_at = audio * frames * 32'000ull / 3;
        const uint64_t at = control_at <= audio_at ? control_at : audio_at;
        if (at >= 3'000'000) break;
        if (control_at <= audio_at) {
            policy.queued(start + at, 78, 1);
            ++controls;
        } else {
            policy.queued(start + at, bytes, 1);
            ++audio;
        }
        const auto change = policy.change(start + at, true);
        if (change == Policy::NONE) continue;
        assert(overload && !changed && at < 100'000 && change == Policy::NORMAL);
        policy.requested(start + at, change);
        policy.completed();
        changed = true;
    }
    assert(changed == overload);
    if (overload) {
        assert(policy.change(start + 4'400'000, true) == Policy::NONE);
        assert(policy.change(start + 4'500'000, true) == Policy::ONE_SLOT);
    }
}

int main() {
    stream(500, 142, 1, false); // haptics
    stream(240, 398, 1, false); // single speaker frame
    stream(240, 547, 2, false); // double speaker frame
    stream(400, 547, 2, false);
    stream(500, 547, 2, true);

    Policy p;
    const uint64_t now = 0x100000000ull;
    p.connected(now - 5'000'000);
    p.completed(); // unsolicited event
    assert(p.change(now - 1, true) == Policy::NONE);
    assert(p.change(now, false) == Policy::NONE);
    assert(p.change(now, true) == Policy::ONE_SLOT);
    p.requested(now, Policy::ONE_SLOT);
    p.queued(now + 1, 78, 6); // real backlog even at low estimated demand
    assert(p.change(now + 2, true) == Policy::NONE);
    assert(p.change(now + 500'000, true) == Policy::NORMAL); // no reply
    p.requested(now + 500'000, Policy::NORMAL);
    p.completed(); // no retry storm on rejection
    assert(p.change(now + 500'001, true) == Policy::NONE);
    assert(p.change(now + 1'500'001, true) == Policy::ONE_SLOT);
    p.requested(now + 1'500'001, Policy::ONE_SLOT);
    p.completed();
    assert(p.change(now + 1'500'002, false) == Policy::NORMAL);
    p.connected(now + 1'500'003);
    assert(p.change(now + 6'500'003, false) == Policy::NONE);
    assert(p.change(now + 6'500'003, true) == Policy::ONE_SLOT);
}
