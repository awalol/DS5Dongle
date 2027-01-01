#pragma once

#include <cstdint>

constexpr uint8_t DOCK_REPORT_ID = 0xFC;

// Only complete controller samples advance the filter. No polling timer, heap,
// or USB I/O on the Bluetooth path. All access is on the polling core.
class DockEvents {
public:
    // The new BT link normally precedes the full USB device. Only the
    // interrupt-channel open can arm a notification, never a USB mount.
    void link_opened(bool returning, bool wait_for_mount) {
        link_closed();
        if (returning) link = wait_for_mount ? WaitForUSB : WaitForInput;
    }

    void link_closed() {
        link = NoLinkEvent;
        invalidate();
    }

    void mounted(bool keyboard_only, bool enabled) {
        invalidate();
        sequence = 0;
        if (link == WaitForUSB && !keyboard_only)
            link = enabled ? WaitForInput : NoLinkEvent;
    }

    void invalidate() {
        state = Unknown;
        pending = false;
        if (link != WaitForUSB) link = NoLinkEvent;
    }

    void sample(bool contact, uint32_t now_us) {
        if (state == Unknown) {
            // Connecting in the cradle is not a placement. Require a stable
            // removal before arming, and suppress that first removal too.
            state = contact ? WaitForRemoval : Ready;
            last_contact = contact;
            since = now_us;
            if (link == WaitForInput) {
                link = Reconnected;
                enqueue(now_us);
            }
            return;
        }
        if (contact != last_contact) {
            last_contact = contact;
            since = now_us;
            return;
        }
        const uint32_t elapsed = now_us - since;
        if (contact) {
            if (state != Ready || elapsed < 1'000'000) return;
            state = Docked;
        } else {
            if (state == Ready || elapsed < 200'000) return;
            const bool initial = state == WaitForRemoval;
            state = Ready;
            if (initial) return;
        }
        link = NoLinkEvent;
        enqueue(now_us);
    }

    bool has_pending() const { return pending; }
    bool idle() const { return state == Ready && !last_contact; }

    template<class Send>
    void try_send(uint64_t now_us, uint32_t max_age_us, Send send) {
        if (!pending) return;
        // Give the host a moment to reopen its reader after enumeration.
        // The first possible placement is later (1 s).
        const uint32_t delay = link == Reconnected ? 350'000 : 0;
        const uint32_t age = uint32_t(now_us) - confirmed_at;
        if (age < delay) return;
        if (age - delay >= max_age_us) {
            pending = false;
            if (link == Reconnected) link = NoLinkEvent;
            return;
        }
        // Don't publish an old edge while a possible reversal is settling.
        if (link != Reconnected && last_contact != (state == Docked)) return;
        uint8_t payload[7];
        encode(payload);
        if (send(payload, sizeof(payload))) {
            pending = false;
            if (link == Reconnected) sent_at = now_us;
        }
    }

    // GET_REPORT(Input) can recover the same sequence for a late reader.
    // Never replay an edge or keep a notification across a USB session.
    bool recent_reconnect(uint64_t now_us, uint8_t *payload) const {
        if (link != Reconnected || pending || now_us - sent_at >= 5'000'000) return false;
        encode(payload);
        return true;
    }

private:
    void enqueue(uint32_t now_us) {
        ++sequence;
        pending = true;
        confirmed_at = now_us;
    }

    void encode(uint8_t *data) const {
        data[0] = 1;
        data[1] = link == Reconnected ? 2 : uint8_t(state == Docked);
        data[2] = 0;
        for (unsigned i = 0; i < 4; ++i) data[i + 3] = uint8_t(sequence >> (8 * i));
    }

    enum Link : uint8_t { NoLinkEvent, WaitForUSB, WaitForInput, Reconnected };
    Link link = NoLinkEvent;
    uint64_t sent_at = 0;
    enum State : uint8_t { Unknown, WaitForRemoval, Ready, Docked };
    State state = Unknown;
    bool last_contact = false;
    bool pending = false;
    uint32_t since = 0;
    uint32_t confirmed_at = 0;
    uint32_t sequence = 0;
};

inline DockEvents dock_events;
