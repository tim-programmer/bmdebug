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

## Next

All asked for on 2026-12-29, in this order:

1. **libdwarf instead of elfutils**, as a shared library on Linux and Windows. It is LGPL 2.1, and packaged for
   Windows. Changes `variables.cpp`, `definitions.cpp`, `source_lines.cpp` and `stages.cpp`; plain ELF reading becomes our own.
   Compare the results of both on all test programs before elfutils goes.
2. **Our own J-Link support instead of libjaylink**, which is GPL. From SEGGER's manual of the USB protocol (RM08001), on libusb.
   There is no J-Link to try it with, so only a simulated one.
3. **A Windows build**, cross-compiled with MinGW GCC.
   - Wine can show the window, but the probe's USB access gets tried on a real Windows computer, which is there.
   - Needs Qt 6, libusb, zlib and libdwarf for Windows. KSyntaxHighlighting is optional.
   - To port: sockets in `probe/gdb_server.cpp` and `probe/gdb_remote.cpp`; how ELF files are opened; `<elf.h>`; how GDB is interrupted
     and found; where packs are kept; that only the user can read a snapshot.
   - Steps: the probe library and `sampler`, then the window, then a zip file with everything in it, and a preset.

## Later, in no order yet

- **SWO**: exact times, and output without polling. Needs a probe that supports it and the pin wired.
- **More in snapshots**: the profile.
- **Scripting** for repeated measurements and tests.
- **Syntax highlighting** for Alloy and Jai: not decided.

## Not planned

- **Instruction trace and code coverage:** need a trace probe.
- **Power measurement:** needs a probe that measures current.
- **Reverse debugging:** no known way on these chips without trace.
- **Both cores at once:** core 0 only for now, see `CLAUDE.md`.
