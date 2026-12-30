# Proof of concept: live variables over SWD

A small MCXN947 program and a Python script that reads its globals while the core
runs, then reports sample rate, jitter and missed samples.

## Run it

    cd poc
    uv venv --python /usr/bin/python3 .venv
    uv pip install --python .venv/bin/python -r requirements.txt
    .venv/bin/pyocd pack install mcxn947vdf     # once per machine; already cached here
    make -C firmware
    .venv/bin/python host/livepoll.py

Useful options: `--mode single|stream`, `--rate 1000`, `--swd-hz`, `--no-load`
(attach without restarting the program), `--probe ID`, `--label NAME`. Each run writes
a JSON summary, a CSV and a PNG to `results/`, replacing the last run with that label.

The program is loaded into SRAM and flash is never written. **Loading does reset the
board**; reset it again to get back to whatever is in flash.

## What it measures

- Every sample is DWT CYCCNT, `g_counter`, `g_sine`. Intervals come from CYCCNT, so
  they show when the target was really read, not when USB delivered the answer.
- `single` is one USB round trip per sample. `stream` keeps the probe's packet
  buffers full, which is faster but cannot be paced.
- *Missed slots* (with `--rate`): sample periods that passed with no sample.
- *Counter unseen*: counter values no sample caught.
- *Counter vs cycles* and *sine vs counter* check that the values are right. The sine
  is read just after the counter, so it is often one tick newer. "Unexplained" means
  a stall landed between the two reads.

## Baseline: onboard MCU-Link, 2026-12-28

CMSIS-DAP v2 (V3.160), two variables plus timestamp, 4 s runs (3 s in the sweep and
for the paced row). Counter at 10 kHz.

| Run at 8 MHz SWD | Samples/s | Median interval | 1-99% | Worst | Missed |
|---|---|---|---|---|---|
| single, flat out | 3,970 | 251 us | 243-276 us | 0.38 ms | 60% of counter values |
| single, 1 kHz | 1,000 | 999 us | 981-1022 us | 1.11 ms | 0 slots |
| stream | 11,870 | 83 us | 83-107 us | 0.48 ms | 0.14% of counter values |

| SWD clock requested | single | stream | stream worst gap |
|---|---|---|---|
| 1 MHz | 1,570/s | 2,150/s | 0.9 ms |
| 4 MHz | 3,240/s | 7,340/s | 0.5 ms |
| 8 MHz | 3,950/s | 11,870/s | 0.5 ms |
| 12 MHz | 4,040/s | 13,050/s | 14.7 ms |
| 20 MHz | 4,250/s | 13,120/s | 14.3 ms |

Findings:

- `single` is limited mostly by the USB round trip, so a faster SWD clock helps little.
- Above 8 MHz `stream` stops scaling and stalls. The Python host is the
  limit: the C++ sampler does not have this ceiling (see `../README.md`).
- Python's garbage collector caused ~50 ms stalls about every 0.7 s. The script turns
  it off while sampling; `--gc` turns it back on to compare.
- After a debugger reset-and-halt the core was on 12 MHz, not 48. The firmware now
  sets its own clock.

## On hold: the Pico probe

Not measured, and skipped for now. To pick it up, once it is wired to the board's SWD pins:

    .venv/bin/pyocd list
    .venv/bin/python host/livepoll.py --probe <ID> --label pico

If it struggles at 8 MHz, compare both probes at a lower `--swd-hz`. On-probe sampling
(milestone step 4) waits for that number.

## Two cores

`cores/` has a program for each core of the MCXN947, for testing the choice of a core. `make -C cores` builds `core0.elf`, which holds both and
starts core 1, and `core1.elf` for its symbols. `make -C cores flash` builds the first one for flash.
