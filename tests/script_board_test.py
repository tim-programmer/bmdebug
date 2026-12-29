"""Scripting on the board. Loads the PoC program and poc/faults into its RAM, and with a chip the
flash version of the PoC program into its flash: pytest, with POC_BUILD, FAULTS_ELF and CHIP set
if they are elsewhere."""
import math
import os
import pathlib
import signal
import subprocess
import sys
import time

import pytest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))
import bmdebug  # noqa: E402

POC = ROOT / "poc/firmware/build/poc.elf"
FLASH = ROOT / "poc/firmware/build/poc-flash.elf"
FAULTS = ROOT / "poc/faults/build/faults.elf"


@pytest.fixture(scope="module")
def board():
    with bmdebug.connect(POC) as t:
        t.program()
        t.wait_until("g_counter > 100")
        yield t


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
    m = t["g_motor"]
    assert m["negative"] == -m["ticks"] and m["low_byte"] == m["ticks"] & 255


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


def test_faults(board, tmp_path):
    board.close()  # one at a time
    with bmdebug.connect(FAULTS) as f:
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
    with bmdebug.connect(POC) as t:
        t.program()
    script = f"import sys; sys.path.insert(0, {str(ROOT / 'python')!r}); import bmdebug, time; t = bmdebug.connect({str(POC)!r}); " \
             "print(t.run_to('SysTick_Handler'), flush=True); t.breakpoint('SysTick_Handler'); " + ("time.sleep(60)" if how == "killed" else "1/0")
    p = subprocess.Popen([sys.executable, "-c", script], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    assert b"halted in SysTick_Handler" in p.stdout.readline()
    if how == "killed":
        p.send_signal(signal.SIGKILL)
    p.wait(10)
    time.sleep(1.5)  # for bmdebug-cli to let go
    with bmdebug.connect(POC) as t:
        t.wait_until(f"g_counter > {t['g_counter']} + 100", timeout=2)


@pytest.mark.skipif("CHIP" not in os.environ, reason="overwrites the flash: set CHIP=MCXN947")
def test_flash():
    with bmdebug.connect(FLASH) as t:
        t.program(chip=os.environ["CHIP"])
        t.wait_until("g_counter > 100")
        assert t.program(chip=os.environ["CHIP"])["written"] == 0  # already there
        before = t.wait_until("g_counter * (g_counter > 20000)")
        t.reset()
        assert t["g_counter"] < before
        t.wait_until("g_counter > 1000")
