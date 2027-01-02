"""Measure and test firmware from Python, through bmdebug. See docs/scripting.md.

    import bmdebug

    with bmdebug.connect("app.elf") as t:
        t.program(chip="MCXN947")
        t["motor.gains.kp"] = 1.5
        r = t.record(["motor.speed"], seconds=2)
        assert abs(r["motor.speed"][-1] - 100) < 2

Needs Python 3.9 or later, and nothing else but the program bmdebug-cli.
"""
import array
import base64
import collections
import csv
import errno
import getpass
import io
import itertools
import json
import math
import os
import pathlib
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

__all__ = ["connect", "window", "probes", "Target", "Window", "Recording", "Trace", "State", "Error", "ConnectionLost", "Timeout", "Halted"]


class Error(Exception):
    """Something could not be done. The message says why."""


class ConnectionLost(Error):
    """There is no connection to the target, or no longer."""


class Timeout(Error, TimeoutError):
    """What was waited for did not happen in time."""


class Halted(Error):
    """The core stopped, for instance at a fault, while something else was waited for."""


_KINDS = {"connection": ConnectionLost, "timeout": Timeout, "halted": Halted}


def _helper():
    name = "bmdebug-cli.exe" if os.name == "nt" else "bmdebug-cli"
    chosen = os.environ.get("BMDEBUG_CLI")
    if chosen:
        return chosen
    here = pathlib.Path(__file__).resolve().parent
    for folder in (here, here.parent, here.parent / "build", here.parent / "build" / "windows", here.parent.parent / "bin"):
        if (folder / name).is_file():
            return str(folder / name)
    found = shutil.which(name)
    if found:
        return found
    raise Error(f"{name} was not found next to bmdebug.py, in the build folder or in PATH. "
                "Set the environment variable BMDEBUG_CLI to where it is")


def _decode(value):
    """What JSON cannot say: infinities, NaN and very large numbers."""
    if "$float" in value:
        return float(value["$float"])
    if "$int" in value:
        return int(value["$int"])
    return value


def _encode(value):
    if isinstance(value, dict):
        return {str(k): _encode(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_encode(v) for v in value]
    if value is None or isinstance(value, (bool, str)):
        return value
    if hasattr(value, "tolist"):  # numpy
        return _encode(value.tolist())
    if isinstance(value, float):
        return value if math.isfinite(value) else {"$float": repr(value)}
    if isinstance(value, int):
        return value if abs(value) < 1 << 53 else {"$int": str(value)}
    raise TypeError(f"cannot send a {type(value).__name__} to the target")


class _Link:
    """Asks something that carries out requests: one line of JSON each, and one for the answer."""

    def __init__(self):
        self._count = 0
        self._open = True

    def ask(self, what, **values):
        if not self._open:
            raise ConnectionLost("the connection has been closed")
        self._count += 1
        request = {"id": self._count, "do": what, **{k: v for k, v in values.items() if v is not None}}
        try:
            self._write(json.dumps(request, allow_nan=False).encode() + b"\n")
        except OSError:
            pass  # the missing answer tells
        while True:
            try:
                line = self._read()
            except OSError:
                line = b""
            if not line:
                self._open = False
                raise self._ended()
            answer = json.loads(line, object_hook=_decode)
            # Not one that Ctrl+C kept from being read. One without a number is about the connection.
            if answer.get("id", self._count) == self._count:
                break
        if "error" in answer:
            raise _KINDS.get(answer.get("kind"), Error)(answer["error"])
        return answer.get("result")


class _Helper(_Link):
    def __init__(self):
        super().__init__()
        flags = {}
        if os.name == "nt":
            flags["creationflags"] = subprocess.CREATE_NO_WINDOW
        else:
            flags["start_new_session"] = True  # so Ctrl+C only reaches the script
        try:
            self._process = subprocess.Popen([_helper()], stdin=subprocess.PIPE, stdout=subprocess.PIPE, **flags)
        except OSError as e:
            raise Error(f"bmdebug-cli could not be started: {e}") from None

    def _write(self, line):
        self._process.stdin.write(line)
        self._process.stdin.flush()

    def _read(self):
        return self._process.stdout.readline()

    def _ended(self):
        code = self._process.wait()
        self._process = None
        if code == 0xC0000135:  # what Windows says for a missing DLL
            return Error("bmdebug-cli does not find its DLLs. Add MSYS2's folder with them to PATH, usually "
                         r"C:\msys64\ucrt64\bin, or use the zip file made by tools/windows_zip.py")
        return ConnectionLost(f"bmdebug-cli has ended unexpectedly, with exit code {code}")

    def close(self):
        self._open = False
        process, self._process = self._process, None
        if process is None:
            return
        try:
            process.stdin.close()  # it then removes breakpoints and lets the core run
        except OSError:
            pass
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        process.stdout.close()


def _window_name():
    """Where the window listens. It is ScriptServer::defaultName() that decides."""
    chosen = os.environ.get("BMDEBUG_SOCKET")
    if chosen:
        return chosen
    if os.name == "nt":
        return "\\\\.\\pipe\\bmdebug-" + os.environ.get("USERNAME", "")
    folder = os.environ.get("XDG_RUNTIME_DIR") or os.path.join(tempfile.gettempdir(), "runtime-" + getpass.getuser())
    return os.path.join(folder, "bmdebug.socket")


class _WindowLink(_Link):
    def __init__(self):
        super().__init__()
        self._socket = None
        end = time.monotonic() + 2
        while True:
            try:
                if os.name == "nt":  # a named pipe
                    self._raw = open(_window_name(), "r+b", buffering=0)
                else:
                    self._socket = socket.socket(socket.AF_UNIX)
                    self._socket.connect(_window_name())
                    self._raw = self._socket.makefile("rwb", buffering=0)
                break
            except OSError as e:
                if self._socket:
                    self._socket.close()
                if getattr(e, "winerror", None) == 231 or (os.name == "nt" and e.errno == errno.EINVAL):  # all of it is busy
                    if time.monotonic() < end:
                        time.sleep(0.02)
                        continue
                raise ConnectionLost("there is no window of bmdebug that scripts can control. "
                                     "Open one, and switch on Target > Allow scripts in it") from None
        self._reader = io.BufferedReader(self._raw, 1 << 16)

    def _write(self, line):
        left = memoryview(line)
        while left:
            left = left[self._raw.write(left):]

    def _read(self):
        return self._reader.readline()

    def _ended(self):
        self.close()
        return ConnectionLost("the window has been closed, or does not allow scripts any more")

    def close(self):
        if self._open:
            try:  # the next script may follow at once, so wait until this one has let go
                self.ask("close")
            except Error:
                pass
        self._open = False
        self._reader.close()
        if self._socket:
            self._socket.close()


def probes(probe=None):
    """The debug probes that are plugged in: a list of dictionaries with probe, serial, name and problem."""
    helper = _Helper()
    try:
        return helper.ask("probes", probe=probe)
    finally:
        helper.close()


def connect(elf=None, *, probe="cmsis-dap", serial=None, server=None, speed=None, pin_reset=False, catch_faults=True, core=0):
    """Connects to a target without halting or resetting it.

    elf           the program it runs, for the names. Without it only addresses work.
    probe         "cmsis-dap", "jlink", or "esp-jtag" for an Espressif chip on its own USB
    serial        which probe, if there are several: see probes()
    server        a GDB server to use instead of a probe, such as "localhost:2331"
    speed         of SWD in Hz; 8 MHz if not given
    pin_reset     hold the reset pin while connecting
    catch_faults  halt when the program crashes, so that waiting for something fails with the reason
    core          which core of a chip with several, counted from 0. Give the ELF that runs on it. Flash is
                  programmed through core 0. A GDB server has a port for each core instead
    """
    return Target(elf, probe=probe, serial=serial, server=server, speed=speed, pin_reset=pin_reset, catch_faults=catch_faults, core=core)


def window(elf=None, *, catch_faults=True):
    """Controls the window of bmdebug that is open, instead of connecting by itself. Everything of
    connect() works, and the window shows it. It needs Target > Allow scripts there.

    elf           the program to open in the window. Without it, the one that is open
    catch_faults  as for connect()

    The window connects with its own settings, unless it is connected already, and stays connected
    afterwards. The core is left as it is then, so that one can look at what happened."""
    return Window(elf, catch_faults=catch_faults)


class State:
    """What the core is doing. Prints as a sentence.

    state     "running", "sleeping", "halted", "locked up", or "held in reset"
              while another core has not started it
    reason    why it halted: "breakpoint", "watchpoint", "step", "request", "fault", "reset" or ""
    fault     such as "division by zero", or ""
    pc, function, file, line    where, while halted
    restarts  how often it was reset since connecting, other than by us
    """

    def __init__(self, values):
        self.state = values["state"]
        self.reason = values.get("reason", "")
        self.fault = values.get("fault", "")
        self.pc = values.get("pc")
        self.function = values.get("function", "")
        self.file = values.get("file", "")
        self.line = values.get("line", 0)
        self.restarts = values.get("restarts", 0)
        self._text = values["text"]

    @property
    def halted(self):
        return self.state in ("halted", "locked up")

    def __str__(self):
        return self._text

    def __repr__(self):
        return f"<State: {self._text}>"


def _numbers(text):
    all = array.array("d")
    all.frombytes(base64.b64decode(text))
    if sys.byteorder == "big":
        all.byteswap()
    return all


class Recording:
    """Samples of some variables. r["name"] are the values and r.time the seconds from the start,
    both as arrays of float, which numpy and matplotlib take as they are."""

    def __init__(self, names):
        self.names = list(names)
        self.time = array.array("d")
        self.start = 0.0    # when it began, for comparing with a Trace
        self.lost = 0       # samples that were taken but not kept
        self.restarts = 0   # resets of the target during the recording
        self._columns = {n: array.array("d") for n in self.names}

    def _start(self):
        return {"names": self.names}

    def _fill(self, result):
        columns = [_numbers(text) for text in result["columns"]]
        self.start = result["start"]
        self.time = columns[0]
        if self.time:
            start = self.time[0]
            self.time = array.array("d", (t - start for t in self.time))
        self._columns = dict(zip(self.names, columns[1:]))
        self.lost = result["lost"]
        self.restarts = result["restarts"]

    def __getitem__(self, name):
        return self._columns[name]

    def __contains__(self, name):
        return name in self._columns

    def __iter__(self):
        return iter(self.names)

    def __len__(self):
        return len(self.time)

    @property
    def rate(self):
        """Samples per second, on average."""
        return (len(self.time) - 1) / self.time[-1] if len(self.time) > 1 and self.time[-1] > 0 else 0.0

    def save_csv(self, path):
        def text(v):
            return "" if math.isnan(v) else str(int(v)) if math.isfinite(v) and v == int(v) else repr(v)
        with open(path, "w", newline="", encoding="utf-8") as f:
            out = csv.writer(f, lineterminator="\n")
            out.writerow(["time_s", *self.names])
            for t, *values in zip(self.time, *(self._columns[n] for n in self.names)):
                out.writerow([f"{t:.9f}", *map(text, values)])

    def __repr__(self):
        return f"<Recording of {', '.join(self.names)}: {len(self)} samples>"


class Profile:
    """Which functions took the time: p["main"] is the share of main, from 0 to 1, and p.functions
    has all of them, the largest first. p.lines has them by line, such as ("main.c", 42)."""

    def __init__(self):
        self.samples = 0
        self.seconds = 0.0
        self.functions = {}
        self.lines = {}

    def _start(self):
        return {"kind": "profile"}

    def _fill(self, result):
        self.samples = result["samples"]
        self.seconds = result["seconds"]
        for f in result["functions"]:
            name = f["name"] or "(unknown)"
            self.functions[name] = self.functions.get(name, 0) + f["samples"] / self.samples
            for at in f["lines"]:
                if at["line"]:
                    key = (re.split(r"[/\\]", at["file"])[-1], at["line"])
                    self.lines[key] = self.lines.get(key, 0) + at["samples"] / self.samples
        for shares in (self.functions, self.lines):
            ordered = sorted(shares.items(), key=lambda item: -item[1])
            shares.clear()
            shares.update(ordered)

    def __getitem__(self, name):
        return self.functions.get(name, 0.0)

    def __contains__(self, name):
        return name in self.functions

    def __iter__(self):
        return iter(self.functions)

    def __repr__(self):
        return "<Profile: " + ", ".join(f"{n} {s:.1%}" for n, s in list(self.functions.items())[:5]) + f", {self.samples} samples>"


class Load:
    """How much of the time each task had the core, from 0 to 1: load["worker"].

    tasks       the shares of all tasks that ran, by name, the largest first
    idle        that of the idle task
    interrupts  those of the interrupts, by their number in the vector table. SysTick is 15, and the
                chip's own begin at 16. What interrupts take is not in the tasks' shares.
    """

    def __init__(self):
        self.seconds = 0.0
        self.tasks = {}
        self.idle = 0.0
        self.interrupts = {}

    def _start(self):
        return {"kind": "load"}

    def _fill(self, result):
        self.seconds = result["seconds"]
        for t in sorted(result["tasks"], key=lambda t: -t["share"]):
            self.tasks[t["name"]] = self.tasks.get(t["name"], 0) + t["share"]
            if t["idle"]:
                self.idle += t["share"]
        self.interrupts = {int(n): share for n, share in result["interrupts"].items()}

    def __getitem__(self, name):
        return self.tasks.get(name, 0.0)

    def __contains__(self, name):
        return name in self.tasks

    def __iter__(self):
        return iter(self.tasks)

    def __repr__(self):
        shares = [*self.tasks.items(), ("interrupts", sum(self.interrupts.values()))]
        return "<Load: " + ", ".join(f"{n} {s:.1%}" for n, s in shares) + ">"


class Activity:
    """What a trace tells of one interrupt, task, software timer or marked stretch. Times in seconds.

    count          how often it ran. A task's runs are counted from switch to switch
    total, share   how long it had the core itself, and as a part of all the time, from 0 to 1. For a marked
                   stretch, from its start to its stop
    longest        its longest run from start to end, with what came in between
    longest_at     when that began, or None
    longest_wait   tasks: the longest that it was ready to run while something else did, and _at when
    """

    def __init__(self, values, known):
        self.name = values["name"]
        self.count = values.get("count", 0)
        self.total = values.get("total", 0.0)
        self.share = self.total / known if known else 0.0
        self.longest = values.get("longest", 0.0)
        self.longest_at = values.get("longest_at")
        self.longest_wait = values.get("longest_wait", 0.0)
        self.longest_wait_at = values.get("longest_wait_at")

    def __repr__(self):
        return f"<{self.name}: {self.count} times, {self.share:.1%}, longest {self.longest * 1e6:.1f} us>"


Run = collections.namedtuple("Run", "begin end kind name")
Note = collections.namedtuple("Note", "time level text")


class Trace:
    """What the program recorded of itself with SEGGER SystemView. Times are in seconds from the start.

    interrupts, tasks, timers, marks   an Activity for each, by name. Marks are stretches between
                MarkStart() and MarkStop()
    idle, scheduler   their parts of the time, from 0 to 1
    runs        who had the core, in order: begin, end, kind and name. Kinds are those above in the singular, "idle",
                "scheduler", "halted" and "unknown", as after lost events. The last million at most
    stretches   the same for each marked stretch
    notes       messages and single marks: time, level and text. Levels are "message", "warning", "error",
                "mark" and "lost". The last 10,000 at most
    events, lost, restarts   how many events, how many are missing, and resets of the target
    own_clock   True if the time stamps come from the program, and not the cycle counter, as on a Cortex-M0+. Then these times
                can be a ms or so off from those of a Recording, but not from each other
    start       when it began, as in a Recording: trace.start - r.start is how much later than that
    """
    _asks = "trace", "traced"

    def __init__(self):
        self.seconds = self.start = self.idle = self.scheduler = 0.0
        self.events = self.lost = self.restarts = 0
        self.own_clock = False
        self.interrupts, self.tasks, self.timers, self.marks = {}, {}, {}, {}
        self.runs, self.stretches, self.notes = [], [], []

    def _start(self):
        return {}

    def _fill(self, result):
        self.start, self.seconds = result["start"], result["seconds"]
        self.own_clock = result["own_clock"]
        self.events, self.lost, self.restarts = result["events"], result["lost"], result["restarts"]
        who = result["who"]
        groups = {"interrupt": self.interrupts, "task": self.tasks, "timer": self.timers, "mark": self.marks}
        for values in who:
            a = Activity(values, result["known"])
            if values["kind"] in groups:
                name = a.name
                for i in itertools.count(2):  # nothing keeps two tasks from having the same one
                    if name not in groups[values["kind"]]:
                        break
                    name = f"{a.name} #{i}"
                values["name"] = a.name = name
                groups[values["kind"]][name] = a
            elif values["kind"] in ("idle", "scheduler"):
                setattr(self, values["kind"], a.share)

        def spans(text):
            c = _numbers(text)
            return [Run(c[i], c[i + 1], who[int(c[i + 2])]["kind"], who[int(c[i + 2])]["name"]) for i in range(0, len(c), 3)]
        self.runs, self.stretches = spans(result["runs"]), spans(result["marked"])
        self.notes = [Note(*n) for n in result["notes"]]

    def __repr__(self):
        return f"<Trace: {self.events} events in {self.seconds:.3f} s, {self.lost} lost, idle {self.idle:.1%}>"


class Writes:
    """Every write to some variables, as the chip reported it through SWO. w["name"] are the values, in order, and
    w.time["name"] when each was written, in seconds from the first write to any of them. Both are arrays of float.

    lost       how often some went missing. If it is 0, nothing did
    partial    writes to only a part of a variable, such as one byte of four, which are left out
    restarts   resets of the target during the recording
    start      when the first was, as in a Recording: w.start - r.start is how much later than that
    """
    _asks = "writes", "written"

    def __init__(self, names, **how):
        self.names = list(names)
        self.time = {n: array.array("d") for n in self.names}
        self.start = 0.0
        self.lost = self.partial = self.restarts = 0
        self._how = {key: value for key, value in how.items() if value is not None}
        self._values = {n: array.array("d") for n in self.names}

    def _start(self):
        return {"names": self.names, **self._how}

    def _fill(self, result):
        self.start = result["start"]
        for name, (times, values) in zip(self.names, result["columns"]):
            self.time[name] = array.array("d", (t - self.start for t in _numbers(times)))
            self._values[name] = _numbers(values)
        self.lost, self.partial, self.restarts = result["lost"], result["partial"], result["restarts"]

    def __getitem__(self, name):
        return self._values[name]

    def __contains__(self, name):
        return name in self._values

    def __iter__(self):
        return iter(self.names)

    def __len__(self):
        return sum(map(len, self._values.values()))

    def __repr__(self):
        return "<Writes: " + ", ".join(f"{len(v)} to {n}" for n, v in self._values.items()) + f", lost {self.lost}>"


class _Running:
    def __init__(self, target, recording):
        self._target = target
        self._recording = recording
        self._begin, self._end = getattr(recording, "_asks", ("record", "recorded"))

    def __enter__(self):
        self._target._ask(self._begin, **self._recording._start())
        return self._recording

    def __exit__(self, kind, *_):
        try:
            result = self._target._ask(self._end)
        except Error:
            if kind is None:  # or else that one matters more
                raise
        else:
            self._recording._fill(result)


class Target:
    """A connected target. Made by connect()."""

    def __init__(self, elf, **how):
        self.name = ""
        self.breakpoints = set()  # their addresses
        self.watchpoints = set()  # names and accesses
        self._seen = ""
        self._helper = self._link()
        try:
            result = self._ask("connect", elf=None if elf is None else os.path.abspath(os.fspath(elf)), **how)
        except BaseException:
            self._helper.close()
            raise
        self.name = result["name"]
        self.live = result["live"]        # whether memory can be read while the core runs

    _link = _Helper

    def _ask(self, what, **values):
        return self._helper.ask(what, **values)

    def close(self):
        """Removes the breakpoints, lets the core run and disconnects. Also happens if the script fails."""
        self._helper.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def __repr__(self):
        return f"<Target: {self.name}>"

    # The program and its execution

    def program(self, chip=None, *, pack=None, stop_at_main=False):
        """Puts the program of the ELF into the target, and starts it. Only what differs is written.

        chip    whose CMSIS pack has the flash routines, such as "MCXN947". Not needed for a program
                in RAM, with most GDB servers, or if the window has programmed this ELF before
        pack    a .pack file, if it is not where pyOCD or Arm's tools keep theirs
        """
        self._seen = ""
        result = self._ask("program", chip=chip, pack=None if pack is None else os.path.abspath(os.fspath(pack)), stop_at_main=stop_at_main)
        return result

    def reset(self, halt=False):
        """Restarts the program, or with halt=True stops before its first instruction."""
        self._seen = ""
        self._ask("reset", halt=halt)

    def halt(self):
        self._ask("halt")

    def resume(self):
        self._ask("resume")

    def step(self):
        """Carries out one instruction."""
        self._ask("step")

    def run_to(self, place, timeout=5):
        """Runs until a function, a line such as "main.c:42", or an address."""
        return State(self._ask("run_to", place=self._place(place), timeout=timeout))

    def wait_halt(self, timeout=5):
        """Waits until the core halts, for instance at a breakpoint, and returns its state."""
        return State(self._ask("wait_halt", timeout=timeout))

    @property
    def matches(self):
        """Whether the target has the program of the ELF. Compared on connecting, and if it was another one, again after a reset."""
        return self._ask("state")["matches"]

    def state(self):
        return State(self._ask("state"))

    def why(self):
        """What the core is doing, and why it stopped, as a sentence."""
        return str(self.state())

    @staticmethod
    def _place(place):
        return hex(place) if isinstance(place, int) else place

    def breakpoint(self, place):
        """Halts at a function, a line such as "main.c:42", or an address. Returns the address."""
        address = self._ask("breakpoint", place=self._place(place))
        self.breakpoints.add(address)
        return address

    def clear_breakpoint(self, place):
        self.breakpoints.discard(self._ask("breakpoint", place=self._place(place), on=False))

    def watchpoint(self, name, access="write"):
        """Halts when a variable is accessed: "write", "read" or "any"."""
        self._check_access(access)
        self._ask("watchpoint", name=name, access=access)
        self.watchpoints.add((name, access))

    def clear_watchpoint(self, name, access="write"):
        self._check_access(access)
        self._ask("watchpoint", name=name, access=access, on=False)
        self.watchpoints.discard((name, access))

    @staticmethod
    def _check_access(access):
        if access not in ("write", "read", "any"):
            raise ValueError('access has to be "write", "read" or "any"')

    # Values

    def __getitem__(self, name):
        """A variable or a part of one. Structs are dictionaries, arrays are lists, enums their names."""
        return self._ask("get", name=name)

    def __setitem__(self, name, value):
        self._ask("set", name=name, value=_encode(value))

    def read(self, address, size):
        """Bytes from memory."""
        return base64.b64decode(self._ask("read", address=address, size=size))

    def write(self, address, data):
        """Writes bytes to memory."""
        self._ask("write", address=address, data=base64.b64encode(bytes(data)).decode())

    def register(self, name, value=None):
        """A CPU register of the halted core, such as "pc", "r0" or "s0". With a value, changes it."""
        return self._ask("register", name=name, value=value)

    # Over time

    def recording(self, names):
        """Records while the block runs: with t.recording(["speed"]) as r: ... r is filled at its end."""
        return _Running(self, Recording([names] if isinstance(names, str) else names))

    def record(self, names, seconds):
        """Records variables and expressions, such as "target - speed", for some time."""
        with self.recording(names) as r:
            time.sleep(seconds)
        return r

    def recording_writes(self, names, *, baud=None, registers=None, trace_mhz=None):
        """Has the chip report each write to up to four variables while the block runs: with t.recording_writes("state") as w: ...
        w is filled at its end. That needs the chip's SWO pin wired to the probe, and variables of 1, 2 or 4 bytes.

        The rest is not for window(), which has settings of its own for it:
        baud        4,000,000 if you give none
        registers   what to write to route the pin and its clock, if the chip is not known: "0x40000268 = 0", one to a line
        trace_mhz   the trace clock that results from that
        """
        return _Running(self, Writes([names] if isinstance(names, str) else names, baud=baud, registers=registers, trace_mhz=trace_mhz))

    def record_writes(self, names, seconds, **how):
        """Every write to up to four variables for some time, however short a value lasted. See recording_writes()."""
        with self.recording_writes(names, **how) as w:
            time.sleep(seconds)
        return w

    def profiling(self):
        """Finds out where the time goes while the block runs: with t.profiling() as p: ..."""
        return _Running(self, Profile())

    def profile(self, seconds=1):
        """Which functions take the time. The program needs no change for it."""
        with self.profiling() as p:
            time.sleep(seconds)
        return p

    def measuring_load(self):
        """Finds out which tasks have the core while the block runs: with t.measuring_load() as load: ..."""
        return _Running(self, Load())

    def load(self, seconds=1):
        """How much of the time each task of FreeRTOS, ThreadX, RTX5 or Zephyr, and the interrupts, have the core. With FreeRTOS on
        several cores, 1.0 is all of them together, and the interrupts are those of the core that this is connected to."""
        with self.measuring_load() as load:
            time.sleep(seconds)
        return load

    def tracing(self):
        """Collects what the program records with SEGGER SystemView while the block runs: with t.tracing() as e: ..."""
        return _Running(self, Trace())

    def trace(self, seconds=1):
        """Every interrupt, task switch, mark and message with its exact time, from a program with SEGGER SystemView."""
        with self.tracing() as e:
            time.sleep(seconds)
        return e

    def tasks(self):
        """The tasks of FreeRTOS, ThreadX, RTX5 or Zephyr: dictionaries with name, state, priority, idle, waiting_for, stack_size and
        stack_peak, the most it ever used. These two are in bytes, or None if the program does not tell."""
        return self._ask("tasks")

    def wait_until(self, condition, timeout=5):
        """Waits until an expression is true, such as "g_state == 3", and returns its value."""
        return self._ask("wait_until", condition=condition, timeout=timeout)

    def snapshot(self, path):
        """Saves the program, the RAM and the registers to a .core file, which the window can open later.
        A running core is halted for that and then goes on. RAM can include keys and passwords."""
        self._ask("snapshot", path=os.path.abspath(os.fspath(path)))

    # Text through SEGGER RTT

    def text(self, timeout=0, channel=0):
        """What the program has printed since the last call. With a timeout, waits for something."""
        seen, self._seen = self._seen, ""
        return seen + self._ask("text", timeout=0 if seen else timeout, channel=channel)

    def wait_text(self, pattern, timeout=5, channel=0):
        """Waits for text that fits a regular expression, and returns the match. What came after it
        is kept for the next call."""
        end = time.monotonic() + timeout
        while True:
            match = re.search(pattern, self._seen)
            if match:
                self._seen = self._seen[match.end():]
                return match
            left = end - time.monotonic()
            if left <= 0:
                last = self._seen[-200:]
                raise Timeout(f"waited {timeout} s for {pattern!r}, " + (f"but the last text was {last!r}" if last else "but there was no text"))
            self._seen += self._ask("text", timeout=min(left, 1), channel=channel)

    def send(self, text, channel=0):
        """Sends text to the program."""
        self._ask("send", text=text, channel=channel)


class Window(Target):
    """The window of bmdebug, and the target it is connected to. Made by window()."""

    _link = _WindowLink

    def plot(self, *names):
        """Adds variables or expressions to the plot, where they stay."""
        self._ask("plot", names=names)

    def unplot(self, *names):
        """Takes them off again."""
        self._ask("plot", names=names, on=False)

    def close(self):
        """Removes the script's breakpoints. The window stays connected, and the core as it is."""
        self._helper.close()
