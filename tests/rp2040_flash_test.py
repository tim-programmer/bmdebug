"""Programs the flash of an RP2040 or RP2350, and stops in there on both cores. Whatever the flash held before is lost.
Usage: rp2040_flash_test.py FLASH_ELF PACK [PROBE_SERIAL], with poc/rp2040/flash and Raspberry Pi's RP2xxx_DFP pack,
or "rp2350" as the PACK, for which bmdebug has its own routines."""
import pathlib
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python"))
import bmdebug

elf, pack = sys.argv[1:3]
chip = "RP2040"
if pack == "rp2350":
    chip, pack = "RP2350", None
serial = sys.argv[3] if len(sys.argv) > 3 else None


def program(t, **how):
    result = t.program(chip, pack=pack, **how)
    print(result)
    return result


def runs(t):  # core 0 can only do this if core 1 was reset with it, as it waits for that one
    time.sleep(0.2)
    laps, beats = t["g_laps"], t["g_beats"]
    time.sleep(0.5)
    laps, beats = t["g_laps"] - laps, t["g_beats"] - beats
    print("in 0.5 s:", laps, "laps and", beats, "beats")
    return 450 < laps < 550 and 900 < beats < 1100


# The same program with another text in it, so that there is something to write.
data = pathlib.Path(elf).read_bytes()
assert data.count(b"*** PANIC ***") == 1
other = pathlib.Path(tempfile.mkdtemp()) / "other.elf"
other.write_bytes(data.replace(b"*** PANIC ***", b"*** OTHER ***"))
with bmdebug.connect(other, serial=serial) as t:
    program(t)
    assert runs(t)
other.unlink()
other.parent.rmdir()
with bmdebug.connect(elf, serial=serial) as t:
    assert 0 < program(t)["written"] <= 2 and runs(t)
    assert program(t)["written"] == 0 and runs(t)
    program(t, stop_at_main=True)
    assert t.state().halted and "main" in str(t.state()), t.state()
    assert "square" in str(t.run_to("square"))
    t.resume()
    assert runs(t)
    t.reset()
    assert runs(t)
    t.reset(halt=True)
    assert t.state().halted and "fault" not in str(t.state()), t.state()
    t.resume()
    assert runs(t)
with bmdebug.connect(elf, serial=serial, core=1) as t:
    assert "beat" in str(t.run_to("beat"))
    t.resume()
    assert runs(t)
print("0 failure(s)")
