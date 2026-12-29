#include <cassert>
#include <cstdint>
#include <cstring>
#include "button_remap.h"
#include "button_utils.h"
#include "config.h"
#include "utils.h"

static_assert(offsetof(Button, stick_remap) == 99);
static_assert(offsetof(Button, stick_threshold) == 107);
static_assert(offsetof(Button, stick_hold_mask) == 115);
static_assert(offsetof(Button, stick_remap_present) == 116);
static_assert(sizeof(ConfigStorage) <= 256);
static_assert(TOUCHPAD_REMAP_REPORT_SIZE == 37);
static_assert(REMAP_REPORT_SIZE == 55);

static unsigned map_reads;

Button &get_button() {
    ++map_reads;
    static Button button{};
    return button;
}

static USBGetStateData make_report(uint8_t lx = 128, uint8_t ly = 128,
                                   uint8_t rx = 128, uint8_t ry = 128) {
    USBGetStateData report{};
    report.LeftStickX = lx;
    report.LeftStickY = ly;
    report.RightStickX = rx;
    report.RightStickY = ry;
    report.DPad = None;
    report.Touch.Finger[0].NotTouching = 1;
    report.Touch.Finger[1].NotTouching = 1;
    return report;
}

static USBGetStateData apply(USBGetStateData report, uint32_t now_ms) {
    button_remap_apply(report, now_ms);
    return report;
}

static void reset_button() {
    auto &button = get_button();
    for (uint8_t source = 0; source < BUTTON_REMAP_COUNT; ++source) {
        button.button_remap[source] = source;
    }
    memset(button.touchpad_remap, Disable, sizeof(button.touchpad_remap));
    memset(button.stick_remap, Disable, sizeof(button.stick_remap));
    memset(button.stick_threshold, STICK_REMAP_THRESHOLD_DEFAULT, sizeof(button.stick_threshold));
    button.stick_hold_mask = 0;
    button.stick_remap_present = STICK_REMAP_MARKER;
    button_remap_reset();
}

static void check_identity() {
    // Cycle every byte through every bit pattern, including all D-pad
    // nibbles, both triggers, Edge buttons, touch, motion and timestamps.
    for (unsigned n = 0; n < 256; ++n) {
        USBGetStateData input{};
        auto *bytes = reinterpret_cast<unsigned char *>(&input);
        for (unsigned i = 0; i < sizeof(input); ++i) bytes[i] = (n + 73 * i) & 0xff;
        const auto report = apply(input, n);
        assert(memcmp(&report, &input, sizeof(input)) == 0);
    }
}

int main() {
    reset_button();
    auto &button = get_button();

    // Unassigned stick directions leave neutral and full-deflection reports untouched.
    const auto full_up = make_report(128, 0);
    const auto unchanged = apply(full_up, 0);
    assert(memcmp(&full_up, &unchanged, sizeof(full_up)) == 0);

    // Left stick Up at 95% (press = 121, release = 109) -> L3 single pulse (60 ms).
    button.stick_remap[0] = ButtonL3;
    button.stick_threshold[0] = 95;

    // Below threshold (128 - 8 = 120 < 121): does not trigger.
    assert(!apply(make_report(128, 8), 100).ButtonL3);
    // Crosses threshold (128 - 7 = 121 >= 121): triggers L3 pulse while keeping stick axis intact.
    const auto triggered = apply(make_report(128, 7), 100);
    assert(triggered.ButtonL3);
    assert(triggered.LeftStickY == 7);
    assert(triggered.LeftStickX == 128);
    // Still within pulse window at +59 ms.
    assert(apply(make_report(128, 0), 159).ButtonL3);
    // Pulse expires at +60 ms even while stick remains pushed all the way forward.
    assert(!apply(make_report(128, 0), 160).ButtonL3);
    assert(!apply(make_report(128, 0), 500).ButtonL3);

    // Hysteresis: easing back to 110 (>= release 109) then pushing forward again does not re-trigger.
    assert(!apply(make_report(128, 18), 510).ButtonL3);
    assert(!apply(make_report(128, 0), 520).ButtonL3);

    // Dropping below release threshold (128 - 20 = 108 < 109) re-arms; next push fires once again.
    assert(!apply(make_report(128, 20), 530).ButtonL3);
    assert(apply(make_report(128, 0), 540).ButtonL3);
    // Quick flick back to center still completes the 60 ms pulse.
    assert(apply(make_report(128, 128), 599).ButtonL3);
    assert(!apply(make_report(128, 128), 600).ButtonL3);

    // uint32_t millisecond wrap-around during pulse.
    assert(apply(make_report(128, 0), 0xFFFFFFF0u).ButtonL3);
    assert(apply(make_report(128, 0), 0x0000002Bu).ButtonL3); // +59 ms
    assert(!apply(make_report(128, 0), 0x0000002Cu).ButtonL3); // +60 ms

    // 100% threshold works on positive axes (Down/Right max deflection is 255 - 128 = 127).
    reset_button();
    button.stick_remap[1] = ButtonCross; // Left stick Down
    button.stick_threshold[1] = 100;
    button.stick_remap[3] = ButtonCircle; // Left stick Right
    button.stick_threshold[3] = 100;
    button.stick_remap[6] = ButtonSquare; // Right stick Left
    button.stick_threshold[6] = 100;
    button.stick_remap[7] = ButtonTriangle; // Right stick Right
    button.stick_threshold[7] = 100;

    assert(!apply(make_report(128, 254), 1000).ButtonCross);
    assert(apply(make_report(128, 255), 1010).ButtonCross);
    assert(!apply(make_report(254, 128), 1010).ButtonCircle);
    assert(apply(make_report(255, 128), 1020).ButtonCircle);
    assert(!apply(make_report(128, 128, 2, 128), 1020).ButtonSquare);
    assert(apply(make_report(128, 128, 0, 128), 1030).ButtonSquare);
    assert(!apply(make_report(128, 128, 254, 128), 1030).ButtonTriangle);
    assert(apply(make_report(128, 128, 255, 128), 1040).ButtonTriangle);

    // Minimum threshold (10%: press = 13, release = 7) triggers early and releases near center.
    reset_button();
    button.stick_remap[4] = ButtonR3; // Right stick Up
    button.stick_threshold[4] = 10;
    assert(!apply(make_report(128, 128, 128, 116), 2000).ButtonR3); // deflection 12
    assert(apply(make_report(128, 128, 128, 115), 2010).ButtonR3);  // deflection 13
    assert(!apply(make_report(128, 128, 128, 115), 2070).ButtonR3); // pulse done
    assert(!apply(make_report(128, 128, 128, 128), 2080).ButtonR3); // re-armed at center
    assert(apply(make_report(128, 128, 128, 115), 2090).ButtonR3);  // fires again

    // Hold mode stays pressed past pulse duration and releases below hysteresis threshold.
    reset_button();
    button.stick_remap[0] = ButtonL3;
    button.stick_threshold[0] = 50; // press = 64, release = 52
    button.stick_hold_mask = 1u << 0;
    assert(!apply(make_report(128, 65), 3000).ButtonL3); // deflection 63 < 64
    assert(apply(make_report(128, 64), 3010).ButtonL3);  // deflection 64 >= 64
    assert(apply(make_report(128, 0), 5000).ButtonL3);   // held well past 60 ms
    assert(apply(make_report(128, 76), 5010).ButtonL3);  // deflection 52 >= release 52
    assert(!apply(make_report(128, 77), 5020).ButtonL3); // deflection 51 < release 52

    // Disabling physical L3 still lets Left Stick Up output L3.
    reset_button();
    button.button_remap[ButtonL3] = Disable;
    button.stick_remap[0] = ButtonL3;
    button.stick_threshold[0] = 80;
    auto physical_l3 = make_report(128, 128);
    physical_l3.ButtonL3 = 1;
    assert(!apply(physical_l3, 6000).ButtonL3);
    assert(apply(make_report(128, 0), 6010).ButtonL3);

    // button_remap_reset clears active pulses and latches.
    button_remap_reset();
    assert(!apply(make_report(128, 128), 6020).ButtonL3);

    // Compare the full remapper and the validated identity path. Re-enable
    // each type of mapping in its last slot to catch stale passthrough.
    reset_button();
    check_identity();
    button_remap_configured();
    const auto reads = map_reads;
    check_identity();
    assert(map_reads == reads);

    button.button_remap[ButtonRightPaddle] = ButtonL2;
    button_remap_configured();
    auto paddle = make_report();
    paddle.ButtonRightPaddle = 1;
    const auto mapped = apply(paddle, 7000);
    assert(mapped.ButtonL2 && !mapped.ButtonRightPaddle && mapped.TriggerLeft == 0);

    reset_button();
    button_remap_configured();
    button.touchpad_remap[TOUCHPAD_REMAP_COUNT - 1] = ButtonCross;
    button_remap_configured();
    auto click = make_report();
    click.ButtonPad = 1;
    click.Touch.Finger[1].NotTouching = 0;
    click.Touch.Finger[1].FingerX = 960;
    click.Touch.Finger[1].FingerY = 540;
    const auto touched = apply(click, 7100);
    assert(touched.ButtonCross && !touched.ButtonPad);

    reset_button();
    button_remap_configured();
    button.stick_remap[STICK_REMAP_COUNT - 1] = ButtonR2;
    button_remap_configured();
    assert(!apply(make_report(128, 128, 248), 7200).ButtonR2);
    assert(apply(make_report(128, 128, 249), 7201).ButtonR2);
    reset_button();
    button_remap_configured();
    check_identity();
}
