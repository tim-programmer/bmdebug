# Scripting

Python scripts can program the target, run it, read and change its variables, record them and check what comes out. It is meant for
automated tests first, and for repeated measurements.

```python
import bmdebug

with bmdebug.connect("app.elf") as t:            # probe="jlink", serial="...", or server="localhost:2331"
    t.program(chip="MCXN947")                    # writes only what changed
    t.wait_until("g_ready == 1", timeout=2)
    t["motor.gains.kp"] = 1.5
    r = t.record(["motor.speed", "motor.target - motor.speed"], seconds=2)
    r.save_csv("kp-1.5.csv")
    assert abs(r["motor.speed"][-1] - 100) < 2
```

It needs Python 3.9 or later, `python/bmdebug.py`, which has no dependencies, and the program `bmdebug-cli`, which is built along with
`bmdebug`. The Python file looks for it in its own folder, in `build` next to `python`, and in the PATH; the environment variable
`BMDEBUG_CLI` overrides that. For Python to find `bmdebug.py`, copy it to your script or set `PYTHONPATH` to its folder.

On Windows, `bmdebug-cli.exe` also has to find its DLLs. Either use the folder from the zip file, or add `C:\msys64\ucrt64\bin` to the PATH.

## In the window

A script can also control the window that is open, so that you see what it does: switch on **Target > Allow scripts** there, and use
`bmdebug.window()` in place of `bmdebug.connect(...)`.

```python
with bmdebug.window() as t:          # or window("app.elf"), to open that program
    t.plot("motor.speed", "motor.target - motor.speed")
    for kp in (0.5, 1.0, 1.5):
        t["motor.gains.kp"] = kp
        r = t.record(["motor.speed"], seconds=2)
        r.save_csv(f"kp-{kp}.csv")
```

- **It uses the window's connection**, and has the window connect with its own settings if it is not connected yet.
- **All the rest works the same**, so a test can run with or without the window. Only `plot(names...)` and `unplot(names...)` need one.
  `record` does not change what is plotted.
- **At the end** the window stays connected, and the core is left as it is, halted or not. If the program crashed, the source view shows
  where. Breakpoints of the script are removed.
- **Your own breakpoints in the window**, and stepping by line, pause while a script is in control. The status bar says when one is.
- **One script at a time, and one window:** if several are open, the first one that allows scripts gets them.
- **Who can do this:** any program that runs as you on this computer, and nobody else. It is off until you switch it on, stays on for the
  next start, and is not part of a project file. There is no network port.

## With pytest

Put this in `conftest.py`, and each test that takes `target` gets a freshly started program:

```python
import bmdebug, pytest

@pytest.fixture(scope="session")
def board():
    with bmdebug.connect("build/app.elf") as t:
        t.program(chip="MCXN947")
        yield t

@pytest.fixture
def target(board):
    board.reset()
    return board
```

```python
def test_reaches_its_speed(target):
    target["motor.target"] = 100
    target.wait_until("abs(motor.speed - 100) < 2", timeout=3)

def test_says_hello(target):
    target.wait_text("ready")
```

If the program crashes while a test waits, the test fails at once with the reason, such as
`halted in go_wrong (main.c:42), fault: division by zero while waiting for g_done == 1`.

A program made for RAM is gone after a reset: use `board.program()` instead of `board.reset()`.

## What there is

| | |
|---|---|
| Connect | `window(elf)`, or `connect(elf, probe=, serial=, server=, speed=, pin_reset=, catch_faults=, core=)`, `close()`, `probes()` |
| Program | `program(chip, pack=, stop_at_main=)`, `reset()`, `reset(halt=True)`, `matches` |
| Run | `halt()`, `resume()`, `step()` (one instruction), `run_to(place, timeout)`, `breakpoint(place)`, `clear_breakpoint(place)`, `watchpoint(name, access)`, `clear_watchpoint(name, access)` |
| State | `state()`, `why()` (as a sentence), `wait_halt(timeout)` |
| Values | `t["name"]`, `t["name"] = 3`, `t["queue->length"]`, `read(address, size)`, `write(address, data)`, `register("pc")`, `register("r0", 5)` |
| Plot | `plot(names...)`, `unplot(names...)`, only with `window()` |
| Record | `record(names, seconds)`, or `with t.recording(names) as r:` to do other things meanwhile |
| Recording | `r["name"]`, `r.time`, `len(r)`, `r.rate`, `r.lost`, `r.restarts`, `r.save_csv(path)` |
| Writes | `record_writes(names, seconds)`, or `with t.recording_writes(names) as w:`, through SWO: `w["name"]`, `w.time["name"]`, `len(w)`, `w.lost`, `w.partial`, `w.restarts` |
| Time | `profile(seconds)` for the functions, `load(seconds)` for tasks (FreeRTOS, ThreadX, RTX5, Zephyr) and interrupts, `tasks()`; `with t.profiling() as p:` and `with t.measuring_load() as l:` to do other things meanwhile |
| Events | `trace(seconds)`, or `with t.tracing() as e:`, from a program with SEGGER SystemView: `e.interrupts`, `e.tasks`, `e.timers`, `e.marks`, `e.runs`, `e.stretches`, `e.notes`, `e.lost` |
| Wait | `wait_until("g_state == 3", timeout)` |
| Keep | `snapshot("crash.core")`, for the window to open later (see `docs/debugging.md`) |
| Text | `text(timeout)`, `wait_text(pattern, timeout)`, `send(text)`, through SEGGER RTT |

- **Places** are functions, lines such as `"main.c:42"`, or addresses. A line without code stands for the next one that has some.
- **Values:** structs are dictionaries, arrays are lists, enums are their names, and text in a `char` array is a string. A dictionary
  with only some members changes only those. A value that does not fit is refused before anything is written.
- **Expressions** in `record` and `wait_until` are those of the window: see `README.md`.
- **Shares of the time** are from 0 to 1, by sampling. The more seconds, the better: 1 s has some 10,000 samples. So a test can say
  `assert t.load(2).idle > 0.2`, `assert t.profile()["crc32"] < 0.05`, or that no task is short of stack:
  `assert all(x["stack_size"] - x["stack_peak"] > 100 for x in t.tasks())`.
- **Exact times** come from a program with SEGGER SystemView (see `docs/events.md`): `e = t.trace(2)` has every interrupt, task switch,
  mark and message. `assert e.interrupts["Timer"].longest < 50e-6`, or `e.tasks["control"].longest_wait < 1e-3`, misses nothing as long as
  `e.lost` is 0. `e.runs` lists who had the core from when to when, and `e.stretches` what the program marked itself. To see values along
  with that, record them at the same time: `with t.recording("speed") as r, t.tracing() as e: ...`. `e.start - r.start` is how much later
  the times of the trace begin. It works on a Cortex-M0+ too, if the firmware makes its own time stamps; `e.own_clock` is true then.
- **Every write** to up to four variables comes from the chip itself through SWO, without a change to the firmware. So a test can tell that a
  state machine took the right way, even through states that lasted a microsecond: `w = t.record_writes("g_state", 1)`, then `list(w["g_state"])` and
  `w.time["g_state"]`. Nothing was missed as long as `w.lost` is 0. To see all from a reset on, start the recording while the core is halted:
  `t.reset(halt=True)`, and then `with t.recording_writes("g_state") as w: t.resume(); time.sleep(1)`. It goes on for about 50 ms after the block.
  Times between two writes are right to 0.3 µs, but to 0.1 ms only in the first 0.1 s after a halt.
  SWO has to be wired to the probe, and has its limits: see `docs/debugging.md`. `record_writes` takes `baud=`, `registers=` and `trace_mhz=` for it,
  while a window uses those from its Target menu, and need not have SWO on.
- **Cores:** `core=1` is the second core of a chip, with the ELF that runs there. Until another core has started it, its state is "held in
  reset", and nothing can be read. `program()` needs core 0. A window uses the core that is chosen there.
- **Chips:** `chip` is not needed for a program in RAM, for most GDB servers, or if the window has programmed that ELF before.

## Good to know

- **Every wait has a time limit**, of 5 seconds if you give none. What goes wrong is an exception: `bmdebug.Error`, or one of
  `ConnectionLost`, `Timeout` and `Halted`, which are kinds of it.
- **At the end** of a script, also when it fails or is killed, its breakpoints are removed and the core runs on.
- **`connect` neither resets nor halts** (most GDB servers halt for a moment). Reset first if the test depends on where the program is.
- **A crash halts the core**, without opening the window that explains faults, unless you connect with `catch_faults=False`.
- **Snapshots hold all of the RAM**, which can include keys and passwords, and no peripheral registers. A running core is halted while one
  is taken, and then goes on.
- **A struct is read while the program runs**, so its members can be from different moments. Halt first if that matters.
- **Short events can be missed:** `wait_until` looks about every millisecond or two, not at every change. A recording is quicker, and a
  watchpoint or `record_writes` misses nothing.
- **Lost samples are counted**, in `r.lost`. A recording holds 30 million numbers at most.
- **One at a time:** a probe can only be used by one program, so press Disconnect in the window before `connect()`, or use `window()`.

## How it works

    script.py  ── bmdebug.py ──  pipe  ──  bmdebug-cli  ──  probe library  ──  target

    script.py  ── bmdebug.py ──  local socket or named pipe  ──  the window  ──  target

`bmdebug-cli` takes one JSON request per line on its input, such as `{"id": 1, "do": "get", "name": "g_counter"}`, and answers each with a
line that has either `result`, or `error` and `kind`. No network port is opened. Other languages can use it too, but the requests may
still change. They are carried out in `app/script_host.cpp`.

Tests: `tests/script_test.py` against an imitation target, also on GitHub, and `tests/script_board_test.py` on the board. Both also go
through a window: `tests/script_window.cpp`.

## Not planned

Stepping by source line, call stacks and local variables, since those come from GDB, which has Python scripting itself.
