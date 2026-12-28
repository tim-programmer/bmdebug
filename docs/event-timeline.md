# Interrupts and events on the timeline (PLAN, nothing built yet)

Today's timeline samples which task is running, so it misses anything shorter than about 50-100 µs, and shows no
interrupts. Here the firmware records each event itself, with an exact time, and the app reads them in blocks.

## Format: SEGGER SystemView over RTT

- FreeRTOS already has the hooks, and SEGGER has the code for them (V8 to V11), as well as for Zephyr, ThreadX,
  NuttX and programs without an RTOS. The user adds files and a few lines, and nothing of ours.
- The packet format is described in the comment at the top of `SEGGER_SYSVIEW.c`: event number, values of 7 bits per
  byte, and the time since the previous event. The decoder is written from that.
- Licence (read in 3.58 and 3.60e, not legal advice): source and binaries may be used and passed on, changed or not, if the source
  keeps its notice. We still copy none of it: the test program takes it from a folder, as it does with FreeRTOS.
  The licence of the event description files (`SYSVIEW_FreeRTOS.txt`) was not checked, so we do not ship those.
- An own format would be smaller, but every kernel would need hooks for it. Not worth it.

## What it shows

1. **Tasks**, exactly: running, and ready but waiting.
2. **Interrupts**, one row each, named from the vector table or the chip's description.
3. **Marks and messages** from the firmware (`SEGGER_SYSVIEW_Mark`, `_Print`).
4. **Numbers**: how often each interrupt came, its longest and total time, and the CPU load.
5. **Lost events** as a visible gap. The firmware counts those that did not fit.

On the same time axis as the plots, because both use the cycle counter by default.

## What the user should know

- **Only interrupts that report themselves are seen**: their handlers need an enter and an exit call. FreeRTOS's own
  tick does that already.
- **It changes the timing a little**: each event costs the firmware some cycles. We measure how many.
- **Needs** under 2 KB of flash and 1-4 KB of RAM for the buffer, by SEGGER's figures.
- **It writes to the target**: the start and stop command, and how far the buffer was read.
- **It shares the connection** with plotted variables. SEGGER gives 5-15 KB/s as usual and up to 200 KB/s for a busy
  system. We measured 407 KB/s at 8 MHz with nothing else going on.
- Without this code in the firmware, the sampled timeline works as it does now.

## Steps

1. Decoder in `probe/`, without the GUI: tested with made-up, cut off, damaged and lost data.
2. Reading it along with the variables, starting and stopping, and matching its clock to ours. This needs an exact
   time for one event: `LastTxTimeStamp` in the firmware's own variables should give it. To be tried first.
3. A test program with a timer interrupt of known rate and length, to check times against.
4. Rows in the timeline, then the table of numbers.
5. Measure: cost per event, highest rate without loss, and what is left for variables.

Not in the first version: names for every FreeRTOS call, heap events, saving to SystemView's own file format, more than
one core, and the events before a crash (the mode for that exists, and would fit in snapshots).
