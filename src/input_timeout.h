#pragma once

#include <cstdint>

#include "utils.h"

// The Bluetooth link can take up to 20 seconds to be declared lost. Until then the host
// would keep seeing the last report, with every button that was held in it.
class InputTimeout {
public:
    static constexpr uint32_t TIMEOUT_US = 500'000;

    void on_report(uint32_t now_us) {
        last_us = now_us;
        waiting = true;
    }

    void stop() { waiting = false; }

    bool overdue(uint32_t now_us) const {
        return waiting && now_us - last_us >= TIMEOUT_US;
    }

    // True once each time the reports stop.
    bool expired(uint32_t now_us) {
        if (!overdue(now_us)) return false;
        waiting = false;
        return true;
    }

private:
    uint32_t last_us = 0;
    bool waiting = false;
};

// Battery, timestamps and status bits keep their last values.
inline void release_inputs(USBGetStateData &report) {
    report.LeftStickX = report.LeftStickY = 0x80;
    report.RightStickX = report.RightStickY = 0x80;
    report.TriggerLeft = report.TriggerRight = 0;
    report.DPad = None;
    report.ButtonSquare = report.ButtonCross = report.ButtonCircle = report.ButtonTriangle = 0;
    report.ButtonL1 = report.ButtonR1 = report.ButtonL2 = report.ButtonR2 = 0;
    report.ButtonCreate = report.ButtonOptions = report.ButtonL3 = report.ButtonR3 = 0;
    report.ButtonHome = report.ButtonPad = report.ButtonMute = 0;
    report.ButtonLeftFunction = report.ButtonRightFunction = 0;
    report.ButtonLeftPaddle = report.ButtonRightPaddle = 0;
    report.AngularVelocityX = report.AngularVelocityY = report.AngularVelocityZ = 0;
    report.Touch.Finger[0].NotTouching = report.Touch.Finger[1].NotTouching = 1;
}
