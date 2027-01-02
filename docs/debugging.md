# Connections, run control and GDB

## What the app can connect to

Choose under **Connect with** in the second toolbar. It takes effect when you next press Connect.

| Connection | Live plots | Checked on the FRDM-MCXN947 |
|---|---|---|
| CMSIS-DAP v2 probe | 95,000 samples/s | yes, onboard MCU-Link |
| J-Link | 15,900 samples/s | on another board: a J-Link V10 and a Cortex-M4 |
| GDB server: OpenOCD | 2,000 to 4,500/s | yes |
| GDB server: NXP LinkServer | 260/s | yes |
| GDB server: pyOCD 0.46.1 | 90/s | yes |
| GDB server: SEGGER's 10.12 | 900/s | on that other board |

Rates are for one variable plus the cycle counter, at 8 MHz SWD for our own probe access and
4 MHz for OpenOCD. The others used their defaults.

With a probe, the address of a **single variable** is sent only once for many samples, which is why it is so much quicker: 2 variables next to each other come to
26,000/s with the MCU-Link, 2 apart to 17,000/s. Through a Pico with `debugprobe` it is 51,000/s for one. The cycle counter is then read at both ends of each
packet of samples, and the times in between are worked out from how long the probe takes for each part, which the app measures first. They were right to within
1 µs for 98% of samples. Packets are some 0.1 ms apart, so a single variable has a pause that long after every 125 samples, or 13 with the Pico.

SEGGER's server takes half a millisecond for each request, so 5 variables that are far apart come to 300 samples/s, where the same J-Link without
the server does 6,100. Variables within 128 bytes of each other are read together.

A stop reads all registers. Through a GDB server that is one request where the server has them right in the answer to `g`, which is checked
once for each connection. So a message instead of a stop takes about 25 ms through our own server, and 17 ms with the probe directly.

### NXP LinkServer

- With `--attach` the program goes on while the server starts. But then the server does not write to memory: plots, halting and stepping
  work, changing variables, an RTT terminal, events and programming do not.
- Without it, the server leaves the core in a routine of its own, in RAM, so the program stands still although the core runs. The window says so.
  Use **Reset**.
- Its own reset command only works after it has loaded a program. Until then we tell the chip to reset itself.
  After that it cannot program flash any more, so restart it before **Program**. The app refuses until then.
- The server ends when we disconnect, so start it again before you connect again.

`tests/linkserver_test.py` checks this on the board.

### J-Link

Our own code, `probe/jlink.cpp`, written from SEGGER's "Reference manual for J-Link USB Protocol" (RM08001, revision 7). It needs
none of SEGGER's software. Their fast sampling mode (HSS) is not used, as that needs their closed library.

**It works with real J-Links** on Windows, through WinUSB, also with two plugged in. On Linux too, with a V10. An imitation (`tests/fake_jlink.cpp`) that follows the manual takes its place
in the tests. `build/jlink_test` needs no hardware, and this one lets a CMSIS-DAP probe do what the imitation is told, on the board:

    build/link_test poc/firmware/build/poc.elf fake

With a real one attached, try the same with `jlink` instead of `fake`. It has to support SWD, so version 6 or later. The J-Link only
shifts raw SWD bits here, and `probe/swd_bits.cpp` builds the transfers.

On Linux, access to it comes with OpenOCD's udev rules, among others. On Windows, each J-Link needs the WinUSB driver: Zadig
installs it for one device at a time, and SEGGER's own programs may not find that one after that. One without it is in the list, greyed out.

With several, choose one by its serial number. If they have the same number or none, as some clones do, the list shows the USB port
instead, such as `usb:1-4.2`: port 2 of the hub on port 4 of bus 1. With "The only one" and several that work, connecting fails and says so.

### External GDB servers

Start the server yourself and give its address, such as `localhost:3333`.

- Most servers halt the core when something connects. The app lets it continue at once, but
  that is a short interruption that a probe connection does not cause.
- If a server does not answer while the core runs, the app tries a second connection for
  reading memory, which pyOCD needs. If that fails too, only run control works, and the
  app says so.
- SEGGER's server with `-nohalt` may take the core for halted while it runs. The app asks the core itself, and halts it if that
  is needed. If a server and the core do not agree, the log has the latest packets that went back and forth.
- OpenOCD takes one GDB connection by default. To use GDB as well, either allow more with
  `-gdb-max-connections 2`, or connect GDB to the app with **Serve GDB**.
- OpenOCD returns zeros for unreadable addresses unless `gdb_report_data_abort enable` is set.

**Programming flash** through a server uses its own flash support, with GDB's standard commands (`vFlashErase` and so on). The app
still compares first, has only changed sectors written, keeps the rest of those sectors, and reads everything back.

- SEGGER's server does not offer its flash that way, but programs whatever is written there. The app does that, which needs no chip to be
  chosen here, only the server's own `-device`. It compares by itself and writes only what differs, so the app sends it everything, and
  reads it back once at the end. If the flash does not have the program after a reset, the app's own routines are tried.
  The server takes everything at once and then says nothing while it programs, so the app waits for as long as that much could take: a
  minute, and four more for each megabyte. The log says how long it was. Cancelling has to wait for it too.
- If another server offers no flash, the app's own routines run through it, provided that a chip was chosen in the menu of **Program** before.
- NXP LinkServer erases the *whole* chip by default when something is loaded at address 0. The app switches that off first.
- Cancelling waits until the server has finished what it already has.
- If a bootloader starts first, it is left to start the program. With **Stop at main afterwards** the program has 10 seconds to get there, as a
  bootloader may have a lot to do. After that the program is left running, and the app says that it did not get there.

| Server | Programming the FRDM-MCXN947 |
|---|---|
| NXP LinkServer | works, but only once: on this chip it fails at every later write, with plain GDB too. Restart it for the next one |
| pyOCD 0.46.1 | fails in its own flash routine (`flash init failure`), also with `pyocd load`. The app says so |
| One without flash support | works with our routines. Tested with this app's own server |
| OpenOCD | not tried: it has no flash driver for this chip |
| SEGGER's | works, as a user reports: 800 KB took about 70 s, most of it in the server |

`server_flash_test` checks this on the board; how to run it is at the top of `tests/server_flash_test.cpp`.

## Source debugging

**Source** (F4) shows the source, call stack and local variables. It needs
`arm-none-eabi-gdb` or `gdb-multiarch`, which the app runs in the background. To use another
one, set `gdb` in `~/.config/bmdebug/bmdebug.conf` to its path. For a RISC-V program, see [below](#risc-v-cores).

| | |
|---|---|
| Set or remove a breakpoint | click left of the line number, or F9 |
| All breakpoints | Ctrl+B, see below |
| Condition, disable | right-click the breakpoint |
| Log a message instead of stopping | right-click left of the line number |
| Continue, halt | F8 |
| Step over, into, out | F10, F11, Shift+F11 |
| Step one instruction | Ctrl+F10 |
| See the instructions of a line | the + next to its number. Right-click for those of the whole function |
| See a value | hover over it, or while halted select an expression and hover |
| Go to a definition | Ctrl+click, F12, or right-click. Alt+Left goes back, Alt+Right forward |
| Plot a global | right-click it in the source |

- Showing the source does not touch the core. GDB connects when you press Halt or set a
  breakpoint, and at Connect if breakpoints are set. That halts the core briefly.
- Setting or changing a breakpoint while the core runs halts it for a moment too: up to 45 ms
  in the tests here. Do not do that while it drives something that cannot take a pause.
- A condition is checked by halting the core each time, about 60 times a second at most. On
  code that runs more often than that, it slows the program down a lot.
- Instructions are shown between the lines of the source, and work like lines: click left of one for a breakpoint there, and an arrow marks the
  next one. They come from the ELF, not the target, so they can also be seen without a probe or while the core runs. If the compiler used a line in
  several functions, by inlining, each has its own heading.
- Lines with dark numbers have code. Optimised code jumps around between lines, and shows some
  variables as `<optimized out>` or with values that do not change. Build with `-Og` to avoid it.
- Stepping out of an interrupt handler into a loop on a single line, such as `for (;;) { }`,
  does not end by itself. Press Halt.
- Values that changed since the last stop in the same function are bold.
- Breakpoints are remembered for each ELF. The source view cannot edit files.
- While it is connected, **Serve GDB** is off, as only one GDB can be in charge.
- To see the conversation with GDB, start the app with `BMDEBUG_LOG_GDB=1`.

### Values and definitions

- **While the core runs,** hovering shows globals and statics, read at that moment. A struct or
  array shows its first 12 parts. Local variables need a halted core. Nothing stops the core for this.
- **Definitions** come from the ELF's debug info, so they work without a connection. They cover
  functions, variables, parameters, types, members and enum constants, and a name means what it does in that
  line: a local variable goes before a global one. If several fit equally well, a menu asks.
- Macros are not in the debug info. Library functions built without it only lead to their declaration, and a message says so.
- Members are found by the type of what is before them. If that is not a plain variable, as in
  `next()->count`, any member of that name counts.

## Chips with several cores

Choose the core next to the SWD clock, and open the ELF of the program that runs on it. It takes effect when you next connect. Everything then
is about that core: halting, breakpoints, registers, plots and the profile. The others go on by themselves, and only one core can be
debugged at a time. The choice is kept in a project, and scripts have `connect(elf, core=1)`.

- **Core 0** is the first one that the probe finds, and is the one that starts after a reset. The log says on which access port each is.
- **Another core has to be started** by the program of the first one. As long as it is held in reset, the status bar says so. **Halt** then
  waits, and stops it at its first instruction once it is started. That is also what **Reset and halt** does, which resets the whole chip.
  Breakpoints are kept meanwhile.
- **Nothing can be read through a core that is held in reset**, on the MCX N not even shared memory: the plot shows a gap.
- If the core does not answer at all, the app says that it is not running. Start again once it is.
- The app warns if the target does not hold the ELF you loaded. It compares the start of the code, 64 words spread over the rest, and the
  linker's build ID if the ELF has one there. So it notices another build, but not always one where only a few bytes changed. **Program** compares all.
- **Programming** goes through core 0, since a reset stops the others. If a program carries that of the other core along, its ELF is the
  one to program.
- With a **GDB server**, each core has a port of its own there, so enter that instead.

Checked on both cores of the FRDM-MCXN947, with `poc/cores`. On an RP2040, which has a debug port
for each core on the same wires, checked with `poc/rp2040` through a Pico running `debugprobe`, not through a J-Link. Its breakpoints only
work below 0x20000000, so not in a program that runs from RAM. Raspberry Pi's pack, `RP2xxx_DFP`, has what it takes
to program its flash. A reset of its core 0 alone would leave core 1 running, and a program of the Pico SDK would then wait for core 1
forever, so the app resets both.

An RP2350 was checked in the same way, on its Arm cores, with a program in RAM (`make -C poc/rp2040 CHIP=rp2350`) and in flash. There is no
CMSIS pack for it yet, so the app has its own routines for its flash, which call the chip's boot ROM: choose the chip *RP2350*. They are in
`app/packs/rp2350`. They write from the start of the flash, so not into the second slot of a chip with a partition table, and do not sign or encrypt.

- **Every reset is one of the whole chip**, through the port meant for rescue. A reset of core 0 alone leaves core 1, DMA, USB and the watchdog
  running, and then a program can stop as it starts, or the chip's bus gets stuck. If the app finds the bus stuck as it connects,
  it resets the chip in the same way, and the log says so.
- A program that a debugger starts in RAM, without the boot ROM, has to set up coprocessor 7 before it can start core 1: see `start()` in
  `poc/rp2040/main.c`.
- Its RISC-V cores work as well, see the next section.

Not tried either: other chips, such as the nRF5340 or STM32H7.

## RISC-V cores

This is for the RP2350, and for the [ESP32-C6](#esp32-c6). On an RP2350, the app sees by itself which cores the chip runs as it connects. Plots, values, memory, halting, steps,
breakpoints, registers, the call stack and scripts work as with an Arm core. The chip reads its memory for the debugger while the cores run, which does not
slow them down. Through a Pico with `debugprobe` and SWD at 16 MHz, while the window reads other values too:

| Plotted | Samples/s |
|---|---|
| 1 variable | 77,000 |
| 4 words next to each other | 13,600 |
| 4 words apart | 4,400 |

**GDB**: it needs one that knows RISC-V, such as `riscv-none-elf-gdb`, `riscv32-unknown-elf-gdb` or `gdb-multiarch`. The app also looks where xPack and the Pico
extension of VS Code put theirs. To use another one, set `gdbRiscv` in the same file.

What is different:

- **Times of samples** come from the chip's TIMER0, as the core's cycle counter cannot be read while it runs. They are right to some 0.04 ms. That timer has to
  run at 1 MHz, which the Pico SDK sees to. Otherwise, and while a stream is read too, the computer's clock is used, which is right to about 0.1 ms.
- There are 4 breakpoints, and **no watchpoints**. Setting a breakpoint while the core runs halts it for some milliseconds.
- There is **no profile, no SWO and no interrupt row**, as the cores have nothing to tell that with.
- **Programming**: choose the chip *RP2350*, as for its Arm cores. The ELF says which cores it is for. If the chip runs the others, the app resets it to run
  those and connects again, and the plot goes on. It is slower than through the Arm cores, as the boot ROM emulates Arm code for it and the flash is read back more slowly.
- **The chip can change its cores by itself**, such as when a reset starts a program for the other ones. The app then connects again too. GDB has to start anew for that.
- **Faults** are explained as on Arm cores, see [Faults](#faults), and the core halts where it went wrong, with the registers as they were. Continue has the
  program's handler run. That takes one of the 4 breakpoints while it is free, at the address of the handler, which the app looks up by halting the core for a
  moment: as GDB connects, and 0.3 s after a reset. If the program uses the same address for interrupts, or calls of the system (`ecall`) come by there, as with
  some RTOS, the app gives up on that and says so in the log. Programs of the Pico SDK and ESP-IDF have a table, which keeps interrupts apart. Without GDB,
  faults are not noticed.
- **Call stacks of waiting tasks** work with [ESP-IDF](#esp32-c6), and with FreeRTOS's own RISC-V port and the RP2350's, which save registers alike. Tested on the
  RP2350 with FreeRTOS's own, V11.1 and V11.3 (`make -C poc/rtos riscv`, then `riscv_rtos_test`). V10.2 to V10.4 are tested with made-up stacks. Not for chips
  whose port saves registers of their own, and not for tasks that use the FPU with V11.3.

Checked with `poc/riscv` in RAM, by `riscv_test` and `riscv_window_test`, and with a program of the Pico SDK on both cores in flash (`poc/rp2040/flash`), by
`change_test` and `rp2040_flash_test.py`. Not checked: an RTOS, and a J-Link.

### ESP32-C6

Connect the chip's own USB port, and choose **Espressif USB JTAG** under *Connect with* (`probe="esp-jtag"` in scripts). It needs no other probe. What is said above
about RISC-V cores holds here too. Measured at 16 MHz, while other values are read as well: 82,000 samples/s of 1 variable, 15,000 of 4 words next to each
other, and 7,900 of 4 words apart. The clock can be chosen as for SWD; more than 16 MHz gains nothing, as the USB is the limit.

- It does have **watchpoints**. The chip has 4 places for these and breakpoints together.
- **Programming**: open the ELF in the build folder of ESP-IDF, and press Program. The flash of this chip does not get the ELF itself, but the files that the build
  makes: the bootloader, the table of partitions and the program. The app takes them, and their places, from `flasher_args.json` next to the ELF. It refuses if the
  program was not made from this ELF. There is no chip to choose. The routines are our own, in `app/packs/esp32c6`, and call the chip's boot ROM. Measured: 184 KB in
  6.7 s, and 1.2 s if nothing changed. Flash up to 16 MB can be reached.
- **Refused**: chips that encrypt their flash or only start signed programs (secure boot). Use ESP-IDF's tools for those.
- **GDB's `load`** through Serve GDB does not program this chip, as GDB would write what the ELF describes.
- **Programs of ESP-IDF** notice the debugger, and ask it for things by halting ("semihosting"). The app answers, and lets them go on. If one crashes, it halts where
  that was. Without **Any fault**, or if Continue has its handler run, its own reason, if it gives one, is in the log. Watchpoints that a program wants for itself, such as to guard stacks, it does not get.
- **Peripheral registers** need no file and no choice of the chip: the app has Espressif's description in it. `MCPWM0` and `IEEE802154` are only read on request,
  as they never answer while their clock is off. If that happens with any register, it says *cannot be read*, and the rest goes on.
- **The low-power core** is core 1, next to the clock. Open its own ELF, which ESP-IDF builds in `esp-idf/main/NAME/NAME.elf` of the build folder. Plots, halting,
  stepping, registers and breakpoints work, of which it has 2. One of those catches faults, unless **Any fault** is off. To plot variables of both programs at
  once, open the ELF of the main one and add the other to it; the core that you choose is the one that halts.
  - It can be off until the main program starts it, or sleep and wake up every so often. Its variables can be read all the time. **Halt** then has it halt at
    its first instruction, when it starts or wakes up next.
  - It starts from its beginning whenever it wakes up, and loses its breakpoints. The app gives them back each time, for which it halts the core for a moment. That
    only works if it sleeps for more than some milliseconds. Without breakpoints it is not disturbed.
  - ESP-IDF turns that new start off if it notices a debugger (`CONFIG_ULP_NORESET_UNDER_DEBUG`), and a program that sleeps then runs only once. The app turns it
    on again while connected to this core. When connected to the main one, turn that option off in the program instead.
  - Every reset of the chip also ends its program, which the main program then loads again.
- **Stop at main** stops at `app_main`. The tasks of ESP-IDF's FreeRTOS are shown, and where waiting ones are, as on Arm cores.
- While the core is halted, the app has the chip's **watchdogs** wait, so that it does not start over. They go on with the program.
- **Times of samples** come from the chip's system timer, and are right to about 0.1 ms. While a stream is read too, the computer's clock is used, which is
  right to about 1 ms. To read the timer, bmdebug has it show its current value, as programs do too. About 1 sample in 200 of several variables has up to 0.2 ms between the first and the last: the USB of the
  chip pauses at times.
- Where there is no memory, the chip gives 0 instead of an error.
- A variable smaller than a word is written by writing all of its word. If the program changes the rest of that in the same microseconds, that change is lost.
- The low-power core cannot be debugged yet, and a program that sleeps takes the USB along.

Checked with `poc/riscv` in RAM (`make -C poc/riscv CHIP=esp32c6`), by `riscv_test` and `riscv_window_test` with `esp`, and with `poc/espidf` in flash, built with
ESP-IDF 6.1, by `esp_flash_test` and `esp_window_test`. The low-power core by `esp_lp_test`, with `lp.defaults`. The latter also works with that program in RAM, built with `ram.defaults`. Not checked: programs with Wi-Fi or Bluetooth, updates over the air, and the other chips with the same USB, such as the ESP32-C3, H2 and P4. The Xtensa ones, such as the ESP32-S3, have it too, but cannot work.

## Several programs in one target

For a bootloader or two and the application they start (`README.md` says how to open them):

- **Which one is it in?** While halted, that follows from the program counter. While running, the app
  reads the core's vector table address (VTOR) a few times a second, without halting. Most programs
  set that when they start. For one that does not, see plots below. The status bar shows the result.
- **Variables:** the list above them chooses whose are shown, and changes by itself when the core halts in
  another program. Programs tend to share their RAM, so values of one that is not running mean
  little, and a warning says so.
- **Plots** are blank for a variable while a program runs that does not have it, and so are exported CSV files. For
  this, VTOR is read with every sample, which slows sampling as much as plotting one more variable.
  If VTOR does not fit where the core is seen to be, the program counter is used instead. That
  takes a second or two to notice a change, and nothing is left blank then.
- **Breakpoints** work in all of them at any time. One on a function that several have, such as `main`,
  is set in each, and takes that many of the chip's comparators.
- **Linked for the same place,** as with two update slots: open both ELFs, and the app compares them with the
  target to see which one is there. They have to be linked for the address they run at.
- The first ELF is the one that plots, streams and tasks come from.
- **Resets** that the program or a watchdog causes are noticed and do not end the connection. The plot has a gap
  of about 0.2 s then. Breakpoints are set again if the chip lost them.
- **Reset and halt** stops in the program at the lowest flash address, which is taken to be the first bootloader.
- To see the crash itself rather than where it ends up, connect the source debugger, for example by setting any
  breakpoint. Then the core halts at the fault, before the handler can reset the chip.
- **Reset > Halt when the target resets itself** also catches a watchdog or a reset by the program. The core stops
  at the first instruction afterwards, so RAM still holds what it did, but registers and call stack are
  gone. This may take one of the chip's breakpoints. It does not work through another GDB server.
- Tested on the MCXN947 only, with one bootloader. Its boot ROM keeps the debugger out for 6 ms after a reset.

## Source paths

If the program was built somewhere else, such as under WSL, on Windows, in a container or on a
build server, the ELF has paths that do not exist here. There are three ways to fix that:

- **Paths…** in the source view first looks around the ELF by itself. If it finds missing files there, press **Use this**. An ELF opened
  as `\\wsl.localhost\Ubuntu\home\me\fw\app.elf` is such a case.

- **Find the file…** appears when a source file cannot be opened. Show it where that one file is
  now, and it works out which folder has moved, for all other files in it too.
- **Paths…** also has the whole list. Double-click a missing folder, and choose where it is now, or only the project's main
  folder. A line that finds nothing says why. It shows how
  many files each one finds, and which folders of the ELF are still missing.

| Folder in the ELF | Folder on this computer |
|---|---|
| `/home/me/fw` | `/mnt/work/fw` |
| `C:\Users\me\fw` | `~/fw` |
| `/rustc/HASH/library` | `~/.rustup/toolchains/NAME/lib/rustlib/src/rust/library` |
| `.` (relative paths, from `-ffile-prefix-map`) | `~/fw` |

- If several fit, the longest folder that leads to a file that exists wins.
- Each applies to this program or to all of them. Containers often use the same folder, such as
  `/src`, for everything, so one for this program goes first.
- Windows paths work with `\` and `/`, and with other capitals than the files here.
- It changes nothing in the ELF, and takes effect at once. Breakpoints move along.
- Your own GDB, through **Serve GDB**, needs its own `set substitute-path`.

## Peripheral registers

*Machine > Peripherals* in the toolbar opens a tree of the chip's peripherals, registers and fields. The descriptions
are in the same CMSIS pack that flash programming uses, so the first time it asks which chip this is.

Without a pack, or for a chip that has none, press **Open an SVD file…** there or in the *Target* menu, and choose the chip maker's
CMSIS-SVD file. It is remembered for each program, and goes before the pack. *Target > Registers from the CMSIS pack again* undoes that.
Programming the flash still needs the pack.

bmdebug looks for the access port with the core by itself, also behind the newer ADIv6 debug ports. The latter was only tested in simulation.

- **Values** are live, but only for what is open and in view. A register that just changed is bold.
  Registers of 8 and 16 bits are read and written at that size.
- **Changing:** double-click a value. Fields with named values offer a list. The rest of the register is
  kept, except for flags that are cleared, set or toggled by writing to them: those are left alone. That goes by
  the description, which does not always mark such flags. For CTIMER on the MCXN947, for instance, it does not.
- **Not read by itself:** registers that reading may change, such as the data register of a UART. Few
  descriptions say so, so it also goes by the name. Right-click for *Read it once* or *Keep reading it*.
- **Cannot be read** usually means that the peripheral has no clock.

**A stuck bus.** Some peripherals never answer without a clock, and then nothing else on the chip can be reached
either. On the MCXN947 that is the RTC, so it is read only on request. About 145 other peripherals were tried,
one register each, and none did this; those that protect or program the chip were left out. If another one does this, the status bar names it, and it is left alone from then on. If
it could have been one of several, they all are. Only the reset pin helps: *Reset > Reset through the pin*. This
starts what is in flash, so a program that was only in RAM has to be loaded again. For a J-Link this is untested.

## Memory, instructions and CPU registers

All three are in the *Machine* menu in the toolbar.

**Memory** (Alt+2) also works while the core runs, and only reads what is in view. Give it an address, a variable or
something like `buffer + 16`, or choose *Show in memory* for a variable. There are up to four such windows, *Memory* to *Memory 4*.

- What is in view is read **once**: when it comes into view, after you changed something, and with the button to read it now. The time of that is at the bottom.
- Tick **Update** to read it over and over, from once a second to as fast as possible. Each window has its own rate. Below it is how often that
  really happens, as a fast rate is more than many probes can do. The less is in view, the faster it goes. From 100 per second on, the plotted samples get slower and are less evenly spaced.
- The window is drawn about 30 times a second. With a faster rate, a value is also bold if it changed in between and changed back.
- Bytes, 16 or 32 bits, or floats, with text next to them. What just changed is bold.
- Type at the cursor to change a value, and press Enter. Escape leaves it alone. Numbers are hexadecimal.
- Dashes mean that there is no memory, or that it cannot be read.
- Registers, at 0x40000000 and up, are not read here, since that can change them or hang the chip. External
  memory from 0x60000000 to 0x9FFFFFFF is, and that is untested.
- Flash cannot be changed here.

**Disassembly** (Alt+3) follows the core whenever it halts, or the caller or task chosen in the call stack. Give it
a function or an address to look elsewhere, also without a target. Double-click an instruction for a
breakpoint. *Instruction* (Ctrl+F10) steps one at a time.

**CPU registers** (Alt+1) shows those of the halted core, or of the chosen caller or task. xPSR, CONTROL and the like are
explained. Double-click to change one, but only those of the core itself. C expressions such as `$sp + 8` work too.

The last two come from GDB, so opening them starts it, and it takes charge of the core when that halts.

## Terminal

*Terminal* (Alt+4) shows what the firmware prints through SEGGER RTT, and sends it what you type. It finds the
buffers through the ELF, so the control block has to be a variable of SEGGER's name, `_SEGGER_RTT`.

- **Taking the text** removes it from the firmware's buffer. That only happens while the terminal is open. If the firmware
  is set to wait when its buffer is full, it can stand still while nothing reads it.
- **How fast:** it looks about five times a second, and more often while there is something. The 1 KB that SEGGER's
  code reserves is enough for some 5 KB/s. With little output, it cost 2% of the sampling speed.
- **Input** goes to the first buffer for that. What does not fit waits until the firmware has read some.
- Colours and other control codes are left out, and SEGGER's virtual terminals are shown as one.
- A buffer that is being plotted as a stream is not read here. Two buffers at once work.

**Serial ports** are in the same list, for firmware that prints to a UART or to a port of its own on USB. Most debug probes on a board have one too, wired to a UART
of the chip. This needs no ELF and no connection to the chip.

- **The ESP32-C6** has one next to its JTAG, on the same cable, where ESP-IDF's `printf()` and `ESP_LOGI()` go unless it is configured otherwise. With
  *Espressif USB JTAG* chosen and a program without RTT, the terminal opens it by itself. It shows what the chip prints as it starts, too.
- **Speed:** choose one or type any other, with 8 data bits, no parity and 1 stop bit. Ports that only exist on USB mostly ignore it, and the ESP32-C6's has none to choose.
- **Only open while the terminal is**, and then no other program can use the port. To free it, for instance for `idf.py flash`, choose *Nothing* or close the terminal. What was printed
  meanwhile is gone.
- **Opening a port** tells the board so, through the lines DTR and RTS. Some boards reset then, such as many Arduinos. That is why none but the ESP32-C6's is opened without asking.
- **Unplugged**, it is opened again when it comes back, also under another name.
- **Permission** on Linux: the udev rule (see `README.md`) covers the ports of the ESP32-C6, J-Links and CMSIS-DAP probes. For others, add yourself to the group that the terminal names.
- **Projects** keep the port and its speed. Snapshots do not keep the text.

## SWO

Cortex-M3, M4, M7, M33 and the like can send by themselves, through one pin, what is going on. **SWO…** in the Target menu switches it on:

- **Text** that the firmware writes to the ITM, for instance with `ITM_SendChar()`, comes in the Terminal as the channel **SWO**. Other stimulus
  ports that send something get a channel each.
- **The profile** then uses samples that the chip sends, so none have to be read in between those for the plots. Their interval changes all the time,
  as samples at an even pace would always catch a timer's interrupt at the same few places.
- **Each write to a variable**: right-click it and choose **Plot each write (SWO)**, for up to four at once. The chip then sends every value it gets,
  however short it lasted, with its time. That is a line of its own in the plot, next to the one of reading the variable now and then.
- **Events** shows when each interrupt began and ended, to the cycle, without anything in the firmware. What is not in an interrupt is one row, since
  the chip knows nothing of tasks. If the program has SystemView, that is used instead.

It needs the pin wired to a probe that can receive it as a UART: a CMSIS-DAP probe such as the MCU-Link, or a J-Link. debugprobe on a Pico cannot, and
GDB servers are not supported so far. Nor are the Cortex-M0, M0+ and M23, which have no SWO, and the second core of a chip.

- On the MCXN947, with interrupts 10,000 times a second and 7,400 samples a second, nothing was lost at 4 and 8 Mbaud, and plots
  still had 16,000 samples a second, of 17,900 without. 12 Mbaud was too fast for the MCU-Link.
- Writes: none of 80,000 was missed in two seconds, from four variables written 10,000 times a second each, at 4 Mbaud. The times
  between two writes to the same one were right to 0.3 µs.
- Each takes one of the chip's watchpoints, which *Stop when it changes* needs too. It works for variables of 1, 2 or 4 bytes that are not
  bit-fields. If only a part of one is written, that is left out, and the log says so. The plot holds the last 262,144 writes of each. Needs a probe
  connection of our own, and a Cortex-M33 or the like, or an M3, M4 or M7 (not tested).
- If there is more to say than the pin can carry, the chip drops some, and Events says so. Shortly before that, times get late: at 2 Mbaud, the same
  interrupts seemed to take 24% of the time instead of 15% with the profile open too. Alone they were right.
- **J-Links are not tested with real data yet.** One on a board took all the commands, but its board does not connect the pin to it. If you have
  one that is wired, please say whether it works. Those on development boards can be slow: that one receives 1 Mbaud at most, which the app then uses.
- On the nRF54L series the pin is P2.07. It was seen to move, with nothing to receive it. The nRF54LM20-DK does not connect it to its J-Link.
- When text was sent is known to about a millisecond. From one interrupt to the next, times are exact.
- Each chip has its own way of connecting the pin and the trace clock. The app knows that of the MCX N, the nRF54L series and the nRF52840 (not tested), and only changes
  those registers while SWO is on. For others, either the firmware does it, or **By these registers** takes what to write, one to a line, and the trace
  clock. The log tells what was set up.

## Profile

*Profile* (Alt+5) shows which functions take the time, without any change to the firmware. While it is open, each
sample also reads where the core is (DWT_PCSR). Open a function to see the lines in it, and double-click to go to the source.

- **Since the start** counts everything until you press **Start over**.
- **What the plot shows** only counts the part that is in view. Freeze the plot and zoom in on something odd to see
  what ran just then.
- It shows time in the function itself, not in what it calls. Code that the compiler inlined counts for the function it was written in.
- While the core sleeps, the time goes to the function with the `wfi` instruction. That is how the MCXN947 does it; others were not tried.
- It does not tell if a function ran in an interrupt. That would take a second read, and many interrupts are over before
  it. The *Tasks* window shows the time of each interrupt.
- Functions that are not in the debug info, such as the C library's, get their name from the symbol table, and
  addresses instead of lines.
- **It takes many samples.** Something with 1% of the time gets about 170 of 17,000 samples a second. Short and
  rare things can be missed entirely.
- It slows down sampling: with one variable plotted, from 97,000 to 17,000 samples a second. Closed, it costs nothing.
- Time while the core is halted does not count.

## Bandwidth

*Bandwidth* (Alt+8, or in the *View* menu) lists what is being read from the target and how much that is. Untick
something to stop reading it, and the rest gets more. Its panel can stay open, and shows its last values in grey.

- **Plotted variables, Task timeline and Profile** are read with every sample, so these make the most difference. Each
  costs 4 bytes per variable and sample, or nothing if another one reads the same word. With two variables plotted and
  Profile open, switching Profile off took sampling from 10,600 to 15,200 samples a second.
- The others are read a few times a second, or as the firmware produces the data, and only while their panel is open.
- **SWO** fetches what the chip sends, once it is on in the Target menu. It makes short breaks between the samples, also when there is little
  to fetch: with it, 29,600 samples a second became 28,200. Switched off here, it stays as it was set up, for when you tick it again.
- **Status and times** is mostly the clock that each sample reads, for its exact time.
- The numbers are the data itself. Addresses, which the probe has to send as well, are not counted, and neither is what the
  source debugger or a GDB asks for.
- An item that is off shows what it last took. All of them are on again the next time the app starts.
- Switching **Events** off also makes the firmware stop recording. With **Stream** off, the firmware may run out of room and
  drop data.

## Breakpoints

**Breakpoints** (Ctrl+B) works with or without the source view.

- **Stop at** takes a function, `main.c:42` or an address such as `*0x20001000`.
- **Stop when changed / read / read or written** takes a global variable, or a part of one such
  as `g_motor.phase`. Right-clicking a variable in the tree offers "Stop when it changes". The
  status bar then shows the old and new value. The core stops just after the access. Writing the
  same value again does not count as a change.
- **Log at** writes a message to the log (Alt+7) each time the program gets there, and lets it go on. Anything in
  braces is replaced by its value: `speed is {g_motor.speed}`. Local variables, whole structures and expressions work too, and a
  condition limits when. Write `{{` for a brace. In the source, right-click left of a line number. A diamond marks such a line.
  The core halts briefly every time, so it slows down code that runs often. Values need GDB 13 or newer.
- Double-click a condition or a message to change it, and anything else in the row to go to the source.
  Delete takes breakpoints off, and the box in front switches them off.
- The grey rows are for what the app stops at by itself, and their boxes switch that on and off: any fault, a reset that was not done from here, and
  `main` after programming. The Target menu has the same choices, and a project keeps them. Without GDB, faults are only reported.
- The line below shows how many of the chip's comparators are in use. If there are not enough,
  the ones that do not fit are switched off and the program goes on. A variable of 8 bytes is too
  large for one.

## Call stacks of waiting tasks

While the core is halted, double-click a task of FreeRTOS, ThreadX, RTX5 or Zephyr in the Tasks panel. The call stack is
then that of the task, and the source shows the line in your own code where it waits, rather than
the inside of the kernel. The other frames, local variables and hovering work as usual.
**Back to the core** returns, and so does anything that moves the core: steps and Continue are
always about the running code, not about the task that is shown.

- It reads the registers from where the kernel saved them on the task's stack. The order depends on
  the port. It knows those for GCC and clang on all Cortex-M, without the MPU wrappers. On hardware
  only the one for the Cortex-M33 without TrustZone was tested, with and without the FPU in use. The
  others are tested with made-up stacks. The same goes for ThreadX and RTX5, which have orders of their own when the FPU is in use, and for Zephyr, which keeps most of them in the thread.
- What a task was doing in secure code is not shown.
- To use it from your own GDB: `monitor registers at ADDRESS`, where the address is that of the task's
  `pxTopOfStack` (ThreadX: `tx_thread_stack_ptr`),
  or for RTX5 `ADDRESS rtx FRAME` with those of the thread's `sp` and `stack_frame`, then `maintenance flush register-cache`. `monitor registers live` and the
  same flush go back.

## Faults

While GDB is connected directly to a probe, the core halts as a fault happens, before the
handler runs. This includes MemManage, BusFault, UsageFault and SecureFault handlers of the
program's own. The status bar explains the fault, and the call stack selects the code that
caused it. **Any fault** in the breakpoints window switches that off. Continue runs the handler, also one that repairs things and returns.

A window then says what is known:

- the fault registers, and the meaning of each bit that is set in them,
- the registers that the core saved, so those of the code that failed rather than of the handler, with the function that PC and LR are in,
- the call stack, the task if there is an RTOS, and for some faults what usually causes them.

**Copy all** takes it along as text. It comes once for each fault, and **Explain the fault…** in the Debug menu brings it back. Its box at the bottom
keeps it from coming by itself. A Cortex-M0, M0+ or M23 has no registers that say why, so there it only shows the rest.

Without GDB nothing halts, and the status bar shows a warning while the core is in the handler
or has locked up. So does the window, if that lasts, and it can halt the core to read more. What was saved can then only be found if the handler has not
used the stack, or the fault was in a task with a stack of its own; otherwise it says so. Tested on the MCXN947 with undefined instructions, division by zero, unaligned
access, missing memory, memory protection, bad jumps, a switched-off FPU, stack overflow, faults
in interrupts and on the process stack, and lockup. TrustZone faults are recognised but not tested.

- After a stack overflow the chip does not save where it was, so the code cannot be shown.
- Division by zero is only a fault if the program sets `DIV_0_TRP`. Otherwise the result is 0.
- A `bkpt` instruction halts the core, and Continue goes on behind it.

## Snapshots

**Snapshot > Save…** in the second toolbar keeps what a halted target holds in a file. **Open…**, or
`build/bmdebug crash.core`, shows it later without the target: variables, memory, tasks and their call stacks,
CPU registers, the explanation of a fault, what is left in the RTT buffers, and the plot and events up to the halt. Nothing can run or be
changed then. **Close** ends that.

- It holds the CPU's registers, the core's own fault and interrupt registers, the program as it is in the
  target, and all the RAM that is connected to what the program or its stacks use. For the 384 KB of the
  MCXN947 that takes a second.
- **It can contain secrets**: everything in RAM, such as keys and passwords, and the ELF with its full path, names and
  debug info. Only you can read the file at first. Think of that before you pass it on.
- **It holds a compressed copy of the ELF**, and those of bootloaders. While yours is still the same, the app uses that.
  If it was built again, changed or moved, the app uses the copy, which it unpacks into `~/.cache`, and the title says so.
  **Connect** and **Program** go back to your own ELF.
- An ELF that was built again *before* you save the snapshot cannot be copied, and the app says so. It also has no
  copy of the source files, but marks those that are newer than the program.
- **Peripheral registers** are left out unless you tick their peripheral in *Machine > Peripherals*, since reading some
  changes something or hangs the chip. The choice is kept per chip and works with the panel closed. Even then,
  registers that reading may change are skipped, unless *Keep reading it* is on for them. They are read last: if one hangs the chip, the
  snapshot has everything before it and the app says which it was. The core is halted, but timers may go on
  until they are read. Do not tick peripherals that hold keys if you pass the file on.
- **The last 10 seconds before the halt** are in it: what was plotted, the stream, each write to a variable if that was on, the tasks' timeline, and the events and the
  profile if their panels were open. The table and messages of the events, and the whole profile, cover all the time since the start or **Start over**.
  Opening it shows what was plotted then; your own choice of variables comes back with **Connect**. Only variables that were
  plotted have a past: tick them before the crash. Terminal text that was already read is not kept.
- The file is an ELF core file. GDB can open it: `arm-none-eabi-gdb app.elf crash.core`, or with a GDB for RISC-V. The app also opens those that
  GDB wrote with `generate-core-file`. They hold less, so variables or tasks may be missing.
- Tested on the MCXN947 with a fault, 18 FreeRTOS tasks and RTT text: RAM, registers, call stacks and the task table
  were the same as live. The plot and events, about 1.5 MB for two variables, a stream and 13,000 events a second, were the same too. Also with a crashed application that is back in its bootloader. Not tested with external RAM.
  Also tested on the RP2350's RISC-V cores and the ESP32-C6, with crashes, and there with the tasks of ESP-IDF. They have no registers for faults and interrupts at fixed addresses, so those of interrupt
  controllers are only in it if you tick them as peripherals.

## Run control

**Halt/Continue** (F8), **Instruction** (Ctrl+F10) and **Reset**. The status bar shows why
and where the core stopped, with function and line. Sampling pauses while the core is halted,
and the plot shows a gap.

**Reset and halt** stops at the program's first instruction. Some chips run a boot ROM first that
keeps the debugger out for a moment, so a breakpoint is set there until the core has stopped.

Attaching to a probe does not halt, reset or resume the core. If an earlier debugger left
breakpoints in the chip, attaching removes them. Stop removes our own.

**Disconnecting while the core is halted**, by Stop, closing the window, or opening another ELF, project or snapshot, asks what
to do with it:

- **Let it run:** the program goes on from where it is, without a reset. Mind what the hardware does then.
- **Leave it halted:** it stays there without the debugger, and connecting again finds it at the same place. A reset or a
  watchdog that goes on counting ends that.

*Target > On disconnecting while halted* sets one of them for good, or goes back to asking. Another GDB server may let the core run
by itself. If bmdebug is killed or the probe unplugged, nothing is cleaned up: the core most likely stays halted, with
breakpoints in the chip.

## Using GDB along with the plots

Tick **Serve GDB**, press Connect, then:

    arm-none-eabi-gdb firmware.elf -ex 'target remote :3334'

It works over every kind of connection above, and accepts connections from this computer only.
Front ends that can use a remote target, such as Seer, should work but were not tried.

- Works: breakpoints, watchpoints, stepping, registers including the FPU's, reading and
  writing memory, `load` into RAM, Ctrl+C, `monitor reset`, `monitor halt`.
- All breakpoints use the chip's comparators: 8, plus 4 watchpoints, on the MCXN947.
- **Flash:** `load` programs it, once a chip was chosen for the program in the menu of **Program**. It compares first and writes only sectors
  that changed, keeps what else is in them, and checks it all. The core is then halted at its first instruction. The window's log says
  what was done, or why it failed. `flash-erase` does not work. Choose the chip before GDB connects.
- **Tasks of FreeRTOS, ThreadX, RTX5 and Zephyr are threads,** with their names, states and what they wait for: `info threads`, `thread apply all bt`,
  `break file.c:42 thread 5`. They come from the program that is open in the window. Registers of a waiting task cannot be changed, and
  only the running one can `step`. In another one, use `finish`, or a breakpoint for that thread.
  `finish` out of a function that the compiler has inlined is done in steps too, so there it stops at once, in the running task.
- Only one core.
- **A line that loops for long** does not take long to `step` or `next` out of: after some instructions the core runs until it leaves the
  line, with temporary breakpoints wherever that can be. Interrupts and other tasks run meanwhile, so `while (!flag);` ends too. This goes for
  **Step over** in the window as well. If the loop is in a function that the compiler has inlined, GDB still takes each instruction
  by itself when you step over the call. Step into it, or use a breakpoint after it.
- After `monitor reset`, GDB still shows old registers until `maintenance flush register-cache` or the next step.
- Any fault halts the core while GDB is connected directly to a probe.
- While GDB is connected, the window's Continue, Step and Reset are disabled, because GDB
  would not notice them. Halt works.
- Plots sample more slowly for half a second after each GDB request, so that GDB stays quick.
