"""python/bmdebug.py and bmdebug-cli against an imitation target: script_test.py SCRIPT_TARGET.
With real hardware: script_board_test.py."""
import math
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))
import bmdebug  # noqa: E402

ELF = ROOT / "tests/data/kernel.elf"
TARGET = sys.argv.pop(1)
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


if __name__ == "__main__":
    unittest.main()
