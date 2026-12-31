# Interrupts and events

**Events** in the toolbar (Alt+6) shows what the firmware records itself with SEGGER SystemView: every switch between
tasks, interrupts, marks and messages, each with its exact time. They appear below the plots, on the same time axis,
and take the place of the sampled timeline. Without SystemView in the firmware, that one works as before.

## What it shows

- **Interrupts** in orange, **tasks** in blue with the most urgent at the top, then idle time and the scheduler. A thin grey
  line means that the task was ready but something else ran.
- **Marks** in green, and messages as lines with their text. Warnings are yellow, errors and lost events red.
- With the mouse over it: what had the core, and for how long. Zoom in down to 0.1 ms.
- Hatched: not known, as events were lost. Dotted: the core was halted.
- The panel has a table of how often each came, its share of the CPU, its **longest** run and a task's **longest wait**.
  Double-click a row to see its longest run in the plot, or its last column for the longest wait. **Start over** counts from now on.
- When the core halts, what is left in the buffer is read, so you see what led to a breakpoint or a fault.
  A snapshot keeps the last 10 seconds of them, along with the plot.
- Scripts get all of this too, as numbers to test: see `trace` in `docs/scripting.md`.

## In the firmware

SEGGER's files come with [SystemView](https://www.segger.com/products/development-tools/systemview/). We copy none of them.
For FreeRTOS, as in `poc/events`:

1. Compile `SEGGER_RTT.c`, `SEGGER_RTT_ASM_ARMv7M.S`, `SEGGER_SYSVIEW.c` and `SEGGER_SYSVIEW_FreeRTOS.c` for your version, with `-g`.
2. Include `SEGGER_SYSVIEW_FreeRTOS.h` at the end of `FreeRTOSConfig.h`, and set `INCLUDE_xTaskGetIdleTaskHandle` to 1.
3. Switch the cycle counter on (a Cortex-M0 or M0+ has none: see below), and call `SEGGER_SYSVIEW_Init()` and `SEGGER_SYSVIEW_SetRAMBase()` before creating tasks.
   No need to call `SEGGER_SYSVIEW_Start()`: the app does that when the panel is open, and stops it afterwards.
4. In each interrupt handler that you want to see, call `SEGGER_SYSVIEW_RecordEnterISR()` first and
   `SEGGER_SYSVIEW_RecordExitISR()` last. **Others do not show up**, and their time counts for whatever they interrupted.
   FreeRTOS's tick has these already.
5. Handlers that record events must not have a higher priority than `SEGGER_RTT_MAX_INTERRUPT_PRIORITY` lets RTT hold off.

### Without a cycle counter

On a Cortex-M0 or M0+, the firmware makes the time stamps itself. SEGGER's `SEGGER_SYSVIEW_Config_NoOS_CM0.c` has the function for it,
`SEGGER_SYSVIEW_X_GetTimestamp()`, from the SysTick counter and a count of ticks. It is exact to a cycle:

- Its `SEGGER_SYSVIEW_TickCnt` has to go up **first thing in the SysTick handler**, before anything is recorded. With FreeRTOS, put your own
  handler in the vector table that counts and then calls `xPortSysTickHandler()`. Counting in the tick hook is too late: then some events
  appear a tick early.
- Give `SEGGER_SYSVIEW_Init()` the core clock as the frequency of the time stamps, since that is what SysTick counts.
- On an M0+, SEGGER says to define `SEGGER_SYSVIEW_GET_INTERRUPT_ID()` as `SEGGER_SYSVIEW_X_GetInterruptId()`, which is in the same file.

The tick count alone, `xTaskGetTickCountFromISR()` with the tick rate as the frequency, works too. But then everything that happens within a tick seems to
happen at once, so short interrupts take no time. `poc/events` has both kinds: `events-systick.elf` and `events-ticks.elf`. For a real M0+, see `poc/rp2040/events`.

The app sees by itself which clock it is. It cannot read this one, so it works out from when the events arrive how it relates to its own.

Interrupts are named after their handlers, unless the firmware names them (`I#47=Motor` in its system description).

## What it costs

Measured on the MCXN947 at 48 MHz through the onboard MCU-Link:

- **155 cycles** for one event, or 3.2 µs. SEGGER gives under 2 KB of flash. `poc/events` uses a buffer of 4 KB.
- Plotting gets slower. With 13,000 events a second (107 KB/s) and one variable, sampling went from 17,900 to 9,200 a second.
- The most events per second that arrived with none lost, in steps of the test:

| SWD clock | Nothing plotted | One variable |
|---|---|---|
| 8 MHz | 44,000 (276 KB/s) | 28,000 (187 KB/s) |
| 20 MHz | 77,000 (456 KB/s) | 44,000 (277 KB/s) |

If some are lost, the app says how many. Then use a larger buffer (`SEGGER_SYSVIEW_RTT_BUFFER_SIZE`), a faster SWD clock,
or fewer variables.

## How exact it is

- The time stamps come from the cycle counter, as the app's own do. Against the firmware's own record, 200 interrupts
  were off by at most 2 cycles.
- **With a clock of the firmware's own**, how long things take is as exact as that clock, or within 0.5% in the first
  seconds. Next to plotted values, events were off by up to 1 ms in the first second and 0.3 ms from then on, at 8 MHz SWD. That
  was measured on the MCXN947 without use of its cycle counter. Expect more over a slow connection.
- **On a real Cortex-M0+**, an RP2040 at 48 MHz, each of 500 to 1,000 interrupts a second was compared with the chip's own microsecond timer:
  none was missing, how long they took was right within 6 µs, and when they began within 0.1 ms over a second. With another interrupt 6,000 times
  a second, that made 17,000 events a second, and none were lost. The program is `poc/rp2040/events`.
- An event is recorded a little after what it tells of: about 1 µs after the handler began, here.
- **Plotted values are read a little after the time they are shown at**: up to 25 µs at 8 MHz with one variable, and rarely more (40 µs once). So a step in a plot can
  appear that much before the interrupt that caused it.

## Limits

- It **writes to the target**: the start and stop commands, and how far the buffer was read.
- Only one program can read the buffer, so do not use SEGGER's SystemView at the same time.
- It needs debug information for `SEGGER_SYSVIEW.c`, as the time of the last event is read from there.
- FreeRTOS does not record when a task begins to wait without a time limit, only when it goes on. The app allows for that.
- Not shown: FreeRTOS's individual calls, the heap, and more than one core. Not possible yet: saving to SystemView's own files.
- Tested with FreeRTOS V11.3.3 and SystemView 3.60e. Its support for other kernels should work too, but was not tried.

The format is described in the comment at the top of `SEGGER_SYSVIEW.c`; the decoder is in `probe/sysview.cpp`. One thing differs from
that comment: the number of lost events is counted from the firmware's start, not since the last report.
