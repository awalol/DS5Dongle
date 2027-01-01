#!/usr/bin/env python3
"""Follow one dongle across USB profile changes. Requires the hidapi package."""
import struct
import sys
import time

from config_tool import PIDS, VID, _load_hid

EVENTS = ('UNDOCKED', 'DOCKED', 'RECONNECTED')


def decode(report):
    if len(report) != 8:
        return None
    report_id, version, state, reserved, seq = struct.unpack('<BBBBI', bytes(report))
    if report_id != 0xFC or version != 1 or state >= len(EVENTS) or reserved:
        return None
    return seq, EVENTS[state]


def recent_reconnect(device):
    """Recover an early notification after the OS exposes the new handle."""
    read = getattr(device, 'get_input_report', None)
    if not read:
        return None
    try:
        event = decode(read(0xFC, 8))
    except (OSError, ValueError):
        return None  # Older firmware only supports interrupt reads.
    return event if event and event[1] == 'RECONNECTED' else None


def listen(hid):
    paths = {d['path'] for d in hid.enumerate(VID)
             if d['product_id'] in PIDS and d.get('usage_page') == 0xFF31 and d.get('usage') == 0x74}
    if not paths:
        raise OSError('Dock Events interface unavailable')
    if len(paths) != 1:
        sys.exit(f'Found {len(paths)} Dock Events interfaces. Connect only one dongle.')
    device = hid.device()
    device.open_path(paths.pop())
    try:
        print('Listening for dock changes and reconnections. Press Ctrl+C to stop.', file=sys.stderr, flush=True)
        event = recent_reconnect(device)
        last = None
        while True:
            if event is not None and event[0] != last:
                last = event[0]
                print(f'{last} {event[1]}', flush=True)
            # Block on incoming reports. A shared hidraw interface may also
            # carry media keys and mouse movement. Never log those reports.
            event = decode(device.read(64))
    finally:
        device.close()


def follow(hid):
    waiting = False
    while True:
        try:
            listen(hid)
        except (OSError, ValueError):
            if not waiting:
                print('Waiting for the dongle. Enable Dock Events and reconnect USB if needed.',
                      file=sys.stderr, flush=True)
            waiting = True
            time.sleep(0.25)


if __name__ == '__main__':
    try:
        follow(_load_hid())
    except KeyboardInterrupt:
        pass
