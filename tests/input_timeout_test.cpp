#include <cassert>
#include <cstring>

#include "input_timeout.h"

static void test_timeout() {
    InputTimeout timeout;
    assert(!timeout.expired(10'000'000)); // no report yet

    // The clock wraps between the last report and the timeout.
    const uint32_t start = 0xFFFFFF00;
    timeout.on_report(start);
    assert(!timeout.expired(start + 499'999));
    assert(timeout.expired(start + 500'000));
    assert(!timeout.expired(start + 900'000)); // only once

    timeout.on_report(start + 1'000'000);
    assert(!timeout.expired(start + 1'000'001));
    assert(timeout.expired(start + 1'500'000));

    timeout.on_report(0);
    timeout.stop();
    assert(!timeout.expired(1'000'000));
}

static void test_release() {
    USBGetStateData held;
    memset(&held, 0xFF, sizeof(held));
    held.Touch.Finger[0].NotTouching = held.Touch.Finger[1].NotTouching = 0;
    held.PowerPercent = 7;
    held.SensorTimestamp = 12345;
    USBGetStateData report = held;
    release_inputs(report);

    const auto *bytes = reinterpret_cast<const uint8_t *>(&report);
    const uint8_t idle[] = {0x80, 0x80, 0x80, 0x80, 0, 0};
    assert(memcmp(bytes, idle, sizeof(idle)) == 0);
    assert(bytes[7] == 0x08 && bytes[8] == 0 && (bytes[9] & 0xF7) == 0);
    assert(report.AngularVelocityX == 0 && report.AngularVelocityY == 0 && report.AngularVelocityZ == 0);
    assert(report.Touch.Finger[0].NotTouching && report.Touch.Finger[1].NotTouching);

    assert(report.PowerPercent == 7 && report.SensorTimestamp == 12345);
    assert(memcmp(bytes + 41, reinterpret_cast<const uint8_t *>(&held) + 41, sizeof(held) - 41) == 0);
}

int main() {
    test_timeout();
    test_release();
}
