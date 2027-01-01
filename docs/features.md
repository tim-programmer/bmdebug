# Features to add

From a quick survey on 2026-12-28 of Ozone, Cortex-Debug, probe-rs, TRACE32, Keil µVision, IAR C-SPY,
STM32CubeIDE, MCUViewer, Seer and SystemView. It went by documentation and search results; none
of them was tried out. What the app can do already is in `README.md` and `docs/debugging.md`.

## Done

- **Peripheral registers** (was 1), **memory, disassembly and CPU registers** (was 2),
  **text from the target** through RTT (was 3), **profiling** (was 4) and **snapshots** (was 5): see
  `docs/debugging.md`.
- **Plots of expressions**, such as `a - b` or `raw * 0.1`: see `README.md`.
- **Interrupts and events on the timeline**, through SEGGER SystemView: see `docs/events.md`.
- **libdwarf instead of elfutils**, for the Windows build. On 87 test programs, in C, C++, Rust, Alloy and Jai, both gave the same, but for
  functions in programs with link-time optimisation: those have names now that elfutils did not find.
- **Programming flash through a GDB server**: see `docs/debugging.md`.
- **A log to read and copy, projects, SVD files, and a menu bar**, asked for after the first real use: see `README.md`.
- **Scripting** in Python, for tests and repeated measurements: see `docs/scripting.md`. They can also control the window that is open.
- **Markers, statistics and a trigger** in the plot, a row for **each interrupt** in the task table, and **four memory windows** with rates of
  their own: see `README.md` and `docs/debugging.md`.
- **Plots of 64-bit integers and `double`**, and a **choice of how many samples to keep**: see `README.md`.
- **Tasks as threads, and flash, for your own GDB**: through **Serve GDB**, see `docs/debugging.md`.
- **ThreadX**, **Zephyr**, and **RTX5** for CMSIS-RTOS2 (which also works on FreeRTOS), in the task table next to FreeRTOS: see `README.md`.
- **Profile, task load, tasks and SystemView events in scripts**: see `docs/scripting.md`.
- **The profile in snapshots**: see `docs/debugging.md`.
- **Following pointers** in the variable tree and the watch list: see `README.md`.
- **Streams in expressions**, and an **XY plot** of one variable against another: see `README.md`.
- **Breakpoints that log** a message with values instead of stopping: see `docs/debugging.md`.
- **A choice of core** on chips with several, one at a time: see `docs/debugging.md`.
- **Our own J-Link support instead of libjaylink**, which is GPL. It works with real J-Links on Windows, but the tests here only have an imitation: see `docs/debugging.md`.
- **Instructions between the lines** of the source, a **window that explains faults**, and **what it stops at by itself** among the breakpoints: see `docs/debugging.md`.
- **SWO** with CMSIS-DAP probes: text, profile, interrupts and each write to up to four variables, which the chip sends by itself, also in scripts. See `docs/debugging.md`
  and `docs/scripting.md`.
- **Installing with CMake**, and a package for Arch Linux: see `README.md`.
- **Colours for Alloy and Jai** in the source view, defined in `app/syntax`.

## Next

All asked for on 2026-12-29, in this order:

1. **A Windows build**: it builds, on Linux with MinGW GCC too, and a script makes a zip file of it (see `README.md`). Under Wine, the unit
   tests pass, the window opens snapshots, and it works with the board through OpenOCD.
   - J-Links work on a real Windows computer, over USB and through SEGGER's GDB server. Still to try there: CMSIS-DAP probes.
   - `.github/workflows/build.yml` builds and tests on GitHub at each push, on Linux and Windows, and makes the zip file.

## Later, in no order yet

- **RISC-V**, in this order:
  1. Live plots of the RISC-V cores of the RP2350. Measured on 2027-01-02 with a prototype: the chip reads its memory for the debugger while
     the cores run, without slowing the program by a measurable amount (under 0.03%) and without a wrong value. With a Pico as the probe
     and SWD at 16 MHz, in samples/s:

     | Variables | RISC-V | Arm, same chip |
     |---|---|---|
     | 1 | 102,000 | 42,600 |
     | 3 next to each other | 19,100 | 24,800 |
     | 3 apart | 8,300 | 14,100 |
     | 6 apart | 4,200 | 6,500 |

     One variable is that quick because its address is only sent once. Arm would gain from that, too.
  2. Halting, stepping, breakpoints, registers, explained faults and call stacks, with a GDB for RISC-V.
  3. Other 32-bit chips. Most need JTAG, which the app does not have yet, and a way to program their flash.
- **More of SWO**: through SEGGER's GDB server, and a J-Link that is wired for it to try it with.

## Not planned

- **Instruction trace and code coverage:** need a trace probe.
- **Power measurement:** needs a probe that measures current.
- **Reverse debugging:** no known way on these chips without trace.
- **x86_64**: Linux programs need no probe, and GDB has front ends for them. Addresses are 32 bits wide in all of the code here.
- **Both cores at once** in one window. One at a time works.
