# Features to add

From a quick survey on 2026-12-28 of Ozone, Cortex-Debug, probe-rs, TRACE32, Keil µVision, IAR C-SPY,
STM32CubeIDE, MCUViewer, Seer and SystemView. It went by documentation and search results; none
of them was tried out. What the app can do already is in `README.md` and `docs/debugging.md`.

## Done

- **Peripheral registers** (was 1), **memory, disassembly and CPU registers** (was 2),
  **text from the target** through RTT (was 3), **profiling** (was 4) and **snapshots** (was 5): see
  `docs/debugging.md`.
- **Plots of expressions**, such as `a - b` or `raw * 0.1`: see `README.md`.

## Later, in no order yet

- **Interrupts and events on the timeline**, next to the tasks. SystemView's format over RTT is a candidate, as
  FreeRTOS already has hooks for it.
- **SWO**: exact times, and output without polling. Needs a probe that supports it and the pin wired.
- **More in snapshots**: chosen peripheral registers, the plot up to that moment, and a copy of the ELF, as it is
  often built again soon after.
- **Scripting** for repeated measurements and tests.
- **Syntax highlighting** for Alloy and Jai, and a **Windows** version: not decided.

## Not planned

- **Instruction trace and code coverage:** need a trace probe.
- **Power measurement:** needs a probe that measures current.
- **Reverse debugging:** no known way on these chips without trace.
- **Both cores at once:** core 0 only for now, see `CLAUDE.md`.
