# Block capture

For signals too fast to poll, such as 48 kHz audio. The firmware writes frames into a ring
buffer in RAM, and the debugger reads them in blocks while the core runs.

The debugger supports two formats: our own, described here, and SEGGER RTT. Pick one in the
toolbar under **Stream**. One stream runs at a time, alongside polled variables.

## Our format in short

- One small struct per stream, found by name through the ELF. No RAM scan.
- The debugger **only reads**. The firmware never waits for it, and behaves the same
  whether or not it is attached.
- A single counter says how much has been written. The debugger works out what is new, and
  what it lost.

## Layout

```c
#define BMD_MAGIC 0x31444D42u           /* "BMD1" in memory */

typedef enum { BMD_S16 = 1, BMD_S32 = 2, BMD_F32 = 3 } bmd_format_t;

typedef struct {
    uint32_t magic;             /*  0: set last, once everything else is valid */
    uint8_t  format;            /*  4: bmd_format_t */
    uint8_t  channels;          /*  5: interleaved, 1 to 8 */
    uint16_t max_block;         /*  6: most frames ever written in one go */
    uint32_t rate_hz;           /*  8: nominal frames per second */
    uint32_t capacity;          /* 12: frames in the ring, a power of two */
    void    *data;              /* 16: 4-byte aligned */
    volatile uint32_t written;  /* 20: frames written since start; wraps at 2^32 */
} bmd_stream_t;                 /* 24 bytes */
```

A frame is one sample of every channel. Frame `n` is at index `n % capacity`. Because the
capacity is a power of two, that stays right when `written` wraps (after 24.8 hours at
48 kHz).

## Firmware side

One header, `target/bmd_stream.h`, with no dependencies:

```c
BMD_STREAM(audio_in, BMD_S16, 2, 48000, 4096, 64);  /* name, format, channels, rate, frames, max_block */

bmd_init(&audio_in);
bmd_write(&audio_in, samples, 64);   /* from the audio interrupt */
```

`bmd_write` copies the frames, issues a `DMB`, then advances `written`. It has no locks and
no waiting, and one writer per stream. The cost is a copy of the block plus a few
instructions.

Not tried yet: if DMA already fills a circular buffer, `data` can point straight at it, and the firmware
only advances `written` in its DMA interrupts. DMA keeps going while an interrupt is
pending, so it can be slightly more than one block ahead of `written`. Setting `max_block`
to two blocks covers that. An ordinary two-half buffer then has nothing left that is sure
to be safe, so this needs a ring of at least four blocks with an interrupt for each.

**Data cache (i.MX RT1060):** the probe reads memory, not the Cortex-M7's cache. Streams
there must live in DTCM or non-cacheable RAM. The MCXN947's Cortex-M33 has no data cache.

## Debugger side

1. Read `written` as `w1`. New frames run from the last one read up to `w1`.
2. Read them in blocks.
3. Read `written` again as `w2`. The firmware may have overwritten anything older than
   `w2 + max_block - capacity` meanwhile, so discard those frames and count them as lost.
4. Lost frames show as a gap in the plot. The spectrum already refuses to cross gaps.

If `written` goes backwards or `magic` is wrong, the target was reset: start over.

**Time:** the debugger works out the true frame rate by watching `written` against the
cycle counter, for the first half second and then continuously. That puts streams and
polled variables on one time line. They agreed to 0.25 ms in the board test. Nothing is
shown during that first half second.

## Does it fit?

Measured on 2026-12-28: block reads from MCXN947 SRAM through the onboard MCU-Link, with
nothing else being polled. This timed the reads and did not check the data.

| SWD clock | Speed |
|---|---|
| 8 MHz | 407 KB/s |
| 20 MHz | 667 KB/s |

| 48 kHz signal | Needs | Share at 8 MHz | Share at 20 MHz |
|---|---|---|---|
| 16-bit mono | 96 KB/s | 24% | 14% |
| 16-bit stereo | 192 KB/s | 47% | 29% |
| 32-bit stereo | 384 KB/s | 94% (too tight) | 58% |
| 32-bit, 4 channels | 768 KB/s | no | no |

Polled variables get what is left over.

The ring has to cover the longest time the host might not read. For 16-bit stereo:

| Ring | Covers |
|---|---|
| 4 KB (1,024 frames) | 21 ms |
| 16 KB (4,096 frames) | 85 ms |
| 32 KB (8,192 frames) | 171 ms |

The longest gap in the measurements above was 1.3 ms, but those runs lasted 1.5 s on an
otherwise quiet desktop. 16 KB is a comfortable starting point.

## Using RTT

The app finds `_SEGGER_RTT` in the ELF and offers its up-buffers as RTT0, RTT1 and so on.
RTT itself does not say what the data is, so either name the buffer in J-Scope style:

```c
SEGGER_RTT_ConfigUpBuffer(1, "JScope_i2i2", buffer, sizeof buffer, SEGGER_RTT_MODE_NO_BLOCK_SKIP);
SEGGER_RTT_Write(1, frames, sizeof frames);     /* whole frames only */
```

or type the format next to the stream picker: one pair per channel out of `i1 i2 i4` signed,
`u1 u2 u4` unsigned, `f4` float, `b1` flag, `t4` time stamp (plotted as an ordinary number).
The frame rate is measured. Text output, such as the usual buffer 0, is not shown.

| | Ours | RTT |
|---|---|---|
| Debugger writes to target RAM | never | yes, the buffer's read position |
| When the host is too slow | losses are counted exactly | firmware drops data without telling |
| Format | in the header | from a J-Scope name, or typed in |
| Works with existing tools and firmware | no | yes |

With RTT the app can only warn that the buffer got nearly full. After that, neither the
measured rate nor the times can be trusted. Do not use another RTT viewer on the same
buffer at the same time.

In `SEGGER_RTT_MODE_BLOCK_IF_FIFO_FULL` the firmware waits whenever nobody is reading.

## Tested

On the MCXN947 with the onboard MCU-Link: 48 kHz 16-bit stereo, a 1 kHz sine on the left and
a frame counter on the right, 3 s runs at 8 and 20 MHz SWD, through both formats (RTT with
SEGGER's own code). No frame was lost, repeated or wrong. Polling two variables alongside
still gave 5,000 samples/s at 8 MHz. At 1 MHz, which is too slow, our format reported its
losses and every frame it kept was right.

Not tested: 32-bit formats on hardware, DMA rings, and the i.MX RT1060.
