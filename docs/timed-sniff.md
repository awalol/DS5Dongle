# Brief Bluetooth sniff mode around the 2.56 s input pause

In [#332](https://github.com/awalol/DS5Dongle/issues/332), leaving sniff
mode on cut the input rate sharply. We tried switching for about 30 ms
around each predicted pause. On one Waveshare, the median longest USB
gap per cycle fell from **14 to 8 ms** with **0.8% fewer fresh reports/s**.
The dongle also spent more time a few milliseconds behind a simultaneous
cable connection. Whether a game gets button changes sooner is still open.

Only the pause timing is predicted. All button states come from the controller.

## Two runs with a cable for comparison

One standard DualSense (hardware `0x0313`, software `0x0630`) was connected
by Bluetooth to a Waveshare RP2350B-Plus-W and by a second USB cable to the
same Linux host. We compared USB completion times on the two buses while
pressing and releasing R2. Each run had five normal cycles, twelve timed
cycles and five more normal cycles on the same connection.

| Waveshare USB input | Normal | Timed sniff |
|---|---:|---:|
| Cycles with any gap over 10.5 ms | 20/20 | 1/24 |
| Median longest gap per cycle | 14.00 ms | 8.00 ms |
| Worst gap | 15.00 ms | 11.00 ms |
| Fresh reports/s | 781 | 775 |
| Mean wait for the next report | 0.759 ms | 0.756 ms |
| Mean reports in the 100 ms around the forecast | 68.55 | 58.38 |
| Mean gaps of about 3–4 ms in those 100 ms | 0.75 | 6.04 |
| Mean gaps of about 7–10 ms in those 100 ms | 0 | 1.50 |
| Fresh reports/s in the other 2.46 s | 785 | 783 |

The switch trades a long silence for several shorter intervals. Counting
only time until the next USB report misses a second effect.

### How current was the latest report?

The two paths share a 32-bit report counter. All 122,464 positions in
the overlapping ranges appeared exactly once after merging by counter.
At any instant we can therefore ask whether the cable had already
delivered a higher report number at least 5 ms earlier. Sum the time
this condition holds, even if R2 stays still. Repeat at 10 ms.

| Average per 2,560 ms cycle | Normal | Timed sniff |
|---|---:|---:|
| Newer report already on the cable for ≥5 ms | 8.01 ms | 14.65 ms |
| Newer report already on the cable for ≥10 ms | 2.56 ms | 1.79 ms |
| Share of time with motion timestamp over 10 ms older than usual | 0.264% | 0.356% |

The first two rows overlap. Both runs showed more time above 5 ms and
less above 10 ms. For example, in run B, cycle 2, the cable delivered
report N at +4.159 ms. At +9.166 ms the radio path delivered N−2. It
delivered N+1 at +16.166 ms. R2 stayed down throughout that sequence.

Across both recordings, all 315 observed R2 presses and 314 releases
matched in order, including 27 changes outside the complete cycles.
Only **seven** cable changes fell within ±15 ms of a forecast. Three
observations illustrate why timing the actual change matters.

| Run B, times relative to the forecast | Cable | Via dongle | Difference |
|---|---:|---:|---:|
| Normal release, cycle 13 | −3.889 ms | +7.852 ms | +11.741 ms |
| Timed press, cycle 0 | +0.169 ms | +3.041 ms | +2.872 ms |
| First pressure ≥128/255 on that same press | +4.168 ms | +15.041 ms | +10.873 ms |

The normal release and timed press occurred at different points in
different cycles. The cable usually sampled every 4 ms.
Neither path dates physical contact. The shortest observed interval
between changes was 64 ms, so taps contained within a pause remain untested.

## Timing procedure

We used an instrumented build based on [`fcf8561`](https://github.com/awalol/DS5Dongle/commit/fcf8561d68d581a5febeff1648a21f9ca030b4d8)
with early USB submission, a fixed 27-channel map and a host interface
to issue HCI commands and read events. Stock builds lack this interface.
The pad was Central. Real-Time mode, one-slot ACL (`0x3318`) and link
policy `0x0001` stayed in effect. Both R2 runs had no output traffic
or replaced USB reports.

1. Read input continuously. In [USB state](../src/utils.h) reports
   (ID `0x01` at byte 0), read the counter at byte 12, sensor timestamp
   at 28 and device timestamp at 49. Take little-endian 32-bit deltas modulo 2³².
   Both clocks advance 3,000 ticks/ms. With a second cable, check counter
   continuity across both paths before measuring the radio path alone.
2. During 15 s of calibration find four device clock steps over 10.5 ms
   whose **starts** are 2,560 ± 4 ms apart. Require one matching host
   gap over 10.5 ms within eight reports of each step and starts
   2,560 ± 7 ms apart on the host. Forecast from the last host gap
   start in fixed 2,560 ms increments. Skip a cycle if needed to leave
   at least 250 ms before the first target. Use the host reader for
   scheduling, then USB completion times for the comparisons.
3. Start link checks 41.5 ms before the forecast. Issue HCI Sniff Mode
   (`0x0803`, min = max = 6 slots or 3.75 ms, attempt 1, timeout 0).
   The Waveshare returned `0x12` for shorter intervals.
   Require a successful Mode Change on the same handle into six-slot
   sniff mode at least 5 ms before the forecast. Command Status alone
   is insufficient.
4. Start exit checks 9.5 ms before the forecast. Issue Exit Sniff Mode
   (`0x0804`) and confirm a successful Mode Change back to active.
   Median entry and exit requests were 32.81 and 1.65 ms before the forecast.
   Board events put actual time in sniff at 24–33 ms. The lead times
   include USB control transfers and are specific to this setup.
5. Always attempt exit on the original live link after a late or
   uncertain entry. Stop on an unconfirmed exit, link change or missing
   reports. Never reuse a handle across a reconnect. Leave both transitions
   in the measurement. A late entry on a slower link (~606/s) stopped
   one separate run at switch six. Exit succeeded.

The forecast stayed fixed inside each run. In the five normal cycles
before switching, the longest gaps began within 0.8 ms of that schedule.
In the five after, they began about 7 ms early in run A and 8 ms early
in run B. A longer trial would need to track this shift.

## Checks without the controller cable

These trials used the same board with a separate baseline for each
condition. No game was running. Counts are whole cycles with at least
one USB gap over 10.5 ms.

| Traffic | Normal | Timed sniff |
|---|---:|---:|
| Quiet cycles interleaved with bursts | 15/15 | 1/14 |
| Nine neutral output timestamps at 60/s around the forecast | 15/15 | 4/14 |
| Continuous neutral output timestamps at 60/s | 20/20 | 1/12 |
| Haptics packets at ~47/s with zero motor codes | 20/20 | 0/12 |

All 5,201 timestamp writes across the burst and continuous trials
were echoed, including writes outside whole cycles. With continuous writes the
median round trip for the closest one to each forecast rose from
15.07 to 16.39 ms. Haptics traffic exercised packet scheduling with
silent speaker channels. Simultaneous speaker and mic traffic remains open.

Moving the short switch 640 ms late left all six long gaps in a separate
USB trial at ~596 reports/s. At ~670 reports/s even an on-time trial
retained two of six. With just two writes per cycle (2 and 122 ms after
the forecast), the PC reader saw long gaps in five of six switched cycles.
Host scheduling can also affect that measurement. The tests share a
controller and radio environment. Other boards, pad revisions and link
roles need independent measurements.

## Recheck the paired results

[Cycle summaries](timed-sniff.csv) contain relative timing and counts
only. Each row covers ±1.28 s around a forecast. Runs A and B used
squeezes and light taps respectively. Cycles 0–11 used timed sniff.
Negative offsets precede the forecast. `enter_us` and `exit_us` time
host requests, `sniff_ms` uses the board's two mode events and
`gap_start_us` locates the longest gap anywhere in the cycle.

Count the first arrival of each advancing sensor timestamp. Assign gaps
by start. The `near_` columns cover ±50 ms, with gap bins cut at 2.5,
4.5, 6.5 and 10.5 ms. For gaps of length d, `wait_us` is Σd²/(2Σd).
For `motion_over10_us`, subtract the median arrival minus unwrapped
sensor time 850–1,180 ms on either side of the forecast. Integrate
time above 10 ms relative to that reference, holding the latest sensor
timestamp until the next arrival. For `behind5_us` and `behind10_us`,
take each wired arrival plus the threshold through the next higher
radio counter's arrival. Ignore empty intervals and merge overlaps.

From the repository root, run this with Python 3 and no hardware.

```python
import csv
from statistics import mean, median

with open("docs/timed-sniff.csv", newline="") as f:
    rows = list(csv.DictReader(f))

for mode in ("normal", "timed"):
    group = [r for r in rows if bool(int(r["sniff_ms"])) == (mode == "timed")]
    gaps = [int(r["max_gap_us"]) for r in group]

    def avg(key):
        return mean(float(r[key]) for r in group)

    print(mode, sum(g > 10500 for g in gaps), "of", len(group), "with long gaps")
    print("median peak, worst (ms)", median(gaps) / 1000, max(gaps) / 1000)
    print("fresh/s, mean wait (ms)", avg("fresh") / 2.56, avg("wait_us") / 1000)
    print("reports in 100 ms, rate outside", avg("near_fresh"),
          (avg("fresh") - avg("near_fresh")) / 2.46)
    print("3–4 and 7–10 ms gaps near forecast", avg("near_3_4"), avg("near_7_10"))
    print("behind ≥5, ≥10 (ms/cycle)", avg("behind5_us") / 1000, avg("behind10_us") / 1000)
    print("excess motion age >10 ms (%)", avg("motion_over10_us") / 25600)
```
