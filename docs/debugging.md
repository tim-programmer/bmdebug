# Connections, run control and GDB

## What the app can connect to

Choose under **Connect with** in the second toolbar. It takes effect at the next Start.

| Connection | Live plots | Checked on the FRDM-MCXN947 |
|---|---|---|
| CMSIS-DAP v2 probe | 17,800 samples/s | yes, onboard MCU-Link |
| J-Link | not measured | **not with a J-Link**, see below |
| GDB server: OpenOCD | 2,000 to 4,500/s | yes |
| GDB server: NXP LinkServer | 260/s | yes |
| GDB server: pyOCD 0.46.1 | 90/s | yes |
| GDB server: SEGGER's | - | no |

Rates are for one variable plus the cycle counter, at 8 MHz SWD for our own probe access and
4 MHz for OpenOCD. The others used their defaults.

### J-Link

Goes through the open source `libjaylink`, so none of SEGGER's software is needed. If the
library is missing at build time, the choice is left out. SEGGER's fast sampling mode (HSS)
is not used. It needs SEGGER's own closed library.

libjaylink only shifts raw SWD bits, so `probe/swd_bits.cpp` builds the transfers itself. That
part passes all checks on the board, with the MCU-Link shifting the bits. The thin layer on
top, `probe/jlink.cpp`, has only been run without a J-Link present. With one attached:

    build/link_test poc/firmware/build/poc.elf jlink

### External GDB servers

Start the server yourself and give its address, such as `localhost:3333`.

- Most servers halt the core when something connects. The app lets it continue at once, but
  that is a short interruption that a probe connection does not cause.
- If a server does not answer while the core runs, the app tries a second connection for
  reading memory, which pyOCD needs. If that fails too, only run control works, and the
  app says so.
- OpenOCD takes one GDB connection by default. To use GDB as well, either allow more with
  `-gdb-max-connections 2`, or connect GDB to the app with **Serve GDB**.
- OpenOCD returns zeros for unreadable addresses unless `gdb_report_data_abort enable` is set.

## Run control

**Halt/Continue** (F8), **Step instruction** (F10) and **Reset**. The status bar shows why
and where the core stopped, with function and line. Sampling pauses while the core is halted,
and the plot shows a gap.

Attaching to a probe does not halt, reset or resume the core. If an earlier debugger left
breakpoints in the chip, attaching removes them. Stop removes our own and lets the core run.

## Using GDB along with the plots

Tick **Serve GDB**, press Start, then:

    arm-none-eabi-gdb firmware.elf -ex 'target remote :3334'

It works over every kind of connection above, and accepts connections from this computer only.
Front ends that can use a remote target, such as Seer, should work but were not tried.

- Works: breakpoints, watchpoints, stepping, registers including the FPU's, reading and
  writing memory, `load` into RAM, Ctrl+C, `monitor reset`, `monitor halt`.
- All breakpoints use the chip's comparators: 8, plus 4 watchpoints, on the MCXN947.
- **Not supported: programming flash.** Do that with your usual tool first.
- Only one core, and no RTOS threads.
- A hard fault halts the core while GDB is connected directly to a probe.
- While GDB is connected, the window's Continue, Step and Reset are disabled, because GDB
  would not notice them. Halt works.
- Plots sample more slowly for half a second after each GDB request, so that GDB stays quick.
