"""Connects through NXP's LinkServer, which only reads memory if started with --attach, and else leaves the core in
a routine of its own. The board must have poc-flash.elf in its flash.

linkserver_test.py ELF BUILD LINKSERVER [PROBE [OTHER_ELF]]
"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../python"))
import bmdebug

elf, build, program = sys.argv[1:4]
probe = sys.argv[4:]
failures = 0


def check(good, what):
    global failures
    failures += not good
    print("ok   " if good else "FAIL ", what, flush=True)


class Server:
    def __init__(self, *options):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.log = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen(
            [program, "gdbserver", *options, *(["--probe", probe[0]] if probe else []), "--gdb-port", str(self.port), "--semihost-port", "-1",
             "-u", "none", "MCXN947:FRDM-MCXN947"], stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)
        for _ in range(100):  # connecting to see whether it is there would end it
            self.log.seek(0)
            if "listening" in self.log.read():
                break
            time.sleep(0.1)
        time.sleep(0.3)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        try:
            os.killpg(self.process.pid, signal.SIGKILL)  # with the programs that it started
        except ProcessLookupError:
            pass
        self.process.wait()
        time.sleep(0.5)


class Window:
    def __init__(self, port):
        env = dict(os.environ, BMDEBUG_SOCKET=os.path.join(tempfile.mkdtemp(), "s"), QT_QPA_PLATFORM="offscreen")
        self.process = subprocess.Popen([os.path.join(build, "script_window"), elf, f"localhost:{port}"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.process.stdout.readline()
        self.ask("start")

    def ask(self, question):
        self.process.stdin.write(question + "\n")
        self.process.stdin.flush()
        return self.process.stdout.readline().strip()

    def messages(self, seconds):
        found, end = set(), time.time() + seconds
        while time.time() < end:
            found.add(self.ask("message"))
            time.sleep(0.1)
        return " | ".join(m for m in found if m)

    def close(self):
        self.process.communicate(timeout=20)


def counts(t):
    before = t["g_counter"]
    time.sleep(0.3)
    return t["g_counter"] > before


os.environ["BMDEBUG_CLI"] = os.path.join(build, "bmdebug-cli")
with bmdebug.connect(elf, **({"serial": probe[0]} if probe else {})) as t:  # so that the program runs
    t.reset()
    check(t.matches and counts(t), "the board runs the program")

with Server("--attach") as s, bmdebug.connect(elf, server=f"localhost:{s.port}") as t:
    check(t.live and t.matches and counts(t), "--attach: it goes on, and can be read")
    with t.recording("g_counter") as r:
        time.sleep(1)
    check(len(r) > 50 and r["g_counter"][-1] > r["g_counter"][0], f"--attach: {len(r)} samples")
    try:
        t["g_counter"] = 1
        check(False, "--attach: writing is refused")
    except bmdebug.Error as e:
        check("--attach" in str(e), f"--attach: {e}")
    t.halt()
    check(t.state().halted and not counts(t), "--attach: halted")
    t.resume()
    check(counts(t), "--attach: running again")

with Server("--attach") as s:
    w = Window(s.port)
    said = w.messages(5)
    check("running" in w.ask("state") and "not in this program" not in said, f"--attach, window: {w.ask('state')}, {said!r}")
    w.close()

with Server() as s:
    w = Window(s.port)
    said = w.messages(6)
    check("not in this program" in said, f"window: {said!r}")
    w.close()

with Server() as s, bmdebug.connect(elf, server=f"localhost:{s.port}") as t:
    check(not counts(t), "it was left in a routine of the server")
    t.reset()
    time.sleep(0.5)
    check(counts(t) and t["g_counter"] < 30000, "a reset starts the program")
    t.reset(halt=True)
    pc = t.state()
    check(pc.halted and not counts(t), f"a reset that stops: {pc}")
    t.resume()
    time.sleep(0.3)
    check(counts(t) and t["g_counter"] < 30000, "and goes on from the start")
if len(sys.argv) > 5:  # another program, which is not in the flash
    with Server() as s, bmdebug.connect(sys.argv[5], server=f"localhost:{s.port}") as t:
        t.reset()
        try:
            t.program()
            check(False, "programming after a reset is refused")
        except bmdebug.Error as e:
            check("Restart the server" in str(e), f"programming after a reset: {e}")
        t.resume()
        time.sleep(0.5)
        check(not t.state().halted, "it is still connected")

print(failures, "failure(s)")
sys.exit(failures > 0)
