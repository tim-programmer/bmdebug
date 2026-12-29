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
| Connect | `connect(elf, probe=, serial=, server=, speed=, pin_reset=, catch_faults=)`, `close()`, `probes()` |
| Program | `program(chip, pack=, stop_at_main=)`, `reset()`, `reset(halt=True)`, `matches` |
| Run | `halt()`, `resume()`, `step()` (one instruction), `run_to(place, timeout)`, `breakpoint(place)`, `clear_breakpoint(place)`, `watchpoint(name, access)`, `clear_watchpoint(name, access)` |
| State | `state()`, `why()` (as a sentence), `wait_halt(timeout)` |
| Values | `t["name"]`, `t["name"] = 3`, `read(address, size)`, `write(address, data)`, `register("pc")`, `register("r0", 5)` |
| Record | `record(names, seconds)`, or `with t.recording(names) as r:` to do other things meanwhile |
| Recording | `r["name"]`, `r.time`, `len(r)`, `r.rate`, `r.lost`, `r.restarts`, `r.save_csv(path)` |
| Wait | `wait_until("g_state == 3", timeout)` |
| Keep | `snapshot("crash.core")`, for the window to open later (see `docs/debugging.md`) |
| Text | `text(timeout)`, `wait_text(pattern, timeout)`, `send(text)`, through SEGGER RTT |

- **Places** are functions, lines such as `"main.c:42"`, or addresses. A line without code stands for the next one that has some.
- **Values:** structs are dictionaries, arrays are lists, enums are their names, and text in a `char` array is a string. A dictionary
  with only some members changes only those. A value that does not fit is refused before anything is written.
- **Expressions** in `record` and `wait_until` are those of the window: see `README.md`.
- **Chips:** `chip` is not needed for a program in RAM, for most GDB servers, or if the window has programmed that ELF before.

## Good to know

- **Every wait has a time limit**, of 5 seconds if you give none. What goes wrong is an exception: `bmdebug.Error`, or one of
  `ConnectionLost`, `Timeout` and `Halted`, which are kinds of it.
- **At the end** of a script, also when it fails or is killed, its breakpoints are removed and the core runs on.
- **`connect` neither resets nor halts** (most GDB servers halt for a moment). Reset first if the test depends on where the program is.
- **A crash halts the core**, unless you connect with `catch_faults=False`.
- **Snapshots hold all of the RAM**, which can include keys and passwords, and no peripheral registers. A running core is halted while one
  is taken, and then goes on.
- **A struct is read while the program runs**, so its members can be from different moments. Halt first if that matters.
- **Short events can be missed:** `wait_until` looks about every millisecond or two, not at every change. A recording is quicker, and a
  watchpoint misses nothing.
- **Lost samples are counted**, in `r.lost`. A recording holds 30 million numbers at most.
- **One at a time:** a probe can only be used by one program, so disconnect the window first, for now.

## How it works

    script.py  ── bmdebug.py ──  pipe  ──  bmdebug-cli  ──  probe library  ──  target

`bmdebug-cli` takes one JSON request per line on its input, such as `{"id": 1, "do": "get", "name": "g_counter"}`, and answers each with a
line that has either `result`, or `error` and `kind`. No network port is opened. Other languages can use it too, but the requests may
still change. They are carried out in `app/script_host.cpp`.

Tests: `tests/script_test.py` against an imitation target, also on GitHub, and `tests/script_board_test.py` on the board.

## Still to come

**Control of the open window:** the same script drives the window, and you watch the plots. Over a local socket that is off until you
switch it on, as other programs on the computer could use it too.

Not planned: stepping by source line, call stacks and local variables, since those come from GDB, which has Python scripting itself.
Events, profile and FreeRTOS tasks can follow later.
