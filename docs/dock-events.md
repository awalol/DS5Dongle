# Dock Events v1

The dongle reports confirmed dock changes and Bluetooth reconnections to listening applications.
The setting defaults to off. Enable **Dock Events** in **USB & System → Power & dock**,
save to flash if desired, then **Reconnect USB**. Reconnect again after disabling it.
The configurator can be closed after setup.

## Read the events

Use the same Python environment as the configuration tool (`pip install hidapi`).
Run the following command in two terminals to compare independent readers.
Both can start while the dongle is showing only the wake keyboard. Each
process reopens the interface automatically, prints events to stdout and
sends status messages to stderr. Stop it with Ctrl+C.

```sh
python tools/dock_events.py
```

Start with the connected controller off the dock. Place it on the dock for
over a second, then remove it for over 200 ms. To observe both edges without
the PC sleeping or the link closing, temporarily turn off **Suspend host PC on dock**
and **Disconnect on dock**. Those preferences are independent of event delivery.

To test OnReconnect, leave **Suspend host PC on dock** off and enable
**Disconnect on dock**. Place the controller on the dock for at least 3 s,
remove it and press PS once. The reader should show `DOCKED`, wait for the
device to return, then show `RECONNECTED`. Both can have sequence 1 in
different USB sessions. The dongle cannot observe a removal while disconnected.

Open the vendor application collection with usage page `0xFF31` and usage `0x74`
on the DualSense or Edge device. On Windows use shared HID reads. On Linux
use hidraw with read access to the interface and filter by report ID because
media keys and mouse reports can share it. A blocking read or asynchronous
read is sufficient. The event collection has no output or feature reports.

| Offset including ID | Bytes | Meaning |
| --- | --- | --- |
| 0 | 1 | Report ID `0xFC` |
| 1 | 1 | Protocol version `1` |
| 2 | 1 | `0` = OnUndock (`UNDOCKED`), `1` = OnDock (`DOCKED`), `2` = OnReconnect (`RECONNECTED`) |
| 3 | 1 | Reserved, zero |
| 4–7 | 4 | Unsigned little-endian sequence, first change is 1 |

If a session begins with a placement and removal, those events produce
`FC 01 01 00 01 00 00 00` and `FC 01 00 00 02 00 00 00`.
An initial reconnection produces `FC 01 02 00 01 00 00 00`. Compare event
codes explicitly. Ignore unknown codes, other IDs, unsupported versions,
invalid lengths, nonzero reserved bytes and duplicate sequences.
Sequence numbers wrap modulo 2³². Reopen the device and reset duplicate tracking
after USB re-enumeration. A late reader can miss an event. Silence gives no
information about the current physical state.

## OnReconnect

The controller must open an incoming Bluetooth HID interrupt channel and
provide a complete gamepad input once the full USB profile is ready. This
includes turning a previously paired controller on with PS after a dongle
restart. A dock cycle is optional. Pairing with PS + Share, pressing PS
while connected, an input gap, USB resume and **Reconnect USB** alone do
not arm this event. The event carries no information about the cause of
the preceding disconnect or the controller's current dock position.

The dongle waits 350 ms after that first input before attempting one
notification. A reader that needs time to reopen can issue HID
`GET_REPORT(Input, 0xFC)` on the same vendor collection once on open.
For 5 s after submission this returns the same reconnect report, including
its sequence. The first subsequent dock edge, input timeout, link loss,
USB suspend or remount clears it sooner. An empty snapshot has a zero
version byte. Older firmware may reject the request. Deduplicate the
snapshot and live input per USB session. The request does not consume
the event for other readers. The Python reader uses this fallback when
the installed hidapi binding supports `get_input_report`.

Bit 1 of payload byte 4 in the gamepad status feature report `0xF9`
advertises OnReconnect support. Ignore unrelated capability bits.
The existing **Dock Events** switch controls all three events.

## Timing and delivery

- Only complete Bluetooth input frames bearing the controller's DockDetect bit
  count toward the 1 s placement interval. USB charging alone does not count.
  A removal must remain stable for 200 ms. A shorter dip cannot emit a second
  placement. Connecting while docked requires a stable removal to arm alerts.
- Bluetooth loss, a 500 ms input gap, USB suspension or a new USB session
  invalidates the observation and any pending change. None generates a removal.
  A new USB session also resets the sequence.
- Native sleep and disconnect use their own 2 s threshold. Sleep switches to a
  temporary USB profile. Applications cannot assume they will receive a removal
  or have a guaranteed time window to finish work before sleep.
- The firmware attempts a send after input, mouse, media, audio and Bluetooth
  processing. It keeps only the latest pending change in RAM, discards it
  after 500 ms of send attempts, and never waits for an application.
  Missing sequences are possible.
- The normal USB profile shares IN endpoint `0x88` (8 bytes) with media and
  mouse reports when present. Its interval is 10 ms, or 1 ms with the mouse.
  Dock Events alone exposes EP8 without a keyboard or mouse. The host can poll
  the endpoint in idle periods. No periodic dock reports are generated.

## Configuration compatibility

The packed v5 body is 43 bytes. Zero-based byte 41 is the setting and byte 42
is a presence marker of 1. These offsets exclude the report ID and the update
command. A missing marker on a config read indicates older firmware. The
firmware preserves the previous setting on short or zero-padded legacy writes.
All earlier offsets and the start of the button settings are unchanged.
