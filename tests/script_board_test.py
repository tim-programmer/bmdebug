"""Scripting on the board. Loads the PoC program and poc/faults into its RAM, and with a chip the
flash version of the PoC program into its flash: pytest, with POC_BUILD, FAULTS_ELF and CHIP set
if they are elsewhere. With SCRIPT_WINDOW set to build/script_window, all of it goes through a window."""
import math
import os
import pathlib
import re
import signal
import struct
import subprocess
import sys
import time

import pytest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))
import bmdebug  # noqa: E402

POC = ROOT / "poc/firmware/build/poc.elf"
FLASH = ROOT / "poc/firmware/build/poc-flash.elf"
RTOS = ROOT / "poc/rtos/build/rtos.elf"
THREADX = ROOT / "poc/threadx/build/threadx.elf"
RTX = ROOT / "poc/rtx/build/rtx.elf"
ZEPHYR = ROOT / "poc/zephyr/build/zephyr.elf"
EVENTS = ROOT / "poc/events/build/events.elf"
CORES = ROOT / "poc/cores/build"
FAULTS = ROOT / "poc/faults/build/faults.elf"
WINDOW = os.environ.get("SCRIPT_WINDOW")
connect = bmdebug.window if WINDOW else bmdebug.connect


class Window:
    def __init__(self, folder):
        os.environ["BMDEBUG_SOCKET"] = str(folder / "socket")
        self.process = subprocess.Popen([WINDOW, str(POC), "cmsis-dap"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        assert self.process.stdout.readline() == "ready\n"

    def tell(self, line):
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()
        return self.process.stdout.readline().strip()

    def wait(self, line, answer):
        for _ in range(100):
            if answer in (last := self.tell(line)):
                return last
            time.sleep(0.05)
        raise AssertionError(f"{line}: {last}")


@pytest.fixture(scope="module", autouse=True)
def window(tmp_path_factory):
    if not WINDOW:
        yield None
        return
    w = Window(tmp_path_factory.mktemp("window"))
    yield w
    w.process.communicate(timeout=20)
    assert w.process.returncode == 0


@pytest.fixture(scope="module")
def board(window):
    with connect(POC) as t:
        t.program()
        t.wait_until("g_counter > 100")
        yield t


def test_every_write(t):
    with t.recording("g_counter") as r, t.recording_writes(["g_counter", "g_sine"]) as w:
        time.sleep(0.5)
    counts, when = list(w["g_counter"]), list(w.time["g_counter"])
    assert w.lost == w.partial == w.restarts == 0 and len(w) == len(counts) + len(w["g_sine"])
    assert 4900 < len(counts) < 7000 and abs(len(w["g_sine"]) - len(counts)) < 3
    assert counts == list(range(int(counts[0]), int(counts[0]) + len(counts)))  # none missing
    assert max(abs(b - a - 1e-4) for a, b in zip(when, when[1:])) < 2e-6
    assert all(-1 <= v <= 1 for v in w["g_sine"]) and max(w["g_sine"]) > 0.9
    # The same moments as in the samples.
    at = {n: s + w.start - r.start for n, s in zip(counts, when)}
    late = [s - at[n] for n, s in zip(r["g_counter"], r.time) if n in at]
    assert len(late) > 1000 and -1.5e-3 < min(late) and max(late) < 1.6e-3
    assert repr(w).startswith("<Writes: ")


def test_writes_from_a_halted_start(t):
    t.halt()
    before = t["g_counter"]
    with t.recording_writes("g_counter") as w:
        assert t["g_counter"] == before
        t.resume()
        time.sleep(0.1)
    assert list(w["g_counter"])[:3] == [before + 1, before + 2, before + 3] and w.lost == 0


def test_writes_that_cannot_be_recorded(t):
    for names, why in (([], "say which"), ("g_counter + 1", "Expressions do not"), ("nothing", "no variable"), ("g_motor", "only to a number"),
                       (["g_counter"] * 2, "twice"), (["g_counter", "g_sine", "g_tick_hz", "g_cycles_per_tick", "g_sine_ticks"], "4 variables")):
        with pytest.raises(bmdebug.Error, match=re.escape(why)):
            t.record_writes(names, 0.01)
    with pytest.raises(bmdebug.Error, match="own settings" if WINDOW else "(?i)speed"):
        t.record_writes("g_counter", 0.01, baud=7_000_000)
    for name in ("g_cycles_per_tick", "g_sine_ticks", "g_tick_hz"):  # which the program never writes
        t.watchpoint(name)
        t.clear_watchpoint(name)
    assert len(t.record_writes("g_counter", 0.05)) > 400  # and it works again


@pytest.fixture
def t(board):
    yield board
    for place in list(board.breakpoints):
        board.clear_breakpoint(place)
    for name, access in list(board.watchpoints):
        board.clear_watchpoint(name, access)
    if board.state().halted:
        board.resume()


def test_probes():
    found = bmdebug.probes()
    assert found and all(p["name"] and p["probe"] in ("cmsis-dap", "jlink") for p in found)


def test_values(t):
    assert t.matches and t.live
    v = t["g_values"]
    assert v["mode"] == "MODE_FAST" and v["on"] is True and v["name"] == "board"
    assert v["precise"] == 0.1 and v["big"] == -5000000000 and v["half"] == [1, 2]
    assert v["bits"] == {"a": 3, "b": -4, "c": 5}
    assert t["g_motor.gains"] == {"kp": 1.5, "ki": 0.25}
    assert t["g_grid"] == [[0, 1, 2], [10, 11, 12]]
    assert len(t["g_history"]) == 256
    t.halt()  # so that it is from one moment
    while t.register("xpsr") & 0x1FF:  # but not from within the interrupt that changes it
        t.resume()
        t.halt()
    m = t["g_motor"]
    assert m["negative"] == -m["ticks"] and m["low_byte"] == m["ticks"] & 255
    # Through pointers.
    assert t["g_first->id"] == 10 and t["g_first->next->next->next->id"] == 10 and t["g_first->number[0]"] == 1234
    assert t["g_first->motor->ticks"] == m["ticks"]
    t["g_first->next->id"] = 22
    assert t["g_first->next->id"] == 22
    t["g_first->next->id"] = 20
    with pytest.raises(bmdebug.Error, match="does not lead anywhere"):
        t["g_first->next->motor->ticks"]


def test_changing_values(t):
    t["g_values.mode"] = "MODE_NEGATIVE"
    t["g_values.precise"] = math.inf
    t["g_values.big"] = 2**62 + 1
    t["g_values.bits"] = {"a": 9, "b": -30}
    t["g_values.half"] = [7, 8]
    v = t["g_values"]
    assert v["mode"] == "MODE_NEGATIVE" and v["precise"] == math.inf and v["big"] == 2**62 + 1
    assert v["bits"] == {"a": 9, "b": -30, "c": 5} and v["half"] == [7, 8]
    t["g_values.mode"] = 5
    assert t["g_values.mode"] == "MODE_FAST"
    for name, value, message in [("g_values.half", [1], "array"), ("g_values.half[0]", 70000, "g_values.half"),
                                 ("g_values", {"half": [3, 4], "nothing": 1}, "nothing"), ("g_nothing", 1, "g_nothing")]:
        with pytest.raises(bmdebug.Error, match=message):
            t[name] = value
    assert t["g_values.half"] == [7, 8]  # nothing half done


def test_memory(t):
    at = t["g_motor.ticks"]
    assert at > 0
    with pytest.raises(bmdebug.Error):
        t.read(0x7F000000, 4)
    assert t["g_tick_hz"] > 0  # and it still works


def test_recording(t):
    r = t.record(["g_counter", "g_sine", "g_counter - g_motor.ticks", "g_sine > 0"], seconds=1)
    assert len(r) > 500 and r.lost == 0 and r.restarts == 0
    assert abs(r.time[-1] - 1) < 0.2
    hz = (r["g_counter"][-1] - r["g_counter"][0]) / r.time[-1]
    assert abs(hz / t["g_tick_hz"] - 1) < 0.02
    assert max(b - a for a, b in zip(r.time, r.time[1:])) < 0.02
    assert -1 <= min(r["g_sine"]) < -0.9 and 0.9 < max(r["g_sine"]) <= 1
    assert set(r["g_sine > 0"]) == {0, 1}
    with pytest.raises(bmdebug.Error, match="cannot be recorded"):
        t.record(["g_motor"], 0.1)
    with t.recording("g_values.half[0]") as r:
        t["g_values.half[0]"] = 100
        time.sleep(0.2)
        t["g_values.half[0]"] = 200
        time.sleep(0.2)
    assert 100 in r["g_values.half[0]"] and r["g_values.half[0]"][-1] == 200


def test_csv(t, tmp_path):
    r = t.record(["g_counter", "g_sine"], 0.2)
    r.save_csv(tmp_path / "a.csv")
    lines = (tmp_path / "a.csv").read_text().splitlines()
    assert lines[0] == "time_s,g_counter,g_sine" and len(lines) == len(r) + 1
    assert float(lines[-1].split(",")[2]) == r["g_sine"][-1]


def test_run_control(t):
    s = t.run_to("SysTick_Handler")
    assert s.halted and s.function == "SysTick_Handler" and s.file.endswith("main.c") and s.pc == t.register("pc")
    before = t["g_counter"]
    assert t["g_counter"] == before
    t.step()
    assert t.register("pc") != s.pc
    t.register("r0", 0x1234)
    assert t.register("r0") == 0x1234
    line = (ROOT / "poc/firmware/main.c").read_text().splitlines().index("    g_counter = n;") + 1
    t.breakpoint(f"main.c:{line}")
    t.resume()
    s = t.wait_halt()
    assert s.reason == "breakpoint" and s.line == line
    t.clear_breakpoint(f"main.c:{line}")
    t.watchpoint("g_sine")
    t.resume()
    assert t.wait_halt().reason == "watchpoint" and "watchpoint" in t.why()
    t.clear_watchpoint("g_sine")
    t.resume()
    with pytest.raises(bmdebug.Timeout):
        t.wait_halt(0.3)
    with pytest.raises(bmdebug.Error, match="nothing_here"):
        t.breakpoint("nothing_here")


def test_waiting(t):
    now = t["g_counter"]
    assert t.wait_until(f"g_counter > {now + 500}", timeout=3)
    start = time.monotonic()
    with pytest.raises(bmdebug.Timeout, match="g_values.half"):
        t.wait_until("g_values.half[0] == 12345", timeout=0.5)
    assert 0.4 < time.monotonic() - start < 1
    t.halt()
    with pytest.raises(bmdebug.Halted):
        t.wait_until("g_values.half[0] == 12345", timeout=2)


def test_snapshot(t, tmp_path):
    t.snapshot(tmp_path / "running.core")
    assert not t.state().halted
    t.wait_until(f"g_counter > {t['g_counter']} + 100")
    with pytest.raises(bmdebug.Error, match="could not write"):
        t.snapshot(tmp_path / "nowhere" / "a.core")


def test_text(t):
    m = t.wait_text(r"tick (\d+)\n", timeout=5)
    assert int(m[1]) > 0
    t.send("hello\n")
    t.wait_text("you said h", timeout=3)
    with pytest.raises(bmdebug.Timeout, match="last text|no text"):
        t.wait_text("never said", timeout=0.5)


def test_reset(t):
    t.reset(halt=True)
    assert t.state().halted
    t.program()  # the reset has undone what the RAM program needs
    t.wait_until("g_counter > 10")


def test_profile(t):
    p = t.profile(0.5)
    assert p.samples > 1000 and 0.4 < p.seconds < 1 and math.isclose(sum(p.functions.values()), 1)
    assert 0.01 < p["SysTick_Handler"] < 0.9 and p["nothing"] == 0 and "SysTick_Handler" in p
    assert list(p.functions.values()) == sorted(p.functions.values(), reverse=True)
    assert any(file == "main.c" and line > 0 for file, line in p.lines)
    with t.profiling() as p:
        with pytest.raises(bmdebug.Error, match="being recorded already"):
            t.record("g_counter", 0.1)
        t.wait_until(f"g_counter > {t['g_counter']} + 1000")
    assert p.samples > 200
    with pytest.raises(bmdebug.Error, match="no FreeRTOS"):
        t.load()
    t.halt()
    with pytest.raises(bmdebug.Error):
        t.profile(0.1)
    t.resume()
    assert len(t.record("g_counter", 0.2)) > 100


def test_tasks(board):
    board.close()
    with connect(RTOS) as r:
        r.program()
        r.wait_until("xSchedulerRunning == 1")
        time.sleep(0.5)
        tasks = {x["name"]: x for x in r.tasks()}
        assert tasks["IDLE"]["idle"] and tasks["wanter"]["priority"] == 5 and tasks["stopped"]["state"] == "suspended"
        assert tasks["worker"]["stack_size"] >= 600 and 0 < tasks["worker"]["stack_peak"] < tasks["worker"]["stack_size"]
        load = r.load(1)
        assert math.isclose(sum(load.tasks.values()) + sum(load.interrupts.values()), 1)
        assert load["busy"] > 0.05 and load["worker"] > 0.01 and 0.001 < load.idle == load["IDLE"] < 0.1 and load["suspended"] == 0
        assert load.interrupts and all(1 < n < 200 for n in load.interrupts)
        print(load, load.interrupts)
        assert r.profile(0.5)["busy"] > 0.02


def test_threadx(board):
    board.close()
    with connect(THREADX) as r:
        r.program()
        time.sleep(0.5)  # before, RAM can still hold what an earlier run left
        r.wait_until("_tx_timer_system_clock > 500")
        tasks = {x["name"]: x for x in r.tasks()}
        assert tasks["(idle)"]["idle"] and tasks["(idle)"]["priority"] is None and tasks["wanter"]["priority"] == 3
        assert tasks["wanter"]["waiting_for"] == "mutex lock, held by holder" and tasks["worker"]["stack_size"] == 640
        load = r.load(1)
        assert math.isclose(sum(load.tasks.values()) + sum(load.interrupts.values()), 1)
        assert 0.2 < load.idle == load["(idle)"] < 0.9 and load["worker"] > 0.1 and 0 < sum(load.interrupts.values()) < 0.2
        print(load, load.interrupts)


def test_rtx(board):
    board.close()
    with connect(RTX) as r:
        r.program()
        time.sleep(0.5)  # before, RAM can still hold what an earlier run left
        r.wait_until("osRtxInfo.kernel.tick > 500")
        tasks = {x["name"]: x for x in r.tasks()}
        assert tasks["osRtxIdle"]["idle"] and tasks["wanter"]["priority"] == 48 and tasks["stopped"]["state"] == "suspended"
        assert tasks["joiner"]["waiting_for"] == "the end of joined" and 0 < tasks["worker"]["stack_peak"] < tasks["worker"]["stack_size"] == 640
        load = r.load(1)
        assert math.isclose(sum(load.tasks.values()) + sum(load.interrupts.values()), 1)
        assert 0.2 < load.idle == load["osRtxIdle"] < 0.9 and load["worker"] > 0.1
        print(load, load.interrupts)


@pytest.mark.parametrize("minimal", [False, True])
def test_zephyr(board, minimal):
    board.close()
    with connect(ZEPHYR.with_stem("zephyr-minimal") if minimal else ZEPHYR) as r:
        r.program()
        time.sleep(0.5)  # before, RAM can still hold what an earlier run left
        r.wait_until("curr_tick > 200")
        tasks = {x["name"]: x for x in r.tasks()}
        assert tasks["idle"]["idle"] and tasks["wanter"]["priority"] == -2 and tasks["stopped"]["state"] == "suspended"
        assert tasks["wanter"]["waiting_for"] == "mutex lock, held by holder" and tasks["worker"]["stack_size"] == 640
        assert tasks["inside"]["waiting_for"] == "semaphore device_data.ready[1]"
        load = r.load(1)
        assert math.isclose(sum(load.tasks.values()) + sum(load.interrupts.values()), 1)
        assert 0.2 < load.idle == load["idle"] < 0.95 and load["worker"] > 0.1
        print(load, load.interrupts)


def test_events(board, window):
    board.close()
    with connect(POC) as r, pytest.raises(bmdebug.Error, match="does not use SEGGER SystemView"):
        r.trace(0.1)
    with connect(EVENTS) as r:
        r.program()
        r.wait_until("g_timer_count > 100")
        for shown in (False, True) if window else (False,):
            if shown:
                assert window.tell("events") == "shown"
                time.sleep(0.5)
            for _ in range(2):  # the second time, the program does not begin anew
                before = r["g_timer_count"]
                with r.recording("g_timer_count") as values, r.tracing() as e:
                    time.sleep(1)
                    with pytest.raises(bmdebug.Error, match="recorded already"):
                        r.trace(0.1)
                after = r["g_timer_count"]
                print(e, e.interrupts, e.tasks, e.marks)
                assert 0.9 < e.seconds < 1.5 and e.lost == e.restarts == 0 and e.events > 1000
                hz, length = r["g_timer_hz"], r["g_timer_length"] / 48e6
                timer = e.interrupts["Timer"]
                assert abs(timer.count - hz * e.seconds) <= 2 and timer.count <= after - before
                assert length < timer.longest < length + 50e-6 and 0 <= timer.longest_at < e.seconds
                assert math.isclose(e.interrupts["SysTick"].count, 4000 * e.seconds, rel_tol=0.01)  # made for 12 MHz, but at 48
                assert set(e.tasks) == {"waiter", "worker", "talker", "low"} or set(e.tasks) == {"waiter", "worker", "talker", "low", "Tmr Svc"}
                assert abs(e.tasks["waiter"].count - timer.count / 10) <= 2 and e.tasks["low"].longest_wait > 0
                shares = [a.share for group in (e.interrupts, e.tasks, e.timers) for a in group.values()]
                assert math.isclose(sum(shares) + e.idle + e.scheduler, 1, abs_tol=0.01) and e.idle > 0.1
                # In order and without gaps, and they add up to the same.
                assert e.runs[0].begin == 0 and all(a.end == b.begin and a.begin < a.end for a, b in zip(e.runs, e.runs[1:]))
                ran = sum(x.end - x.begin for x in e.runs if x.name == "Timer")
                assert math.isclose(ran, timer.total, rel_tol=0.01)
                filters = [x.end - x.begin for x in e.stretches if x.name == "filter"]
                assert len(filters) in (e.marks["filter"].count, e.marks["filter"].count - 1) and 190 < len(filters) / e.seconds < 210
                assert all(500e-6 < x < 5e-3 for x in filters)
                assert any(re.fullmatch(r"pass -?\d+ of 3, 0x00AB", n.text, re.I) and n.level == "message" for n in e.notes)
                assert any(n.level == "mark" and n.text == "sync" for n in e.notes) and all(0 <= n.time <= e.seconds for n in e.notes)
                # Both on the same time line: the counter goes up in the interrupt.
                late = []
                seen = [i for i in range(1, len(values)) if values["g_timer_count"][i] != values["g_timer_count"][i - 1]]
                begins = [x.begin + e.start - values.start for x in e.runs if x.name == "Timer"]
                for i in seen[50:-50]:
                    late.append(min(abs(values.time[i] - b) for b in begins))
                assert sorted(late)[len(late) // 2] < 200e-6
            if shown:
                assert window.tell("events") == "hidden"
        assert r["g_timer_count"] > after
    if window:
        with connect(EVENTS) as r:
            assert r.trace(0.2).events > 100


# As on a Cortex-M0+, which has no cycle counter: SEGGER's example for those takes the time from SysTick and a count of
# ticks. With this chip's counter there but not used by the firmware, and as if there was none.
@pytest.mark.parametrize("clock, counter", [("systick", True), ("systick", False), ("ticks", False)])
def test_events_by_another_clock(board, window, monkeypatch, clock, counter):
    if not counter:
        if window:
            pytest.skip("the window has been started already")
        monkeypatch.setenv("BMDEBUG_NO_CYCLE_COUNTER", "1")
    board.close()
    with connect(EVENTS.with_stem(f"events-{clock}")) as r:
        r.program()
        r.wait_until("g_timer_count > 100")
        r["g_timer_hz"] = 50  # far enough apart to tell which is which
        for _ in range(2):
            with r.recording("g_timer_count") as values, r.tracing() as e:
                time.sleep(2)
            print(e, e.interrupts, e.tasks, e.marks)
            assert e.own_clock and 1.9 < e.seconds < 2.6 and e.lost == 0
            timer = e.interrupts["Timer"]
            assert abs(timer.count - 50 * e.seconds) <= 2
            assert set(e.tasks) >= {"waiter", "worker", "talker", "low"}
            begins = [x.begin for x in e.runs if x.name == "Timer"]
            if clock == "systick":
                assert 10e-6 < timer.longest < 60e-6
                apart = sorted(b - a for a, b in zip(begins, begins[1:]))
                print(apart[0], apart[len(apart) // 2], apart[-1])
                assert math.isclose(apart[len(apart) // 2], 20e-3, rel_tol=0.01) and apart[len(apart) // 20] > 19.8e-3 and apart[-len(apart) // 20] < 20.2e-3
                assert 0.8 < sum(a.total for a in e.tasks.values()) / (0.44 * e.seconds) < 1.2
            seen = [i for i in range(1, len(values)) if values["g_timer_count"][i] != values["g_timer_count"][i - 1]
                    and 0.02 < values.time[i] + values.start - e.start < e.seconds - 0.2]
            offs = []
            for i in seen if clock == "systick" else []:  # with ticks, the interrupt is over at the moment it began
                # It went up between two samples, which can be further apart if the computer was busy with something else.
                before, after = (values.time[k] + values.start - e.start for k in (i - 1, i))
                offs.append(min(max(before - b, b - after, 0) for b in begins))
            if offs:  # not all: without a cycle counter, a sample's time is as late as the computer was
                offs.sort()
                print("off by at most", offs[-1], "and mostly", offs[len(offs) * 9 // 10])
                assert len(offs) > 60 and offs[len(offs) * 9 // 10] < 2.5e-3
        if clock == "systick":  # so that some come when the tick has begun, but is not counted yet
            r["g_timer_hz"] = 1013
            for _ in range(3):
                with r.tracing() as e:
                    time.sleep(1)
                begins = [x.begin for x in e.runs if x.name == "Timer"]
                assert e.lost == 0 and max(b - a for a, b in zip(begins, begins[1:])) < 1.3 / 1013


def test_faults(board, tmp_path):
    board.close()  # one at a time
    with connect(FAULTS) as f:
        f.program()
        f["g_fault"] = 1
        f["g_ready"] = 1
        with pytest.raises(bmdebug.Halted, match="fault"):
            f.wait_until("g_fault == 77", timeout=3)
        assert f.state().fault
        f.snapshot(tmp_path / "crash.core")
        assert f.state().halted
    data = (tmp_path / "crash.core").read_bytes()
    assert data[:4] == b"\x7fELF" and len(data) > 100_000
    if "SNAPSHOT_DIR" in os.environ:
        (pathlib.Path(os.environ["SNAPSHOT_DIR"]) / "crash.core").write_bytes(data)


@pytest.mark.parametrize("how", ["ends", "killed"])
def test_leaves_it_running(how):
    with connect(POC) as t:
        t.program()
    script = f"import sys; sys.path.insert(0, {str(ROOT / 'python')!r}); import bmdebug, time; t = bmdebug.{connect.__name__}({str(POC)!r}); " \
             "print(t.run_to('SysTick_Handler'), flush=True); t.breakpoint('SysTick_Handler'); " + ("time.sleep(60)" if how == "killed" else "1/0")
    p = subprocess.Popen([sys.executable, "-c", script], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    assert b"halted in SysTick_Handler" in p.stdout.readline()
    if how == "killed":
        p.send_signal(signal.SIGKILL)
    p.wait(10)
    time.sleep(1.5)  # for bmdebug-cli to let go
    with connect(POC) as t:
        if WINDOW:  # where one can see how it ended
            assert t.state().function == "SysTick_Handler"
            t.resume()
        t.wait_until(f"g_counter > {t['g_counter']} + 100", timeout=2)


@pytest.mark.skipif(not WINDOW, reason="needs SCRIPT_WINDOW")
def test_window(window):
    """What the window shows meanwhile, and its source debugger, which steps aside for the script."""
    window.tell("source")
    with connect(POC) as t:
        t.program()
        t.plot("g_sine")
        assert "g_sine" in window.tell("plotted")
        r = t.record(["g_counter", "g_sine"], 1)
        assert len(r) > 500 and r.lost == 0
        assert int(window.tell("samples")) > 500
        t.breakpoint("SysTick_Handler")
        pc = t.wait_halt().pc
        assert "script" not in window.tell("status")
    status = window.wait("status", "SysTick_Handler")
    assert "halted" in status or "breakpoint" in status
    time.sleep(2)  # GDB connects
    for _ in range(2):
        with connect() as t:
            s = t.state()
            assert s.halted and s.pc == pc  # and has not let it run on
        time.sleep(1.5)
    if "SNAPSHOT_DIR" in os.environ:
        window.tell("shot " + os.path.join(os.environ["SNAPSHOT_DIR"], "script-window.png"))
    with connect() as t:
        t.resume()
        t.wait_until(f"g_counter > {t['g_counter']} + 100")
        t.unplot("g_sine")
    assert "running" not in window.tell("plotted")
    time.sleep(0.5)
    assert window.tell("state") == "running running"


@pytest.mark.skipif("CHIP" not in os.environ, reason="overwrites the flash: set CHIP=MCXN947")
def test_flash():
    with connect(FLASH) as t:
        t.program(chip=os.environ["CHIP"])
        t.wait_until("g_counter > 100")
        assert t.program(chip=os.environ["CHIP"])["written"] == 0  # already there
        before = t.wait_until("g_counter * (g_counter > 20000)")
        t.reset()
        assert t["g_counter"] < before
        t.wait_until("g_counter > 1000")
        # All of it from the start, where it is cleared first.
        t.reset(halt=True)
        with t.recording_writes("g_counter") as w:
            t.resume()
            t.wait_until("g_counter > 500")
        counts, when = list(w["g_counter"]), w.time["g_counter"]
        first = counts.index(1)
        assert counts[first:] == list(range(1, len(counts) - first + 1)) and len(counts) > 500 and not any(counts[:first]) and w.lost == 0
        assert abs(when[first + 500] - when[first] - 0.05) < 5e-4


@pytest.mark.skipif(bool(WINDOW), reason="the window stays connected")
def test_compares_again_after_a_reset():
    elf = pathlib.Path(POC).read_bytes()  # its first segment is the code
    _, _, start, _, size = struct.unpack_from("<5I", elf, struct.unpack_from("<I", elf, 28)[0])
    assert start == 0x20020000
    with bmdebug.connect(POC) as t:
        t.program()
        assert t.matches
        t.halt()
        code = t.read(start, size)
        t.reset()  # now the one in flash runs, and the boot ROM has cleared that RAM
    with bmdebug.connect(POC) as t:
        assert not t.matches
        t.write(start, code)
        time.sleep(0.5)
        assert not t.matches  # as only a reset starts another program
        t.reset()
        time.sleep(0.2)
        t.write(0xE000E010, bytes(4))  # SysTick off, as what it drives has variables in there
        t.write(start, code)  # as if it had copied itself
        time.sleep(1.5)
        assert t.matches


@pytest.mark.skipif(bool(WINDOW), reason="the window has its own choice of core")
def test_second_core():
    with bmdebug.connect(CORES / "core0.elf") as t:
        t.program()
        assert t.wait_until("g_ticks > 20")
    with bmdebug.connect(CORES / "core1.elf", core=1) as t:
        assert t.matches and t["g_which"] == 1 and t.state().state == "running"
        with t.recording(["g_beats", "g_squares"]) as r:
            time.sleep(0.5)
        assert 1900 < (r["g_beats"][-1] - r["g_beats"][0]) / (r.time[-1] - r.time[0]) < 2100
        assert t.run_to("square").function == "square"
        t.resume()
        with pytest.raises(bmdebug.Error, match="core 0"):
            t.program()
        t.reset()  # nothing starts core 0 again, as it is in RAM
        assert t.state().state == "held in reset" and str(t.state()) == "held in reset"
        with pytest.raises(bmdebug.Error, match="held in reset"):
            t["g_beats"]
        t.halt()
        with pytest.raises(bmdebug.Timeout):
            t.wait_halt(0.2)
    with pytest.raises(bmdebug.Error, match="no core 3"):
        bmdebug.connect(CORES / "core1.elf", core=3)
