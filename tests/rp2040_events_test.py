"""SystemView on a Cortex-M0+, which has no cycle counter: compares each interrupt with the account that the chip keeps with its
microsecond timer. Loads poc/rp2040/events into the RAM of an RP2040; flash is not touched.
Usage: rp2040_events_test.py EVENTS_ELF [PROBE_SERIAL]"""
import pathlib
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python"))
import bmdebug

SIZE = 1024  # of the firmware's record


def compare(r, e, every, fast):
    r.halt()
    n, starts, lengths = r["g_timer_count"], r["g_starts"], r["g_lengths"]
    r.resume()
    own = [(starts[i % SIZE], lengths[i % SIZE] * 1e-6) for i in range(max(0, n - SIZE + 1), n)]
    runs = [x for x in e.runs if x.name == "Timer"]
    apart = [b.begin - a.begin for a, b in zip(runs, runs[1:])]
    truth = [((b[0] - a[0]) & 0xFFFFFFFF) * 1e-6 for a, b in zip(own, own[1:])]

    def pairs(shift):
        return range(max(0, -shift), min(len(apart), len(truth) - shift))

    def misfit(shift):  # both the time between two and their length vary, so only one shift fits
        offs = sorted(abs(apart[i] - truth[i + shift]) + abs(runs[i].end - runs[i].begin - own[i + shift][1]) for i in pairs(shift))
        return offs[len(offs) // 2]

    shift = min(range(150 - len(apart), len(truth) - 150), key=misfit)
    both = pairs(shift)
    first = both[0]
    spacing = max(abs(apart[i] - truth[i + shift]) for i in both)
    start = max(abs(runs[i].begin - runs[first].begin - ((own[i + shift][0] - own[first + shift][0]) & 0xFFFFFFFF) * 1e-6) for i in both)
    length = max(abs(runs[i].end - runs[i].begin - own[i + shift][1]) for i in both)
    print(f"every {every} us, fast {fast}: {len(both)} of {len(runs)} compared, {e.events} events in {e.seconds:.2f} s, {e.lost} lost; "
          f"off by at most: spacing {spacing * 1e6:.1f}, start {start * 1e6:.1f}, length {length * 1e6:.1f} us")
    assert e.own_clock and e.lost == e.restarts == 0
    assert len(both) > 0.9 * len(runs) and len(runs) > 0.9 * e.seconds / (every * 1e-6 + 48e-6)
    assert spacing < 50e-6 and start < 500e-6 and length < 10e-6
    assert set(e.tasks) >= {"waiter", "worker", "low"} and abs(e.interrupts["SysTick"].count - 1000 * e.seconds) < 30
    if fast:
        assert abs(e.interrupts["Fast"].count * fast * 1e-6 / e.seconds - 1) < 0.01


with bmdebug.connect(sys.argv[1], serial=sys.argv[2] if len(sys.argv) > 2 else None) as r:
    r.program()
    r.wait_until("g_timer_count > 100")
    for every, fast in ((2000, 0), (987, 0), (2000, 166)):  # the second drifts through all of the tick
        r["g_timer_us"] = every
        r["g_fast_us"] = fast
        time.sleep(0.3)
        for _ in range(2):
            with r.tracing() as e:
                time.sleep(1)
            compare(r, e, every, fast)
print("0 failure(s)")
