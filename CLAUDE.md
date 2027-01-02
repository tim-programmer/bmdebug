# Embedded signal debugger (working title)

A lightweight, native Linux GUI debugger for Cortex-M that works with any
CMSIS-DAP probe. Its focus is live variable plots, waveforms and FFT views of
target memory. It may grow into a full debugger later.

## Why it exists

- SEGGER Ozone feels tied to J-Link. It has had a GDB server mode for other
  probes since Sept 2025, but it does not feel Linux native and is not properly
  themeable.
- Qt Creator was tried for stepping and dropped: the kernel OOM-killed it at
  about 19.6 GB RAM. Do not suggest it again.
- MCUViewer (open source) already plots variables from RAM using ELF addresses.
  Study it before duplicating its work.

## Status

Feasibility stage. Milestone steps 1-2 and the MCU-Link baseline are done: see
`poc/README.md` for how to run it and the numbers.
A C++ probe library (`probe/`), a command-line sampler (`tools/`) and a first Qt 6
window with live plots and an FFT view (`app/`) also work: see `README.md`.
Run control, a source view (driven by a hidden GDB), a built-in GDB server, and connections through a J-Link (works with real ones on Windows; none
here) or an external GDB server work too, as do a breakpoints window, explained faults, a table of FreeRTOS, ThreadX, RTX5 or Zephyr tasks,
programming flash through CMSIS packs (and our own for the RP2350 and ESP32-C6), views of memory, instructions and registers, a terminal for RTT, SWO and serial ports, a profile of where the time goes, interrupts and events through SystemView (`docs/events.md`), snapshots to look at without the board, several ELFs at once (bootloaders), and Python scripts (`docs/scripting.md`): see
`docs/debugging.md` and `README.md`. What is planned next is in `docs/features.md`.
Block capture works through our own format and SEGGER RTT: see `docs/block-capture.md`. The Pico probe work (the
rest of step 3, and step 4) is on hold as of 2026-12-28. Items marked PROPOSED came out of planning and are not final: confirm before building on them.

## Hardware

- First target: FRDM-MCXN947 (dual Cortex-M33). Core 1 can be chosen too, one core at a time: see `docs/debugging.md`.
  The onboard MCU-Link probe speaks CMSIS-DAP.
- Also available: RP2350 boards, MIMXRT1060-EVKB. Teensy 4.1 has no exposed SWD.
- Probes: home-brewed Pico probe, ST-Link, various CMSIS-DAP probes.

## Host

EndeavourOS (Arch), KDE Plasma on Wayland, 31 GiB RAM. The root disk is 98% full
(about 40 GB free), so avoid large SDK downloads without asking.

## First milestone: proof of concept, no GUI

1. Small MCXN947 program with a global 32-bit counter incrementing at a known
   rate, plus a sine value.
2. Python script using pyOCD as a library to read those addresses while the core
   runs. Report sample rate, jitter and missed samples, and plot the values.
3. Baseline with the onboard MCU-Link, then repeat with the Pico probe.
4. Only then add on-probe sampling to the Pico firmware and measure again.

### Tool notes (pyOCD tested on this machine, the rest not)

- The PoC uses pyOCD 0.46.1 from PyPI in `poc/.venv`, target `mcxn947vdf`, with the
  cached MCXN947_DFP 26.09.00 pack. Attach, reset-and-halt and SRAM loading work;
  flashing with pyOCD is untested here (the app does its own). The core is on 12 MHz after a pyOCD reset-and-halt.
- pyOCD is also in the AUR as `python-pyocd`. The target comes from a CMSIS pack:
  `pyocd pack update`, `pyocd pack find mcxn947`, `pyocd pack install mcxn947`.
- If flashing or reset fails, suspect the pack. One user traced a flashing
  problem on this board to NXP MCXN947_DFP 25.09.00.
- Fallback GDB server: NXP LinkServer,
  `LinkServer gdbserver MCXN947:FRDM-MCXN947`.
- Generic OpenOCD settings have a reported reset failure on this board.
- For stepping meanwhile: Seer (GDB front end) or plain `arm-none-eabi-gdb`.

## On-probe sampling design (PROPOSED)

- Vendor commands in the CMSIS-DAP range 0x80-0x9F: Configure, Start, Stop, Read.
- Configure takes an address list, sizes and a sample period.
- The probe samples on a hardware timer, timestamps each sample and fills a ring
  buffer. The host drains it with Read, which also returns a dropped count.
- Any normal debug transfer stops sampling in v1, since both share SWD.
- The host sets up the debug port and selects the access port. The firmware only
  writes addresses and reads data, because ADIv5 and ADIv6 parts differ.
- Keep the probe usable as a normal CMSIS-DAP device.
- Keep pin changes in a board config so upstream debugprobe updates still merge.

## App design (PROPOSED)

- C++ with Qt 6 Widgets (confirmed 2026-12-28, in use). Follow the system style and palette; allow stylesheets.
- Probe and ELF code live in a separate library with no GUI dependency.
- Docked layouts and tabs first: floating windows are unreliable on Wayland.
- Ship a udev rule so nobody needs root.
- No project scanning. Read the ELF, and open source files only when viewed.
- Memory target: under 300 MB with a typical firmware ELF. Fixed-size plot buffers.
- Leave source-level stepping to GDB rather than writing a DWARF unwinder.

## Known limits

- Only globals and statics have fixed addresses, so locals cannot be live-plotted.
- Aligned 32-bit reads are safe; 64-bit values and structs can tear.
- Polling cannot follow multichannel 48 kHz audio. Have the target fill a buffer
  and read it in blocks, as RTT does.
