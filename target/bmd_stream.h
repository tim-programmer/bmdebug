/* Block capture streams for bmdebug. See docs/block-capture.md.
 *
 *   BMD_STREAM(audio_in, BMD_S16, 2, 48000, 4096, 64);   file scope
 *   bmd_init(&audio_in);                                 once, at start-up
 *   bmd_write(&audio_in, samples, 64);                   from one interrupt or task
 *
 * The debugger only reads. Writing never waits and costs the same with or without it.
 * On cores with a data cache (Cortex-M7), place streams in DTCM or non-cacheable RAM.
 */
#ifndef BMD_STREAM_H
#define BMD_STREAM_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BMD_MAGIC 0x31444D42u /* "BMD1" */

enum { BMD_S16 = 1, BMD_S32 = 2, BMD_F32 = 3 };

typedef struct {
    volatile uint32_t magic;   /* set last, once everything else is valid */
    uint8_t format;            /* BMD_S16, BMD_S32 or BMD_F32 */
    uint8_t channels;          /* interleaved, 1 to 8 */
    uint16_t max_block;        /* most frames ever written in one go */
    uint32_t rate_hz;          /* nominal frames per second */
    uint32_t capacity;         /* frames in the ring, a power of two */
    void *data;
    volatile uint32_t written; /* frames written since bmd_init(); wraps */
} bmd_stream_t;

#define BMD_SAMPLE_SIZE(format) ((format) == BMD_S16 ? 2u : 4u)

#ifdef __cplusplus
#define BMD_ASSERT(condition, text) static_assert(condition, text)
#else
#define BMD_ASSERT(condition, text) _Static_assert(condition, text)
#endif

/* Defines a global stream and its ring buffer. */
#define BMD_STREAM(name, format_, channels_, rate_, capacity_, max_block_)                      \
    BMD_ASSERT(((capacity_) & ((capacity_) - 1)) == 0, "capacity must be a power of two");      \
    BMD_ASSERT((max_block_) > 0 && (capacity_) >= 2 * (max_block_), "capacity: at least 2 blocks"); \
    BMD_ASSERT((channels_) >= 1 && (channels_) <= 8, "1 to 8 channels");                        \
    static uint32_t name##_data[((capacity_) * (channels_) * BMD_SAMPLE_SIZE(format_) + 3) / 4]; \
    bmd_stream_t name = {0, format_, channels_, max_block_, rate_, capacity_, name##_data, 0}

static inline void bmd_barrier(void) { __asm volatile("dmb" ::: "memory"); }

static inline void bmd_init(bmd_stream_t *s)
{
    s->written = 0;
    bmd_barrier();
    s->magic = BMD_MAGIC;
}

/* Copies `frames` frames, at most max_block. One writer per stream. */
static inline void bmd_write(bmd_stream_t *s, const void *samples, uint32_t frames)
{
    const uint32_t frame_size = s->channels * BMD_SAMPLE_SIZE(s->format);
    const uint32_t at = s->written & (s->capacity - 1u);
    const uint32_t first = frames < s->capacity - at ? frames : s->capacity - at;
    memcpy((uint8_t *)s->data + at * frame_size, samples, first * frame_size);
    memcpy(s->data, (const uint8_t *)samples + first * frame_size, (frames - first) * frame_size);
    bmd_barrier();
    s->written += frames;
}

#ifdef __cplusplus
}
#endif
#endif
