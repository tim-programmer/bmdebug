#!/usr/bin/env python3
"""Read target variables over SWD while the core runs, and measure how well it works.

  single  one USB round trip per sample; can be paced with --rate
  stream  samples queued back to back through every packet buffer the probe has

Each sample reads the target's cycle counter (DWT CYCCNT) and then the variables,
so sample times come from the target's own clock, not from USB arrival times.
"""
import argparse
import collections
import csv
import gc
import json
import logging
import sys
import time
from pathlib import Path

import numpy as np
from elftools.elf.elffile import ELFFile
from pyocd.core.helpers import ConnectHelper

HERE = Path(__file__).resolve().parent
DEFAULT_ELF = HERE.parent / "firmware/build/poc.elf"
CYCCNT, DWT_CTRL, DEMCR, VTOR = 0xE0001004, 0xE0001000, 0xE000EDFC, 0xE000ED08
PARAMS = ("g_tick_hz", "g_cycles_per_tick", "g_sine_ticks")


def read_elf(path):
    """Return ({name: address} for 32-bit globals, [(address, bytes)], entry)."""
    with open(path, "rb") as f:
        elf = ELFFile(f)
        symbols = {s.name: s["st_value"] for s in elf.get_section_by_name(".symtab").iter_symbols()
                   if s["st_info"]["type"] == "STT_OBJECT" and s["st_size"] == 4}
        segments = [(s["p_paddr"], s.data()) for s in elf.iter_segments()
                    if s["p_type"] == "PT_LOAD" and s["p_filesz"]]
        return symbols, segments, elf["e_entry"]


def load_and_run(target, core, segments, entry):
    """Put the program in SRAM and start it. Flash is not touched."""
    for addr, data in segments:
        # The secure alias, 0x10000000 higher, is the same memory.
        if not (0x20000000 <= addr < 0x20068000 or 0x30000000 <= addr < 0x30068000):
            sys.exit(f"refusing to load a segment at {addr:#x}: not in SRAM")
    target.reset_and_halt()
    for addr, data in segments:
        core.write_memory_block8(addr, data)
        if bytes(core.read_memory_block8(addr, len(data))) != data:
            sys.exit(f"SRAM verify failed at {addr:#x}")
    # The program in flash may have run until the core halted, even in an interrupt. Clear all
    # that, or the new program would never get an interrupt of its own.
    core.write32(0xE000E010, 0)
    for i in range(8):
        core.write32(0xE000E180 + 4 * i, 0xFFFFFFFF)
        core.write32(0xE000E280 + 4 * i, 0xFFFFFFFF)
    core.write32(0xE000ED04, 1 << 25 | 1 << 27)
    core.write32(0xE000ED0C, 0x05FA0002)
    base = segments[0][0]
    core.write32(VTOR, base)
    # It may have been where it does not want to be interrupted, and a reset does not always end that.
    for mask in ("primask", "basepri", "faultmask", "control"):
        core.write_core_register(mask, 0)
    core.write_core_register("msplim_s", 0)
    core.write_core_register("sp", core.read32(base))
    core.write_core_register("xpsr", 0x01000000)
    core.write_core_register("pc", entry & ~1)
    core.resume()
    time.sleep(0.05)


def clock_mark(core):
    """Pair a host time with a target cycle count, using the quickest of 50 reads."""
    best = None
    for _ in range(50):
        t0 = time.perf_counter()
        cyc = core.read32(CYCCNT)
        t1 = time.perf_counter()
        if best is None or t1 - t0 < best[0]:
            best = (t1 - t0, (t0 + t1) / 2, cyc)
    return best[1], best[2]


def sample_single(core, addrs, seconds, rate):
    """Returns (rows, skipped slots). A slot is skipped when its whole period went by."""
    rows, skipped, slot = [], 0, 0
    ap = core.ap
    start = time.perf_counter()
    while (now := time.perf_counter()) < start + seconds:
        if rate:
            due = int((now - start) * rate)
            if due > slot:
                skipped += due - slot
                slot = due
            when = start + slot / rate
            if when - now > 0.0005:
                time.sleep(when - now - 0.0003)
            while time.perf_counter() < when:
                pass
            slot += 1
        pending = [ap.read_memory(a, 32, now=False) for a in addrs]
        rows.append([p() for p in pending])
    return rows, skipped


def sample_stream(core, addrs, seconds):
    """Keep reads queued. pyOCD sends packets as they fill and collects old replies."""
    rows, pending = [], collections.deque()
    ap = core.ap
    end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        for _ in range(32):
            pending.append([ap.read_memory(a, 32, now=False) for a in addrs])
        while len(pending) > 2048:  # far more than the probe can hold in flight
            rows.append([p() for p in pending.popleft()])
    while pending:
        rows.append([p() for p in pending.popleft()])
    return rows


def analyse(rows, marks, params, skipped, requested):
    raw = np.array(rows, dtype=np.uint32)
    if len(raw) < 3:
        sys.exit("too few samples to analyse")
    cyc, counter = raw[:, 0], raw[:, 1]
    sine = raw[:, 2].copy().view(np.float32)
    tick_hz, per_tick, sine_ticks = (params[k] for k in PARAMS)

    # Differences are taken modulo 2^32, so counter wrap-around is harmless.
    dcyc = np.diff(cyc).astype(np.int64)
    dcount = np.diff(counter).astype(np.int64)
    if (dcyc == 0).any():
        sys.exit("the cycle counter is not running")
    (h0, c0), (h1, c1) = marks
    core_hz = ((c1 - c0) % 2**32) / (h1 - h0)
    t = np.concatenate(([0], np.cumsum(dcyc))) / core_hz
    gaps_us = dcyc / core_hz * 1e6
    span = int(dcount.sum())

    # The sine is read just after the counter, so it may be from a later tick.
    # Lag = how many ticks later the best match is, or None if nothing fits.
    lag = np.full(len(counter), -99)
    for k in (3, 2, -1, 1, 0):
        phase = (counter.astype(np.int64) + k) % sine_ticks
        lag[np.abs(np.sin(2 * np.pi * phase / sine_ticks) - sine) < 1e-5] = k

    p = np.percentile(gaps_us, [50, 1, 99])
    summary = {
        "samples": len(raw),
        "seconds": float(t[-1]),
        "rate_hz": len(dcyc) / float(t[-1]),
        "requested_hz": requested,
        "missed_slots": skipped if requested else None,
        "interval_us": {"median": p[0], "p1": p[1], "p99": p[2],
                        "std": float(gaps_us.std()), "min": float(gaps_us.min()),
                        "max": float(gaps_us.max())},
        "core_mhz": core_hz / 1e6,
        "counter_hz_nominal": tick_hz,
        "counter_hz_host_clock": span / float(t[-1]),
        # Truth check: the counter must advance exactly once per N target cycles.
        "counter_error_ticks": span - float(dcyc.sum()) / per_tick,
        "counter_values_unseen": int(np.maximum(dcount - 1, 0).sum()),
        "counter_span": span,
        "sine_same_tick": int((lag == 0).sum()),
        "sine_adjacent_tick": int(((lag != 0) & (lag != -99)).sum()),
        "sine_unexplained": int((lag == -99).sum()),
    }
    return summary, t, gaps_us, counter, sine


def report(s):
    i = s["interval_us"]
    print(f"  samples            {s['samples']} in {s['seconds']:.2f} s")
    print(f"  sample rate        {s['rate_hz']:.0f} Hz" +
          (f" (asked for {s['requested_hz']:g})" if s["requested_hz"] else ""))
    print(f"  interval           median {i['median']:.1f} us, 1-99% {i['p1']:.1f}-{i['p99']:.1f}, "
          f"min {i['min']:.1f}, max {i['max']:.1f}, std {i['std']:.1f}")
    if s["missed_slots"] is not None:
        print(f"  missed slots       {s['missed_slots']}")
    print(f"  counter unseen     {s['counter_values_unseen']} of {s['counter_span']} values "
          f"({100 * s['counter_values_unseen'] / max(s['counter_span'], 1):.2f}%)")
    print(f"  target clock       {s['core_mhz']:.3f} MHz; counter {s['counter_hz_host_clock']:.1f} Hz "
          f"by host clock ({s['counter_hz_nominal']} nominal)")
    print(f"  counter vs cycles  {s['counter_error_ticks']:+.2f} ticks over the run")
    if abs(s["counter_hz_host_clock"] / s["counter_hz_nominal"] - 1) > 0.03:
        print("  WARNING: counter rate is off by more than 3%; is the target clock what the "
              "firmware assumes?")
    print(f"  sine vs counter    {s['sine_same_tick']} same tick, {s['sine_adjacent_tick']} "
          f"adjacent tick, {s['sine_unexplained']} unexplained")


def plot(path, title, t, gaps_us, counter, sine):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.ticker import LogFormatter, LogLocator

    ink, muted, grid, blue = "#191919", "#666666", "#e1e0d9", "#257de0"
    plt.rcParams.update({"font.size": 9, "text.color": ink, "axes.labelcolor": muted,
                         "xtick.color": muted, "ytick.color": muted, "axes.edgecolor": grid})
    fig, axes = plt.subplots(2, 2, figsize=(11, 6.5), facecolor="#ffffff", layout="constrained")
    fig.suptitle(title, x=0.01, ha="left", fontsize=11)
    ms = t * 1e3
    near, close = ms <= 300, ms <= 5
    line = dict(color=blue, lw=1.5)

    ax = axes[0, 0]
    ax.plot(ms[near], sine[near], **line)
    ax.set(title="g_sine, first 300 ms", xlabel="target time (ms)")
    ax = axes[0, 1]
    ax.plot(ms[close], (counter[close] - counter[0]).astype(np.int64), marker="o", ms=3, **line)
    ax.set(title="g_counter, first 5 ms (every dot is a sample)", xlabel="target time (ms)",
           ylabel="ticks since start")
    ax = axes[1, 0]
    ax.plot(t[1:], gaps_us, ls="none", marker=".", ms=2, color=blue, rasterized=True)
    ax.set(title="Interval between samples", xlabel="target time (s)", ylabel="us", yscale="log")
    ax = axes[1, 1]
    ax.hist(gaps_us, bins=np.geomspace(gaps_us.min() * 0.95, gaps_us.max() * 1.05, 70), color=blue)
    ax.set(title="Interval distribution", xlabel="us", ylabel="samples (log)",
           xscale="log", yscale="log")
    for axis in (axes[1, 0].yaxis, axes[1, 1].xaxis):
        axis.set_major_locator(LogLocator(subs=(1, 2, 5)))
        axis.set_major_formatter(LogFormatter(labelOnlyBase=False, minor_thresholds=(9, 9)))
        axis.set_minor_formatter("")
    for ax in axes.flat:
        ax.set_facecolor("#ffffff")
        ax.grid(color=grid, lw=0.6)
        ax.set_axisbelow(True)
        ax.spines[["top", "right"]].set_visible(False)
        ax.title.set_fontsize(9.5)
    fig.savefig(path, dpi=130)
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=("single", "stream", "both"), default="both")
    ap.add_argument("--rate", type=float, help="pace single mode at this many Hz (default: flat out)")
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--swd-hz", type=int, default=8_000_000)
    ap.add_argument("--probe", help="probe unique ID, or part of it (see: pyocd list)")
    ap.add_argument("--target", default="mcxn947vdf")
    ap.add_argument("--elf", type=Path, default=DEFAULT_ELF)
    ap.add_argument("--no-load", action="store_true", help="the program is already running; just attach")
    ap.add_argument("--gc", action="store_true", help="leave Python's garbage collector on, for comparison")
    ap.add_argument("--label", default="mcu-link", help="name for the output files")
    ap.add_argument("--out", type=Path, default=HERE.parent / "results")
    args = ap.parse_args()
    if not 0 < args.seconds <= 60:
        ap.error("--seconds must be in 0-60 (the cycle counter wraps every 89 s)")
    if args.rate is not None and args.rate <= 0:
        ap.error("--rate must be positive")
    if args.rate and args.mode == "stream":
        ap.error("--rate only applies to single mode")
    if not args.elf.exists():
        ap.error(f"{args.elf} not found; run make in firmware/ first")

    logging.basicConfig(level=logging.WARNING)
    symbols, segments, entry = read_elf(args.elf)
    session = ConnectHelper.session_with_chosen_probe(
        unique_id=args.probe, blocking=False, target_override=args.target, connect_mode="attach",
        options={"frequency": args.swd_hz, "resume_on_disconnect": False})
    if session is None:
        sys.exit("no debug probe found")

    args.out.mkdir(parents=True, exist_ok=True)
    with session:
        core = session.target.cores[0]
        if not args.no_load:
            load_and_run(session.target, core, segments, entry)
        core.write32(DEMCR, core.read32(DEMCR) | 1 << 24)
        core.write32(DWT_CTRL, core.read32(DWT_CTRL) | 1)
        before = core.read32(symbols["g_counter"])
        time.sleep(0.02)
        if core.read32(symbols["g_counter"]) == before:
            sys.exit(f"g_counter is not moving (pc={core.get_state()}); is the test program running?")
        params = {n: core.read32(symbols[n]) for n in PARAMS}
        addrs = [CYCCNT, symbols["g_counter"], symbols["g_sine"]]
        print(f"{session.probe.description}, SWD asked for {args.swd_hz / 1e6:g} MHz")

        for mode in ("single", "stream") if args.mode == "both" else (args.mode,):
            # A full garbage collection takes ~50 ms here, long enough to stall the probe.
            gc.collect()
            if not args.gc:
                gc.disable()
            first = clock_mark(core)
            skipped, rate = 0, None
            if mode == "single":
                rate = args.rate
                rows, skipped = sample_single(core, addrs, args.seconds, rate)
            else:
                rows = sample_stream(core, addrs, args.seconds)
            marks = first, clock_mark(core)
            gc.enable()
            summary, t, gaps, counter, sine = analyse(rows, marks, params, skipped, rate)
            summary |= {"mode": mode, "probe": session.probe.description, "swd_hz": args.swd_hz}

            print(f"\n{mode}:")
            report(summary)
            stem = f"{args.label}-{mode}" + (f"-{rate:g}hz" if rate else "")
            (args.out / f"{stem}.json").write_text(json.dumps(summary, indent=2) + "\n")
            with open(args.out / f"{stem}.csv", "w", newline="") as f:
                w = csv.writer(f)
                w.writerow(("target_time_s", "g_counter", "g_sine"))
                w.writerows((f"{a:.9f}", b, f"{c:.7g}") for a, b, c in
                            zip(t.tolist(), counter.tolist(), sine.tolist()))
            plot(args.out / f"{stem}.png",
                 f"{args.label}, {mode}: {summary['rate_hz']:.0f} samples/s of 2 variables + timestamp",
                 t, gaps, counter, sine)
            print(f"  wrote              {args.out / stem}.{{json,csv,png}}")


if __name__ == "__main__":
    main()
