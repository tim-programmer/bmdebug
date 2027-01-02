# Embedded signal debugger (working title)

- `app/`: the Qt 6 window with live plots.
- `probe/`: C++ library: CMSIS-DAP v2, J-Link and GDB server connections, memory access and
  run control, a GDB server of its own, typed variables from an ELF, and a background
  sampler. No GUI dependency.
- `target/bmd_stream.h`: header for firmware that streams data.
- `tools/sampler.cpp`: command-line sampler that measures the library's speed.
- `python/bmdebug.py`: for Python scripts that measure and test firmware, through `bmdebug-cli` or in the open window. See `docs/scripting.md`.
- `poc/`: the original Python proof of concept and the target firmware.

## Build and run

Needs CMake, a C++20 compiler, Qt 6, libusb, zlib and libdwarf (0.12 or later). Colours in the
source view also need KDE's KSyntaxHighlighting, and are left out if it is missing, which CMake then says. Those for Alloy
and Jai are our own, in `app/syntax`.
The description of the ESP32-C6's registers is [Espressif's](https://github.com/espressif/svd), also under the Apache License 2.0, with our few additions listed at its top.

    cmake --preset release && cmake --build --preset release
    build/release/bmdebug

That builds only the window and what scripts need. To install them, with an icon, a menu entry and access to the probes without root:

    sudo cmake --install build/release    # into /usr/local, or add --prefix
    sudo udevadm control --reload && sudo udevadm trigger

On Arch Linux, `packaging/aur` has a `PKGBUILD` for the latest state from GitHub, for `makepkg -si`. The preset `default` also builds the tests and the other programs, into `build`, and is
what the rest of this page uses:

    cmake --preset default && cmake --build --preset default
    poc/.venv/bin/python poc/host/livepoll.py --seconds 1   # loads and starts the program
    build/bmdebug poc/firmware/build/poc.elf

The presets `debug` and `asan` (with sanitizers) build into `build/debug` and `build/asan`. Presets need Ninja and
CMake 3.21; older ones can still use `cmake -S . -B build`, with `-DBUILD_TESTING=OFF` to leave out the tests.

### Windows

Needs Windows 10 version 1903 or later. In the UCRT64 terminal of [MSYS2](https://www.msys2.org):

    pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,python,qt6-base,libusb,zlib,libdwarf,syntax-highlighting}
    cmake --preset default && cmake --build --preset default
    python tools/windows_zip.py build "$MINGW_PREFIX" bmdebug-windows.zip   # with all DLLs, for other computers

Source debugging needs `arm-none-eabi-gdb.exe` from Arm's GNU Toolchain, on the path or where its installer puts it.
A J-Link needs the WinUSB driver there, which [Zadig](https://zadig.akeo.ie) can install.

To build it on Linux instead, install MinGW GCC, unpack those packages and what they depend on into `../bmdebug-windows-libs/ucrt64`,
and use the preset `windows`. Wine runs the result, without USB.

### Use

Open a firmware ELF (Ctrl+O), a project or a snapshot. You can also drop one local file on the window
(`.elf`, `.axf`, `.out`, `.bmdebug` or `.core`). Opening an ELF leaves the target alone.

Tick variables and press **Connect** (F5). To find a variable or a struct member, press Ctrl+K, type part of its name
and press Enter to plot the first match. Down moves into the list, Space toggles the selected variable and Esc clears the filter.
Right-click a lane to stop plotting it. The ELF, ticked variables and SWD clock are remembered.

- **Freeze plot** (F6) holds the display while sampling continues. Press F6 again to resume. F8 halts or continues the core.
- Scroll to zoom in time, drag to look back and hover for exact values. With the plot focused, use + and − to zoom,
  Left and Right to pan, Home for the earliest samples and End to follow the latest.
- If the signals won't all fit, use the scrollbar, Shift+wheel or Up and Down to see the other lanes.
  Hover over a lane heading or the marker times for the full measurements.

The plot holds up to 8 variables and the last million samples, about a minute at 17,000 per second or 11 s at 95,000.
If you show more time than that, fewer samples are kept, but at least 17,000 per second.

### Projects

**File > New project** (Ctrl+Shift+N) asks for the ELF and any bootloaders, the probe, the clock and the chip or SVD file, and starts
a project with them. It keeps the source paths, and if you want the breakpoints and watches, that are remembered for that ELF.

**File > Save project** (Ctrl+S) keeps how everything is set up in a `.bmdebug` file: the ELF and any bootloaders, the connection and
the probe, what is plotted and watched, breakpoints, the chip or SVD file, source paths, and the layout of the window.
**File > Open project** (Ctrl+Shift+O), or `bmdebug my.bmdebug`, goes back to that.

- It is readable JSON. Files near the project are given relative to it, so a folder can be moved, shared or kept in Git.
- The changes you make are not written to the project until you save it. Without that, bmdebug still remembers them for the next start.
- If the ELF is not there, it asks for it. Variables that the program does not have any more are named, and left out.
- The project has the serial number of your probe in it, if you chose one. On another computer, choose the probe there.
- It does not hold recorded samples. For those there are CSV files and snapshots.

### Log

If something does not work, open the **Log** (Alt+7, or the button at the bottom right). It shows each attempt to connect and why it
failed, resets, halts, and everything the status bar said, with times. **Copy all** also takes the versions of bmdebug and
your system along, which is what a bug report needs. File names and the probe's serial number are in it, so look through it before you
pass it on.

### Measuring

Right-click a signal for its trigger and measurement controls. The toolbar and *View > Plot* also have the shared controls.

- **Measure with two markers** (Ctrl+M) freezes the plot and shows two lines to drag. Below the plot are the time between them and
  what frequency that would be, and above each variable its value at both and the difference.
  A marker that you drag snaps to the nearest event within 8 pixels: the start or end of an interrupt, a task switch, a mark or message, a reset, the
  trigger, or a recorded write. Hold Shift to put it anywhere.
- **Statistics** (Ctrl+I) shows the lowest, highest, mean and RMS value of what is in view, or between the markers.
- **Trigger on it…** freezes the plot when that variable crosses a level, with that moment in the middle. It does so once, and again when you
  unfreeze the plot (F6), or each time. Moving the plot by hand holds it. It only sees what is sampled, so it can miss something short.
  The core is not halted: for that there are breakpoints.
- **Samples kept in the plot** sets how many per second: all, or from 10,000 down to 1. There is room for a million of each variable, so with
  1,000 per second the plot goes back 17 minutes, and with 100 almost 3 hours. As many are read as before, and everything but the plot
  gets them all. Whatever is shorter than the time between two that are kept may not be seen, by the trigger and the spectrum either.
- **Reset the plot's data** forgets all samples so far, while sampling goes on.

### Expressions

Below the variables, type something like `(g_a - g_b) * 0.1` or `(g_flags & 4) != 0` and press Enter or click **Plot**.
It works like any other line in the plot: spectrum and CSV export. Your expressions are listed there too, with a box to tick each
on and off. Double-click one to change it, and press Delete to remove it. They are remembered for each program. Right-click a
variable for **Use in an expression**. It can take any variables that can be plotted themselves, ticked or not.

- There are `+ - * / % & | ^ << >>`, comparisons (1 or 0), and `abs sqrt sin cos exp log log2 log10 floor min max atan2 pow`, with
  the order of C. `pow(g_a, 2)` is a square: `^` is exclusive or, and `log` is the natural logarithm. So `a & 4 == 4` means `a & (4 == 4)`, as in C.
- It calculates with real numbers, unlike C: `1 / 2` is 0.5, and an unsigned `1 - 2` is -1.
- Where there is no result, such as after a division by zero, the line has a gap.
- **The variables are read one after the other**, some 20 µs apart. If they change together and fast, some samples mix old
  and new: with two that change 10,000 times a second, 4 in 10 did. Bits of the same word always belong together.
- It costs no speed itself, but each variable that is not sampled already does.
- **Streams** work as well, by channel: `audio_in:0 - audio_in:1`. The stream has to be running, and one expression cannot have both streams and
  variables, as those are sampled at different times. To see only the result, right-click a channel's line and stop plotting it. Typing
  its name here brings it back.

### Programming

**Program** (Ctrl+P) writes the open ELF to the target and starts it. If the program is made for
flash, the first time asks which chip is on the board. The way to write its flash comes from the
chip maker's CMSIS pack: either one that pyOCD installed (`pyocd pack install mcxn947`) or a
`.pack` file you open. The app downloads nothing. For the RP2350 and the ESP32-C6, which have no pack, the app brings its own.

- Only sectors that differ are erased and written, and the rest of those sectors is kept. Then
  everything is read back and compared. On the MCXN947, 267 KB took 5.6 s, and 1.4 s when it was
  there already.
- **Stop at main afterwards** is in the button's menu, as is changing the chip.
- If the ELF was built again since it was opened, it is read again first.
- With several programs open, only the first is written, unless **Write the other programs too** is
  ticked in the menu.
- Press the button again to cancel. The program in flash is then incomplete, and the core stays halted.
- NXP's MCX N chips keep debuggers out while there is no valid program in flash, as after a cancelled
  programming. If an ordinary connection fails for a second, the app asks such a chip for a debug session, the way the
  CMSIS pack does. That resets the chip, and the status bar says so. It does not get around a chip that was locked on purpose.
- A program made for RAM is loaded there. It needs no chip or pack, and is gone after a reset.
- Through a GDB server it works too, and needs no pack: the server writes the flash, as with GDB's `load`. It has to be started
  for the right chip. See `docs/debugging.md`. No other GDB may be connected through Serve GDB.
- Protection settings, option bytes and the like are not touched.
- Tested on the FRDM-MCXN947 with its onboard probe, in internal flash, and on a Pico and a Pico 2 through a Pico running `debugprobe`.
  On the Pico 2, 800 KB took 27 s, and 9 s when it was there already.

Otherwise, the window and the sampler do not reset, halt or load anything unless you ask. (Most
GDB servers halt the core for a moment when something connects.) They write only to switch on the core's cycle counter, which gives the sample times, and to
move the read position of an RTT buffer if you choose one. After a board
reset, run `livepoll.py` again (setup is in `poc/README.md`). `build/sampler --help`
lists the options.

On some chips that counter stands still while the core sleeps, for instance in the idle task of an RTOS. The status bar says so. The times of
samples then come from the computer's clock: right over longer times, but not exact from one sample to the next.

Structs, unions, bit-fields and arrays open up in the tree, and the filter also finds
members (`gains.kp`). Members are read one after another while the core runs, so values in one
sample can be a few microseconds apart. The filter does not look inside arrays of more
than 32 elements until you open them.

**Pointers** open up too, in the tree and the watch list: `queue->uxMessagesWaiting`, and so on from one item of a linked list to the next. If the
pointer changes, what is shown moves along with it. It is only followed into RAM (0x20000000 to 0x3FFFFFFF, so a heap as well) and what the program
itself occupies, as reading a peripheral can have side effects. Numbers behind a pointer can be changed, but not plotted.

### Values

While connected, the tree shows the values of the rows in view, about four times a second.
The core does not stop for this, and it costs next to no sampling speed.

- **Change a value:** double-click it (or F2). Numbers can be decimal, `0x…` or `0b…`, and
  enums and booleans offer their names. Constants cannot be changed. While the core runs, the
  firmware may overwrite the new value at once.
- **Bit-fields** are read, changed and written back. If the firmware changes a neighbouring
  bit in between, that change is lost, so halt the core first if that matters.
- **Watch list:** right-click a variable, or a name in the source, and choose Watch. The list
  is kept for each ELF. Delete takes an entry off.
- **Hexadecimal** in the same menu applies to everything inside a struct or array too.
- 64-bit integers and `double` can be plotted too, but take two or three reads. The plot puts the right halves of an integer together, as
  long as it does not jump by more than 2³² in between, and a `double` is right to about a millionth. Above 2⁵³ integers are rounded. In the
  tree and the watch list, the halves of a value that is just changing may not belong together.
- Strings show their first 64 characters. A pointer is only followed into memory that the
  program itself occupies, because reading a peripheral can have side effects.
- Rust enums show the active case, such as `Some(7)`, and a dash in the others. Zig works too,
  though its tagged unions show as payload and tag. Without debug info for globals there are only names and sizes.

### Debugging

The second toolbar chooses the connection (CMSIS-DAP probe, J-Link, or somebody else's GDB
server) and has Halt/Continue (F8), stepping and Reset. With several probes plugged in, the list next to it
chooses one. It also shows J-Links that cannot be used, and why. **Source** (F4) opens the source view
in the middle, as a tab next to the plot or side by side with it, with call stack and local variables on the right, and **Breakpoints** (Ctrl+B) a list of places to stop at,
which can also be "when this variable changes". Hover over a variable in the source for its
value, and Ctrl+click a name to go to its definition. Both need an ARM GDB. If the program was built
somewhere else, such as under WSL, **Paths…** says where its source files are now. **Serve GDB** lets
your own GDB debug through the app's connection while the plots go on:
`target remote :3334`. Details,
limits and what was tested: `docs/debugging.md`.

**Functions** and **Files**, next to the variables on the left, list what the program was built from. Click one to
open it in the source view, or type in the filter and press Enter for the first match. Esc clears the filter. Neither needs a probe or GDB.
Functions without debug info, such as those of the C library, are grey and have no source to go to.

Use Ctrl+F to search the current source file. Enter or F3 goes to the next match, Shift+Enter or Shift+F3 to the previous
one. Esc in the search field returns to the file. Alt+Left and Alt+Right go back and forward after a jump.

Press the **+** next to a line number to see the instructions of that line below it.

If the firmware ends up in a fault handler, a window explains why, such as "division by zero", with the fault registers, those
that the core saved, and the call stack. It also comes while you are only plotting.

### Memory and registers

The *Machine* menu, also under *View > Machine*, has memory (also while running), disassembly and the CPU registers. Its *Peripherals* shows the chip's peripheral registers and fields by name, live and editable. See
`docs/debugging.md` for what is read, and what is not.

### Profile

*Profile* shows which functions and lines take the time, for the whole recording or only the part in the plot.

### Bandwidth

*View > Bandwidth* (Alt+8) shows how many bytes a second the plots, the profile, the open panels and so on take, and
can switch each of them off to leave more for the rest.

### Terminal

*Terminal* shows text that the firmware prints through SEGGER RTT or to a serial port, and sends it what you type. With an ESP32-C6, it opens the chip's
own port by itself.

### SWO

With a probe that can receive it, text, the profile and interrupts can also come from the chip by itself: see **SWO** in `docs/debugging.md`.

### Snapshots

*Snapshot* saves what the halted target holds, for instance after a crash. Open the file later to look at variables,
tasks and call stacks without the board. It holds all of the RAM, which can include keys and passwords. See
`docs/debugging.md`.

### Tasks

If the program contains FreeRTOS, ThreadX, RTX5 or Zephyr, a **Tasks** panel appears: every task with its state,
priority, what it waits for and for how much longer, and its stack. It updates about twice a
second while the core runs, and cost about 1% of the sampling speed with 17 tasks.

For exact times, and interrupts too, the firmware can record events itself: see `docs/events.md`.

**CPU load and timeline** also samples which task is running, along with the plotted variables.
The plot then shows when each task ran, on the same time axis, and the table each one's share
of the core over the last second. With the plot frozen, it is the share of the visible part.
**Task timeline** in the *Bandwidth* window is the same switch.

Interrupts count for the task that they interrupt, so an idle task may show time that it did not have. Tick
**Interrupts** to see them, without changes to the firmware: all together, and each with a row and a line of its own,
named after its handler. That includes the system tick (SysTick) and the switching between tasks (PendSV). It costs as
much speed as one more plotted variable.

With FreeRTOS on several cores, the timeline has a task for each core at any time, and 100% load is all of them together. Interrupts are
only seen on the core that you are connected to.

**Where a task waits:** halt the core, then double-click the task. The source view shows the line,
with the task's call stack and local variables. See `docs/debugging.md`.

- **"This makes no sense"** above the table means that the kernel's variables hold something impossible, such as two billion tasks. Usually
  the target runs another program than the ELF, or another build of it.
- The kernel's data changes while it is read, so a task that is just being created or deleted
  can show up a moment late, and **Ticks left** can be some tens of ticks too high.
- **Stack now** is from when the task last stopped running. **Stack peak** is the most it ever used.
- The timeline costs as much as one more plotted variable: with two of them, sampling went from
  13,900 to 9,700 samples/s. Switch it off in the panel, or close the panel, for the full speed.
- The firmware needs no changes for the load. In a test it was within 0.1 percentage points of
  FreeRTOS's own run-time counters. It is sampled, so the timeline can miss a task that runs for
  less than the time between two samples.

For FreeRTOS:

- `tasks.c` has to be compiled with `-g`. For names of queues and semaphores, `queue.c` too.
- **Stack peak** needs `configCHECK_FOR_STACK_OVERFLOW 2` (or anything else that makes FreeRTOS fill
  new stacks), and the size of a stack that is not a static array needs
  `configRECORD_STACK_HIGH_ADDRESS 1`. The panel says so if they are missing.
- With `configUSE_TRACE_FACILITY 1` there is also a column with each task's number, which tells apart
  tasks of the same name, and binary semaphores, counting semaphores, recursive mutexes and queue sets are
  called what they are. A queue without a name shows the number that `vQueueSetQueueNumber` gave it.
- With `configGENERATE_RUN_TIME_STATS 1` the CPU load is also shown with the timeline off, from FreeRTOS's own
  counters. That does not slow the plots, and misses no task however short it runs.
- A queue, semaphore, mutex or event group is called by the global variable that holds its
  handle. If there is none, by the name that `vQueueAddToRegistry()` gave it, or else it is shown as an address.
- Ticks of 16 or 32 bits both work.
- Tested with V11.3.3 on one core, and with a version for both cores of an RP2350.

For ThreadX (Azure RTOS):

- The kernel has to be compiled with `-g`. Its objects are called by the names they were created with.
- It has no idle thread: with nothing to do, it waits inside its PendSV handler. The table has a row **(idle)** for that, without a stack.
- Low numbers are urgent, so the table and the timeline have those at the top.
- **Stack peak** is missing if the kernel was built with `TX_DISABLE_STACK_FILLING`.
- The CPU load is only there with the timeline on. The kernel's optional execution profile is not used.
- Tested on the Cortex-M33 with ThreadX 6.5.2, one core and no modules.

For CMSIS-RTOS2:

- This is only an interface, with a kernel below it: Arm's own RTX5 (Keil RTX), or FreeRTOS through Arm's CMSIS-FreeRTOS. Both work. With ThreadX below
  it was not tried.
- With FreeRTOS the panel shows that kernel, so what is said about it above holds here too. Objects are called by the variables of types such as
  `osMutexId_t`, or by the names in their attributes if `configQUEUE_REGISTRY_SIZE` is above 0. Event flags and memory pools have only the first. Thread flags are
  a "notification". The priorities are those of FreeRTOS, which are one lower than CMSIS's with the current interface (47 for `osPriorityRealtime`).
- RTX5 has to be compiled with `-g`, not linked as a finished library without debug information. Threads and objects are called by the
  names in their attributes, or shown as an address if there are none.
- **Stack peak** needs `OS_STACK_WATERMARK 1`.
- A thread that has ended and waits for `osThreadJoin()` is not in any of the kernel's lists, so it can be missing.
- **Ticks left** can be missing for a moment: the kernel counts them along a list, which changes while it is read.
- Tested on the Cortex-M33 with RTX5 5.9.1, without TrustZone contexts, and with FreeRTOS V11.3.3.

For Zephyr:

- It works with the default configuration. Threads are then found as global variables, which includes all from `K_THREAD_DEFINE()`, and called by those.
  Each of these in `prj.conf` shows more, and the panel says which are missing: `CONFIG_THREAD_MONITOR=y` for threads that are not global variables, such as
  those on a heap, `CONFIG_THREAD_NAME=y` for the names that the program gives them, and `CONFIG_INIT_STACKS=y` for **Stack peak**.
- What a thread waits for is called by the variable that it is in, such as `semaphore device_data.ready[1]`.
- **Ticks left** needs the kernel's usual list of timeouts (`CONFIG_TIMEOUT_BACKEND_...` not changed). It is counted from the kernel's last tick, which can be a while ago if
  the kernel is tickless. The list changes while it is read, so once in a while a number is wrong until the next update.
- Low numbers are urgent, as in ThreadX.
- There are no call stacks of waiting threads with `CONFIG_USE_SWITCH=y`, and no timeline with more than one core.
- Tested on the Cortex-M33 with Zephyr 4.5.0.

### A bootloader and an application

Open the application's ELF, then choose **Add a bootloader or other program…** in the menu next to
**Open ELF**, as often as needed. Or on the command line: `build/bmdebug app.elf boot1.elf boot2.elf`.
The app remembers which belong together.

When the core halts, source, call stack, variables and watch list are those of the program it is
in. So if the application crashes and the chip restarts into the bootloader, you see where in the
bootloader it is. The connection survives such resets, and the status bar says when there was one.
See `docs/debugging.md`.

A dashed line in the plot marks each reset that did not come from the app. With several programs
open, a variable is left blank while a program runs that does not have it. **Reset > Halt when the target
resets itself** stops the core before the program starts again, whatever caused the reset.

### Spectrum (F7)

Shows the amplitude spectrum of one plotted variable, over the last 1,024 to 65,536
samples up to the right-hand edge of the plot. Freeze or drag the plot to analyse an
earlier moment. Amplitudes are peak values in the variable's own units.

- Samples are interpolated onto an even grid using their cycle-counter times. In the unit
  tests, amplitude is within 0.02% up to a tenth of the sample rate and 0.5% low at a
  quarter of it. It gets worse from there to the limit, which is half the sample rate.
- Nothing filters the signal before it is sampled. Anything faster than half the sample
  rate folds back and shows up at a wrong, lower frequency. To check a suspicious peak,
  change the SWD clock or the number of plotted variables: a folded peak usually moves.
- It never analyses across a gap, such as after pausing, ticking another variable or losing frames of a stream, so
  it starts again with fewer samples.

### XY plot (Alt+9)

Shows one plotted variable against another, such as the two currents of a motor, or a value against what was asked for. It has the samples
that the plot shows, or those between the **markers** if there are any. Older ones are fainter, and the dot is the last one.

- **Lines** joins them in the order of time, and **Same scale** makes one unit as long both ways, so that a circle looks like one.
- Only variables sampled together can be combined: two from the program, or two channels of the stream. Expressions work as well.
- The values are read one after the other, some 20 µs apart, so with something fast the shape is a little off.
- Of more than 20,000 samples, only some are drawn.

### Streams

For signals too fast to poll, such as 48 kHz audio, the firmware can write to a ring buffer
that the app reads in blocks. **Stream** in the toolbar lists what the ELF offers: streams
made with `target/bmd_stream.h`, and SEGGER RTT buffers. Channels appear as extra lanes, and
the spectrum works on them too. See `docs/block-capture.md`.

### Export

**Export CSV** saves either the visible part of the plot (Ctrl+E) or everything still
held (Ctrl+Shift+E): `time_s`, then one column per plotted variable. Integers and floats
read back exactly. A stream goes to a second file ending in `-stream`, because its samples
have their own times. A cell is empty where a variable was not being sampled yet.

## Tests

    ctest --preset default                # no hardware needed
    QT_QPA_PLATFORM=offscreen build/board_test poc/firmware/build/poc.elf OTHER.elf /tmp

The second one drives the window against the board, which must be running the PoC
program. `OTHER.elf` is any different firmware, to test the wrong-program warning.

`ctest` includes `paths_test`, which runs the source view on programs from "other computers". It
is skipped without an ARM GDB.

`value_test` shows and changes values in the window. Load the program again before it, as it
changes `g_values`:

    QT_QPA_PLATFORM=offscreen build/value_test poc/firmware/build/poc.elf /tmp

`debug_test` drives the source debugger in the window:

    QT_QPA_PLATFORM=offscreen build/debug_test poc/firmware/build/poc.elf /tmp

`break_test` does the same for the breakpoints window. `fault_test` and `rtos_test` need other
programs in the board's RAM. The first loads its own, and load the PoC program again afterwards:

    make -C poc/faults && QT_QPA_PLATFORM=offscreen build/fault_test poc/faults/build/faults.elf /tmp
    make -C poc/rtos FREERTOS_DIR=...     # and once more with MINIMAL=1, for build/minimal.elf, and TICK16=1 for ticks16.elf
    poc/.venv/bin/python poc/host/load.py poc/rtos/build/rtos.elf
    QT_QPA_PLATFORM=offscreen build/rtos_test poc/rtos/build/rtos.elf /tmp    # add "minimal" for that one, "wrap" for ticks16.elf, and "other" while another program runs
    make -C poc/rtos riscv                   # the same for the RP2350's RISC-V cores. The next line loads it itself
    QT_QPA_PLATFORM=offscreen build/riscv_rtos_test poc/rtos/build/riscv.elf /tmp
    make -C poc/threadx THREADX_DIR=...    # and "threadx" for its build/threadx.elf
    make -C poc/rtx RTX_DIR=... CMSIS_DIR=...    # and "rtx" for its build/rtx.elf
    make -C poc/cmsis FREERTOS_DIR=... CMSIS_DIR=... WRAPPER_DIR=...    # and "cmsis" for its build/cmsis.elf
    ZEPHYR_BASE=... poc/zephyr/build.sh    # and "zephyr" for its build/zephyr.elf

`flash_test` programs the board from the window. **It overwrites the start of the board's flash.**
A program of over 250 KB as a fourth argument also tests cancelling:

    make -C poc/firmware flash && QT_QPA_PLATFORM=offscreen build/flash_test poc/firmware/build/poc.elf poc/firmware/build/poc-flash.elf /tmp

`machine_test` checks memory, disassembly and CPU registers:

    QT_QPA_PLATFORM=offscreen build/machine_test poc/firmware/build/poc.elf /tmp

`terminal_test` checks text through RTT in both directions:

    QT_QPA_PLATFORM=offscreen build/terminal_test poc/firmware/build/poc.elf /tmp

`expression_test` checks plots of expressions against the variables in them:

    QT_QPA_PLATFORM=offscreen build/expression_test poc/firmware/build/poc.elf /tmp

`swo_test` checks text, samples and interrupts through SWO, and their times, and `swo_window_test` the same in the window. The probe has to support it:

    build/swo_test poc/firmware/build/poc.elf
    QT_QPA_PLATFORM=offscreen build/swo_window_test poc/firmware/build/poc.elf /tmp

`event_test` checks the events of `poc/events` against that program's own record. It needs the FreeRTOS kernel and SEGGER's target sources:

    make -C poc/events FREERTOS_DIR=... SYSVIEW_DIR=...
    poc/.venv/bin/python poc/host/load.py poc/events/build/events.elf
    QT_QPA_PLATFORM=offscreen build/event_test poc/events/build/events.elf /tmp

`profile_test` checks the profile of the PoC program:

    QT_QPA_PLATFORM=offscreen build/profile_test poc/firmware/build/poc.elf /tmp

`snapshot_test` saves snapshots of a crash, of tasks and of text, and compares them with the board:

    QT_QPA_PLATFORM=offscreen build/snapshot_test poc/faults/build/faults.elf poc/rtos/build/rtos.elf poc/firmware/build/poc.elf poc/events/build/events.elf /tmp

`register_test` reads and changes peripheral registers. It hangs the chip's bus on purpose and resets the board
through its pin, so the program in RAM is gone afterwards:

    QT_QPA_PLATFORM=offscreen build/register_test poc/firmware/build/poc.elf /tmp

`stages_test` runs a bootloader and an application that crashes. **It also overwrites the start of the
board's flash.**

    make -C poc/boot && QT_QPA_PLATFORM=offscreen build/stages_test poc/boot/build /tmp

`link_test` runs the same memory and run control checks over any kind of connection:

    build/link_test poc/firmware/build/poc.elf probe raw loop localhost:3333

## C++ against Python, onboard MCU-Link, 2026-12-28

Two variables plus a cycle-counter timestamp, 3-4 s runs. "Worst" is the longest gap.

| Streaming | Python (pyOCD) | worst | C++ | worst |
|---|---|---|---|---|
| 8 MHz SWD | 11,870/s | 0.5 ms | 11,900/s | 0.16 ms |
| 20 MHz SWD | 13,120/s | 14.3 ms | 18,100/s | 0.12 ms |
| 20 MHz, `--merge` | - | - | 23,460/s | 0.09 ms |

| One read at a time | Python (pyOCD) | C++ |
|---|---|---|
| 8 MHz SWD | 3,970/s | 8,000/s |
| 20 MHz SWD | 4,250/s | 11,020/s |
| Paced at 1 kHz, 1-99% interval | 981-1022 us (8 MHz) | 997-1003 us (20 MHz) |

- The ceiling above 8 MHz was the Python host. At 8 MHz both send the same packets and
  SWD is the limit, so streaming speed is equal.
- 20 s of streaming at 20 MHz caught every value of the 10 kHz counter.
- `--merge` reads variables that sit next to each other with one address write.
- Pacing at 4 kHz missed 2 of 12,000 slots, with a worst gap of 1.05 ms: ordinary desktop
  scheduling. Streaming does not depend on wake-up times in the same way.
- Clock speeds are what was requested; the real SWD clock was not measured. 25 MHz also
  worked here, but that is over on-board traces, not a cable.
