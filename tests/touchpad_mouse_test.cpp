#include "platform.h"
#include <cassert>

static USBGetStateData st;

static void finger(int i, bool down, int x = 0, int y = 0, int index = 1) {
    st.Touch.Finger[i].NotTouching = down ? 0 : 1;
    st.Touch.Finger[i].Index = index;
    st.Touch.Finger[i].FingerX = x;
    st.Touch.Finger[i].FingerY = y;
}
static void tick(uint32_t ms = 4) { now_us += ms * 1000ull; touchpad_mouse_tick(st); }
static void lift() { finger(0, false); finger(1, false); }
static void reset_out() { out = {}; nreports = 0; }

int main() {
    cfg.touchpad_mouse = TouchpadMouseShared;
    cfg.touchpad_mouse_speed = 10;
    touchpad_mouse_on_usb_mount();
    lift(); tick();

    // One finger: relative motion, no motion on the first contact.
    reset_out();
    finger(0, true, 100, 100, 1); tick(); assert(nreports == 0);
    finger(0, true, 104, 103, 1); tick(); assert(total_x > 0 && total_y > 0);
    long px = total_x;
    finger(0, true, 90, 103, 1); tick(); assert(total_x < px);
    lift(); tick(200); // long touch: no tap
    assert(out.buttons == 0);

    // A new finger index never jumps from the old coordinates.
    total_x = total_y = 0;
    finger(0, true, 1800, 900, 2); tick(); assert(total_x == 0 && total_y == 0);
    lift(); tick(300);
    touchpad_mouse_task();

    // Quick still tap -> left click press, then release after the hold time.
    finger(0, true, 500, 500, 3); tick(); finger(0, true, 502, 500, 3); tick();
    lift(); tick(); assert(out.buttons == 0x01);
    now_us += 25000; touchpad_mouse_task(); assert(out.buttons == 0);

    // Two-finger tap -> right click.
    finger(0, true, 500, 500, 4); finger(1, true, 800, 500, 5); tick();
    finger(0, true, 525, 500, 4); finger(1, true, 825, 500, 5); tick();
    lift(); tick(); assert(out.buttons == 0x02);
    now_us += 25000; touchpad_mouse_task(); assert(out.buttons == 0);
    tick(300);

    // Opposing movements cancel for scrolling, but both fingers traveled too far to tap.
    reset_out();
    finger(0, true, 500, 500, 4); finger(1, true, 800, 500, 5); tick();
    finger(0, true, 550, 500, 4); finger(1, true, 750, 500, 5); tick();
    lift(); tick(); assert(nreports == 0);

    // The remaining finger's movement counts even when cursor movement is suppressed.
    finger(0, true, 500, 500, 4); finger(1, true, 800, 500, 5); tick();
    finger(1, false); tick();
    finger(0, true, 550, 500, 4); tick();
    lift(); tick(); assert(nreports == 0);

    // Physical click: left with one finger, right with two; no tap afterwards.
    finger(0, true, 500, 500, 6); st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    st.ButtonPad = 0; tick(); assert(out.buttons == 0);
    lift(); tick(); assert(out.buttons == 0);
    finger(0, true, 500, 500, 7); finger(1, true, 900, 500, 8); st.ButtonPad = 1; tick();
    assert(out.buttons == 0x02);
    st.ButtonPad = 0; lift(); tick(300); assert(out.buttons == 0);

    // A finger touching an already-held physical click must not add a tap.
    reset_out();
    st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    finger(0, true, 500, 500, 7); tick();
    st.ButtonPad = 0; tick(); assert(out.buttons == 0);
    lift(); tick(); assert(nreports == 2);

    // Two fingers moving -> scroll, never cursor motion.
    total_x = total_y = total_wheel = 0;
    finger(0, true, 500, 500, 9); finger(1, true, 900, 500, 10); tick(300);
    for (int i = 1; i <= 10; ++i) {
        finger(0, true, 500, 500 - 10 * i, 9); finger(1, true, 900, 500 - 10 * i, 10); tick();
    }
    assert(total_wheel < 0 && total_x == 0 && total_y == 0);
    const long slow_wheel = total_wheel;
    // Lifting one finger after a scroll does not move the cursor.
    finger(1, false); finger(0, true, 600, 300, 9); tick(); assert(total_x == 0);
    lift(); tick(300);

    // Scroll speed doubles the notches; invert flips the direction.
    auto scroll_up = [](int idx) {
        total_wheel = 0;
        finger(0, true, 500, 500, idx); finger(1, true, 900, 500, idx + 1); tick(300);
        for (int i = 1; i <= 10; ++i) {
            finger(0, true, 500, 500 - 10 * i, idx); finger(1, true, 900, 500 - 10 * i, idx + 1); tick();
        }
        lift(); tick(300);
        return total_wheel;
    };
    cfg.touchpad_mouse_scroll_speed = 20;
    assert(scroll_up(20) < slow_wheel);
    cfg.touchpad_mouse_scroll_invert = 1;
    assert(scroll_up(22) > 0);
    cfg.touchpad_mouse_scroll_speed = 10; cfg.touchpad_mouse_scroll_invert = 0;

    // Acceleration: a fast swipe moves further per unit with more acceleration,
    // and exactly 1:1 (speed 10) with it off.
    auto swipe = [](int idx) {
        total_x = 0;
        finger(0, true, 100, 500, idx); tick();
        for (int i = 1; i <= 10; ++i) { finger(0, true, 100 + 60 * i, 500, idx); tick(); }
        lift(); tick(300);
        // A fast swipe can owe more than one report's worth (127): it is still delivered.
        for (int i = 0; i < 8; ++i) touchpad_mouse_task();
        return total_x;
    };
    cfg.touchpad_mouse_accel = 0;
    assert(swipe(30) == 600);
    cfg.touchpad_mouse_accel = 3;
    const long mild = swipe(31);
    cfg.touchpad_mouse_accel = 10;
    const long strong = swipe(32);
    assert(600 < mild && mild < strong);
    cfg.touchpad_mouse_accel = 3;

    // Tap to click can be turned off.
    cfg.touchpad_mouse_tap_disable = 1; reset_out();
    finger(0, true, 500, 500, 24); tick(); lift(); tick();
    now_us += 25000; touchpad_mouse_task(); assert(nreports == 0);
    cfg.touchpad_mouse_tap_disable = 0;

    // Exclusive mode hides the touchpad from the gamepad report while active.
    cfg.touchpad_mouse = TouchpadMouseExclusive;
    USBGetStateData r{};
    r.Touch.Finger[0].NotTouching = 0; r.ButtonPad = 1;
    touchpad_mouse_filter_report(r);
    assert(r.Touch.Finger[0].NotTouching == 1 && r.ButtonPad == 0);

    // PS + click toggles off: no motion, and the gamepad sees the touchpad again.
    st.ButtonHome = 1; st.ButtonPad = 1; tick(300);
    USBGetStateData r2{}; r2.ButtonPad = 1; touchpad_mouse_filter_report(r2);
    assert(r2.ButtonPad == 0); // The chord itself stays hidden.
    assert(out.buttons == 0);
    st.ButtonHome = 0; st.ButtonPad = 0; tick();
    total_x = 0;
    finger(0, true, 100, 100, 11); tick(); finger(0, true, 200, 100, 11); tick();
    assert(total_x == 0);
    USBGetStateData r3{}; r3.Touch.Finger[0].NotTouching = 0; r3.ButtonPad = 1;
    touchpad_mouse_filter_report(r3);
    assert(r3.Touch.Finger[0].NotTouching == 0 && r3.ButtonPad == 1);
    lift(); tick(300);
    // A quick toggle back on must not also click the mouse.
    reset_out();
    finger(0, true, 100, 100, 11);
    st.ButtonHome = 1; st.ButtonPad = 1; tick();
    st.ButtonHome = 0; st.ButtonPad = 0; tick();
    lift(); tick(); assert(nreports == 0);
    finger(0, true, 100, 100, 12); tick(); finger(0, true, 200, 100, 12); tick();
    assert(total_x > 0);
    lift(); tick(300);

    // Custom toggle button: validation helper accepts valid buttons and rejects ButtonPad / out-of-range.
    static_assert(TOUCHPAD_MOUSE_TOGGLE_BUTTON_DEFAULT == ButtonHome);
    static_assert(touchpad_mouse_toggle_button_valid(DPadNorth));
    static_assert(touchpad_mouse_toggle_button_valid(ButtonHome));
    static_assert(touchpad_mouse_toggle_button_valid(ButtonMute));
    static_assert(touchpad_mouse_toggle_button_valid(ButtonRightPaddle));
    static_assert(touchpad_mouse_toggle_button_valid(Disable));
    static_assert(!touchpad_mouse_toggle_button_valid(ButtonPad));
    static_assert(!touchpad_mouse_toggle_button_valid(Disable + 1));
    static_assert(!touchpad_mouse_toggle_button_valid(0xFF));

    // Changing toggle button to Mute: PS + click acts as a normal click, Mute + click toggles mouse.
    cfg.touchpad_mouse_toggle_button = ButtonMute;
    reset_out();
    st.ButtonHome = 1; st.ButtonPad = 1; tick(300);
    assert(out.buttons == 0x01); // Did not toggle; acted as left click.
    st.ButtonHome = 0; st.ButtonPad = 0; tick();
    assert(out.buttons == 0);

    reset_out();
    st.ButtonMute = 1; st.ButtonPad = 1; tick(300);
    assert(nreports == 0);
    USBGetStateData r_mute{}; r_mute.ButtonPad = 1; touchpad_mouse_filter_report(r_mute);
    assert(r_mute.ButtonPad == 0);
    st.ButtonMute = 0; st.ButtonPad = 0; tick();
    total_x = 0;
    finger(0, true, 100, 100, 40); tick(); finger(0, true, 200, 100, 40); tick();
    assert(total_x == 0); // Toggled off by Mute + click.
    lift(); tick(300);

    // Disabling the toggle shortcut while toggled off automatically re-enables the mouse.
    cfg.touchpad_mouse_toggle_button = Disable;
    tick();
    total_x = 0;
    finger(0, true, 100, 100, 41); tick(); finger(0, true, 200, 100, 41); tick();
    assert(total_x > 0);
    lift(); tick(300);
    reset_out();
    st.ButtonMute = 1; st.ButtonPad = 1; tick(300);
    assert(out.buttons == 0x01); // Toggle disabled: acts as normal click.
    st.ButtonMute = 0; st.ButtonPad = 0; tick();
    assert(out.buttons == 0);
    cfg.touchpad_mouse_toggle_button = TOUCHPAD_MOUSE_TOGGLE_BUTTON_DEFAULT;

    // Backed-up endpoint: motion accumulates and is delivered on retry.
    total_x = 0; ready = false;
    finger(0, true, 100, 100, 13); tick(); finger(0, true, 140, 100, 13); tick();
    assert(total_x == 0);
    ready = true; touchpad_mouse_task(); assert(total_x > 0);
    lift(); tick(300);

    // A touch that ends while the endpoint is busy still delivers its whole movement.
    total_x = 0; ready = false;
    finger(0, true, 100, 100, 15); tick(); finger(0, true, 101, 100, 15); tick();
    finger(0, true, 102, 100, 15); tick(); lift(); tick(300);
    assert(total_x == 0);
    ready = true; touchpad_mouse_task(); assert(total_x == 2);

    // A busy endpoint retains both edges of each click, in order.
    reset_out(); ready = false;
    finger(0, true, 500, 500, 16); st.ButtonPad = 1; tick();
    st.ButtonPad = 0; lift(); tick();
    finger(0, true, 500, 500, 17); finger(1, true, 900, 500, 18); st.ButtonPad = 1; tick();
    st.ButtonPad = 0; lift(); tick();
    assert(nreports == 0);
    ready = true; report_accepted = false; touchpad_mouse_task(); assert(nreports == 0);
    report_accepted = true;
    touchpad_mouse_task(); assert(nreports == 1 && out.buttons == 0x01);
    touchpad_mouse_task(); assert(nreports == 2 && out.buttons == 0);
    touchpad_mouse_task(); assert(nreports == 3 && out.buttons == 0x02);
    touchpad_mouse_task(); assert(nreports == 4 && out.buttons == 0);
    touchpad_mouse_task(); assert(nreports == 4);

    // A physical press and release during a tap pulse are a separate click.
    reset_out();
    finger(0, true, 500, 500, 19); tick(); lift(); tick(); assert(out.buttons == 0x01);
    st.ButtonPad = 1; tick();
    st.ButtonPad = 0; tick(); assert(nreports == 1);
    now_us += 25000; touchpad_mouse_task(); assert(nreports == 2 && out.buttons == 0);
    touchpad_mouse_task(); assert(nreports == 3 && out.buttons == 0x01);
    touchpad_mouse_task(); assert(nreports == 4 && out.buttons == 0);

    // Even after the edge queue fills, report the current physical button state.
    reset_out();
    st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    ready = false;
    st.ButtonPad = 0; tick();
    for (int i = 0; i < 4; ++i) {
        st.ButtonPad = 1; tick();
        st.ButtonPad = 0; tick();
    }
    ready = true;
    for (int i = 0; i < 8; ++i) touchpad_mouse_task();
    assert(nreports == 9 && out.buttons == 0x01);
    touchpad_mouse_task(); assert(nreports == 10 && out.buttons == 0);

    // A USB suspend during a drag owes the same host a release on resume.
    reset_out();
    st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    suspended = true; touchpad_mouse_task();
    st.ButtonPad = 0; tick();
    suspended = false; ready = false;
    touchpad_mouse_task(); assert(nreports == 1);
    ready = true;
    touchpad_mouse_task(); assert(nreports == 2 && out.buttons == 0);
    touchpad_mouse_task(); assert(nreports == 2);

    // A new press on resume must follow the release owed for the old press.
    reset_out();
    st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    suspended = true; touchpad_mouse_on_usb_suspend();
    st.ButtonPad = 0; tick();
    suspended = false; ready = false;
    st.ButtonPad = 1; tick(); assert(nreports == 1);
    ready = true;
    touchpad_mouse_task(); assert(nreports == 2 && out.buttons == 0);
    touchpad_mouse_task(); assert(nreports == 3 && out.buttons == 0x01);
    st.ButtonPad = 0; tick(); assert(nreports == 4 && out.buttons == 0);

    // A fresh USB configuration has no button state to release.
    st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    suspended = true; touchpad_mouse_on_usb_suspend();
    st.ButtonPad = 0; tick();
    suspended = false; touchpad_mouse_on_usb_mount();
    reset_out(); touchpad_mouse_task(); assert(nreports == 0);

    // Turning the feature off cancels motion and retries only the owed release.
    finger(0, true, 100, 100, 14); st.ButtonPad = 1; tick(); assert(out.buttons == 0x01);
    reset_out(); ready = false;
    finger(0, true, 200, 100, 14); tick();
    cfg.touchpad_mouse = TouchpadMouseOff;
    st.ButtonPad = 0; lift(); tick();
    touchpad_mouse_task(); assert(nreports == 0);
    ready = true; report_accepted = false;
    touchpad_mouse_task(); assert(nreports == 0);
    report_accepted = true;
    touchpad_mouse_task();
    assert(nreports == 1 && out.buttons == 0 && out.x == 0 && out.y == 0 && out.wheel == 0 && out.pan == 0);
    touchpad_mouse_task(); assert(nreports == 1);

    // While off, new input is untouched and generates no mouse reports.
    reset_out();
    finger(0, true, 100, 100, 14); tick(); finger(0, true, 300, 100, 14); tick();
    assert(nreports == 0);
    USBGetStateData r4{}; r4.ButtonPad = 1; touchpad_mouse_filter_report(r4); assert(r4.ButtonPad == 1);

    // Enabling the feature still requires a mount if the collection was absent.
    touchpad_mouse_on_usb_mount();
    cfg.touchpad_mouse = TouchpadMouseShared;
    st.ButtonPad = 1; tick(); touchpad_mouse_task(); assert(nreports == 0);
    return 0;
}
