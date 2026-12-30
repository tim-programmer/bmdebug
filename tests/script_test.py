"""python/bmdebug.py and bmdebug-cli against an imitation target: script_test.py SCRIPT_TARGET SCRIPT_WINDOW.
With real hardware: script_board_test.py."""
import math
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))
import bmdebug  # noqa: E402

ELF = ROOT / "tests/data/kernel.elf"
TARGET = sys.argv.pop(1)
WINDOW = sys.argv.pop(1)
TICKS = 0x200005E0  # xTickCount


class Scripts(unittest.TestCase):
    def setUp(self):
        self.target = subprocess.Popen([TARGET, hex(TICKS)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.server = "localhost:" + self.target.stdout.readline().strip()

    def finish(self):
        """What the target says at the end."""
        return self.target.communicate(timeout=20)[0].split("\n")[:-1]

    def tearDown(self):
        if self.target.poll() is None:
            self.finish()

    def connect(self):
        return bmdebug.connect(ELF, server=self.server)

    def test_values(self):
        with self.connect() as t:
            self.assertFalse(t.matches)
            t.write(0x20000000, bytes(0x640))
            t["xSchedulerRunning"] = 1
            self.assertEqual(t["xSchedulerRunning"], 1)
            name = "tcb.pcTaskName"
            t.write(0x20000000 + 0x34, b"motor\0\0\0")
            whole = t["tcb"]
            self.assertIsInstance(whole, (dict, list))
            t["queue.uxMessagesWaiting"] = 7
            self.assertEqual(t["queue"]["uxMessagesWaiting"], 7)
            self.assertEqual(t["queue.uxMessagesWaiting"], 7)
            t["queue"] = {"uxMessagesWaiting": 8}
            self.assertEqual(t["queue.uxMessagesWaiting"], 8)
            for value in (-1, 2**32, 1.5, math.nan, "x"):
                with self.assertRaisesRegex(bmdebug.Error, "uxMessagesWaiting", msg=repr(value)):
                    t["queue.uxMessagesWaiting"] = value
            with self.assertRaisesRegex(bmdebug.Error, 'no variable "nothing"'):
                t["nothing"]
            with self.assertRaises(TypeError):
                t["queue.uxMessagesWaiting"] = object()
            self.assertEqual(t["queue.uxMessagesWaiting"], 8)
        self.assertEqual(self.finish(), ["running"])

    def test_no_time(self):  # the imitation can tell none of this, and has to say so
        with self.connect() as t:
            t.write(0x20000000, bytes(0x640))
            with self.assertRaisesRegex(bmdebug.Error, "does not tell where"):
                t.profile(0.1)
            for ask in (t.tasks, t.load):
                with self.assertRaisesRegex(bmdebug.Error, "scheduler has not been started"):
                    ask()
            self.assertGreater(len(t.record("xTickCount", 0.2)), 5)  # nothing is left behind
        self.assertEqual(self.finish(), ["running"])

    def test_memory(self):
        with bmdebug.connect(server=self.server) as t:  # without an ELF
            t.write(0x20000101, b"abcdefg")
            self.assertEqual(t.read(0x20000100, 9), b"\0abcdefg\0")
            self.assertEqual(t.read(0x20000100, 0), b"")
            with self.assertRaises(bmdebug.Error):
                t.read(0x30000000, 4)
            with self.assertRaises(bmdebug.Error):
                t.read(-1, 4)
            with self.assertRaisesRegex(bmdebug.Error, "ELF"):
                t["xTickCount"]
            self.assertEqual(len(t.read(0x20000000, 0x10000)), 0x10000)

    def test_program(self):
        with self.connect() as t:
            first = t.program()
            self.assertEqual((first["sectors"], first["written"]), (1, 1))
            self.assertTrue(t.matches)
            self.assertEqual(t.program()["written"], 0)
        self.assertEqual(self.finish(), ["running"])

    def test_rebuilt(self):
        with tempfile.TemporaryDirectory() as folder:
            elf = pathlib.Path(folder) / "app.elf"
            elf.write_bytes(ELF.read_bytes())
            with bmdebug.connect(elf, server=self.server) as t:
                with self.assertRaisesRegex(bmdebug.Error, "no variable"):
                    t["uxTickCount"]
                elf.write_bytes(ELF.read_bytes().replace(b"xTickCount\0", b"uTickCount\0"))
                with self.assertRaisesRegex(bmdebug.Error, "no variable"):
                    t["uTickCount"]
                t.program()
                self.assertGreaterEqual(t["uTickCount"], 0)
                elf.unlink()
                with self.assertRaisesRegex(bmdebug.Error, "app.elf"):
                    t.program()

    def test_waiting(self):
        with self.connect() as t:
            now = t["xTickCount"]
            self.assertTrue(t.wait_until(f"xTickCount > {now + 50}"))
            start = time.monotonic()
            with self.assertRaisesRegex(bmdebug.Timeout, "xSchedulerRunning is"):
                t.wait_until("xSchedulerRunning == 5", timeout=0.3)
            self.assertLess(time.monotonic() - start, 5)
            with self.assertRaises(bmdebug.Error):
                t.wait_until("xTickCount >", timeout=1)
            t.halt()
            self.assertTrue(t.state().halted)
            self.assertEqual(t["xTickCount"], t["xTickCount"])
            with self.assertRaises(bmdebug.Halted):
                t.wait_until("xSchedulerRunning == 5")
        self.assertEqual(self.finish(), ["running"])

    def test_recording(self):
        with self.connect() as t:
            r = t.record(["xTickCount", "xTickCount * 2 + 1"], seconds=0.3)
            self.assertGreater(len(r), 20)
            self.assertEqual(r.lost, 0)
            self.assertEqual(list(r), ["xTickCount", "xTickCount * 2 + 1"])
            ticks = r["xTickCount"]
            self.assertEqual(sorted(ticks), list(ticks))
            self.assertEqual([2 * x + 1 for x in ticks], list(r["xTickCount * 2 + 1"]))
            self.assertEqual((r.time[0], sorted(r.time)), (0, list(r.time)))
            with tempfile.TemporaryDirectory() as folder:
                path = os.path.join(folder, "ä.csv")
                r.save_csv(path)
                with open(path, encoding="utf-8") as f:
                    lines = f.read().split("\n")
            self.assertEqual(lines[0], "time_s,xTickCount,xTickCount * 2 + 1")
            self.assertEqual(lines[1], f"0.000000000,{int(ticks[0])},{int(ticks[0]) * 2 + 1}")
            self.assertEqual(len(lines), len(r) + 2)
            with self.assertRaisesRegex(bmdebug.Error, "nothing"):
                t.record("nothing", 0.1)
            with self.assertRaises(ValueError):  # the script's own error, not one of ours
                with t.recording("xTickCount"):
                    raise ValueError
            self.assertGreater(len(t.record("xTickCount", 0.1)), 5)

    def test_breakpoints(self):
        with self.connect() as t:
            self.assertEqual(t.breakpoint("use"), 0x10000)
            self.assertEqual(t.breakpoints, {0x10000})
            t.clear_breakpoint(0x10000)
            self.assertEqual(t.breakpoints, set())
            self.assertGreaterEqual(t.breakpoint("kernel.c:60"), 0x10000)
            for place in ("nowhere", "kernel.c:99999", "other.c:1"):
                with self.assertRaises(bmdebug.Error):
                    t.breakpoint(place)
            with self.assertRaises(ValueError):
                t.watchpoint("xTickCount", "sometimes")

    def test_no_connection(self):
        with self.assertRaises(bmdebug.ConnectionLost):
            bmdebug.connect(ELF, server="localhost:1")
        with self.assertRaises(bmdebug.Error):
            bmdebug.connect(ELF, server="localhost")
        with self.assertRaises(bmdebug.Error):
            bmdebug.connect(ROOT / "nothing.elf", server=self.server)
        t = self.connect()
        self.target.kill()
        self.target.communicate()
        with self.assertRaises(bmdebug.ConnectionLost):
            for _ in range(100):
                t["xTickCount"]
        t.close()
        t.close()
        with self.assertRaisesRegex(bmdebug.ConnectionLost, "closed"):
            t["xTickCount"]

    def test_killed(self):
        script = f"import sys; sys.path.insert(0, {str(ROOT / 'python')!r}); import bmdebug, time; " \
                 f"t = bmdebug.connect({str(ELF)!r}, server={self.server!r}); t.halt(); print(t.state(), flush=True); time.sleep(60)"
        p = subprocess.Popen([sys.executable, "-c", script], stdout=subprocess.PIPE)
        self.assertTrue(p.stdout.readline().startswith(b"halted"))
        p.kill()
        p.communicate()
        time.sleep(1)
        self.assertEqual(self.finish(), ["running"])



class InWindow(Scripts):
    """The same through a window that is open."""

    def setUp(self):
        super().setUp()
        self.folder = tempfile.TemporaryDirectory()
        name = f"bmdebug-test-{os.getpid()}"
        os.environ["BMDEBUG_SOCKET"] = rf"\\.\pipe\{name}" if os.name == "nt" else os.path.join(self.folder.name, name)
        self.start(ELF)

    def start(self, elf, server=None):
        self.window = subprocess.Popen([WINDOW, str(elf), server or self.server], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.assertEqual(self.window.stdout.readline().strip(), "ready")

    def tell(self, line):
        """Asks the program with the window, not through the socket."""
        self.window.stdin.write(line + "\n")
        self.window.stdin.flush()
        return self.window.stdout.readline().strip()

    def ends(self):
        for _ in range(100):
            if self.tell("script") == "no":
                return
            time.sleep(0.05)
        self.fail("the script has not ended")

    def leave(self):
        if self.window.poll() is None:
            self.window.communicate(timeout=20)
        self.assertEqual(self.window.returncode, 0)

    def finish(self):
        self.leave()
        return super().finish()

    def tearDown(self):
        self.leave()
        super().tearDown()
        self.folder.cleanup()
        os.environ.pop("BMDEBUG_SOCKET", None)

    def connect(self):
        return bmdebug.window()

    def test_memory(self):  # there is always an ELF
        with self.connect() as t:
            t.write(0x20000101, b"abcdefg")
            self.assertEqual(t.read(0x20000100, 9), b"\0abcdefg\0")
            with self.assertRaises(bmdebug.Error):
                t.read(0x30000000, 4)

    def test_rebuilt(self):
        elf = pathlib.Path(self.folder.name) / "app.elf"
        elf.write_bytes(ELF.read_bytes())
        with bmdebug.window(elf) as t:
            self.assertEqual(self.tell("elf"), "app.elf")
            elf.write_bytes(ELF.read_bytes().replace(b"xTickCount\0", b"uTickCount\0"))
            os.utime(elf, (time.time() + 10,) * 2)
            t.program()
            self.assertGreaterEqual(t["uTickCount"], 0)
            self.assertTrue(t.matches)
        with self.assertRaisesRegex(bmdebug.Error, "cannot open"):
            bmdebug.window(pathlib.Path(self.folder.name) / "gone.elf")

    def test_no_connection(self):
        self.leave()
        with self.assertRaisesRegex(bmdebug.ConnectionLost, "Allow scripts"):
            self.connect()
        self.start(ELF, "localhost:1")
        with self.assertRaises(bmdebug.ConnectionLost):
            self.connect()
        self.leave()
        self.start(ELF)
        t = self.connect()
        self.target.kill()
        self.target.communicate()
        with self.assertRaises(bmdebug.ConnectionLost):
            for _ in range(200):
                t["xTickCount"]
        t.close()
        t.close()
        with self.assertRaisesRegex(bmdebug.ConnectionLost, "closed"):
            t["xTickCount"]

    def test_killed(self):
        script = f"import sys; sys.path.insert(0, {str(ROOT / 'python')!r}); import bmdebug, time; " \
                 "t = bmdebug.window(); t.breakpoint('use'); t.halt(); print(t.state(), flush=True); time.sleep(60)"
        p = subprocess.Popen([sys.executable, "-c", script], stdout=subprocess.PIPE)
        self.assertTrue(p.stdout.readline().startswith(b"halted"))
        self.assertEqual(self.tell("script"), "yes")
        p.kill()
        p.communicate()
        self.ends()
        self.assertEqual(self.tell("state"), "running halted")  # to look at
        with self.connect() as t:  # and the next one can go on
            t.resume()
            t.wait_until("xTickCount > 0")
        self.assertEqual(self.tell("state"), "running running")

    def test_window(self):
        self.assertEqual(self.tell("plotted"), "")
        with self.connect() as t:
            self.assertEqual(self.tell("script"), "yes")
            t.plot("xTickCount", "xTickCount * 2")
            self.assertEqual(self.tell("plotted"), "xTickCount|xTickCount * 2")
            with self.assertRaisesRegex(bmdebug.Error, "nothing"):
                t.plot("nothing")
            with self.assertRaises(bmdebug.Error):
                t.plot("tcb")
            r = t.record(["uxCurrentNumberOfTasks", "xTickCount"], 0.3)  # one that is plotted, and one that is not
            self.assertGreater(len(r), 20)
            self.assertEqual(sorted(r["xTickCount"]), list(r["xTickCount"]))
            self.assertGreater(r["xTickCount"][-1], r["xTickCount"][0])
            self.assertEqual(self.tell("plotted"), "xTickCount|xTickCount * 2")
            self.assertGreater(int(self.tell("samples")), 20)
            t.unplot("xTickCount * 2")
            self.assertEqual(self.tell("plotted"), "xTickCount")
            with self.assertRaisesRegex(bmdebug.Error, "another script"):
                self.connect()
            t["xSchedulerRunning"] = 1
        self.ends()
        self.assertEqual(self.tell("state"), "running running")
        with self.connect() as t:
            self.assertEqual(self.tell("forbid"), "off")
            with self.assertRaises(bmdebug.ConnectionLost):
                for _ in range(1000):
                    t["xTickCount"]
        with self.assertRaisesRegex(bmdebug.ConnectionLost, "Allow scripts"):
            self.connect()

    def test_window_closes(self):
        """While a script waits for something."""
        with self.connect() as t:
            closing = threading.Timer(0.5, self.window.stdin.close)
            closing.start()
            start = time.monotonic()
            with self.assertRaises(bmdebug.ConnectionLost):
                t.wait_until("xSchedulerRunning == 5", timeout=20)
            self.assertLess(time.monotonic() - start, 10)
        self.window.wait(20)
        self.window.stdout.close()

    def test_one_window(self):
        second = subprocess.run([WINDOW, str(ELF), self.server], input="", capture_output=True, text=True, timeout=20)
        self.assertIn("another window", second.stdout)
        with self.connect() as t:  # and the first one still works
            self.assertGreaterEqual(t["xTickCount"], 0)

if __name__ == "__main__":
    unittest.main()
