# Features to add

From a quick survey on 2026-12-28 of Ozone, Cortex-Debug, probe-rs, TRACE32, Keil µVision, IAR C-SPY,
STM32CubeIDE, MCUViewer, Seer and SystemView. It went by documentation and search results; none
of them was tried out. What the app can do already is in `README.md` and `docs/debugging.md`.

## Done

- **Peripheral registers** (was 1): see `docs/debugging.md`.

## Planned, in this order

| | Feature | What it should do | Notes |
|---|---|---|---|
| 2 | **Memory, disassembly, CPU registers** | Memory as bytes, words and text, also while running. Instructions around the program counter, with source lines. Core registers while halted. | GDB can give the last two. |
| 3 | **Text from the target** | A terminal for RTT text, with input | RTT is only read as numbers for plots so far. |
| 4 | **Profiling** | Which functions take the time, without changing the firmware | Samples the program counter (DWT_PCSR) while the core runs. |
| 5 | **Snapshots** | Save RAM, registers and tasks after a crash, and open them later without a board | |

## Later

- **Plots of expressions**, such as `a - b` or `raw * 0.1`.
- **Interrupts and events on the timeline**, next to the tasks. SystemView's format over RTT is a candidate, as
  FreeRTOS already has hooks for it.
- **SWO**: exact times, and output without polling. Needs a probe that supports it and the pin wired.
- **Scripting** for repeated measurements and tests.
- **Syntax highlighting** for Alloy and Jai, and a **Windows** version: not decided.

## Not planned

- **Instruction trace and code coverage:** need a trace probe.
- **Power measurement:** needs a probe that measures current.
- **Reverse debugging:** no known way on these chips without trace.
- **Both cores at once:** core 0 only for now, see `CLAUDE.md`.
