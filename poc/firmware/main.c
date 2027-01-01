/* Live-variable test target for the FRDM-MCXN947, core 0.
 *
 * Runs entirely from SRAM, so loading it never touches flash. No SDK. It selects
 * the 48 MHz FRO itself, because the clock left after reset depends on how far the
 * boot ROM got (12 MHz was measured after a debugger reset-and-halt).
 *
 * With NRF54L defined, for Nordic's nRF54L series instead, at 64 MHz and 2 kHz.
 *
 * Every SysTick (TICK_HZ) the ISR increments g_counter, then sets g_sine to
 * sin(2*pi * (g_counter % SINE_TICKS) / SINE_TICKS). The host can therefore
 * check one variable against the other as well as against the cycle counter.
 */
#include <stdlib.h>
#include <math.h>
#include <stdint.h>

#include "bmd_stream.h"
#ifdef HAVE_RTT
#include "SEGGER_RTT.h"
#endif

#ifdef NRF54L
#define CORE_HZ    64000000u
#define TICK_HZ    2000u /* so that all of it fits through SWO at 1 Mbaud, the most of its J-Link */
#else
#define CORE_HZ    48000000u
#define TICK_HZ    10000u
#endif
#define SINE_TICKS 1000u /* 10 Hz at 10 kHz */

#define REG(a)      (*(volatile uint32_t *)(a))
#define SYST_CSR    REG(0xE000E010u)
#define SYST_RVR    REG(0xE000E014u)
#define SYST_CVR    REG(0xE000E018u)
#define SCB_VTOR    REG(0xE000ED08u)
#define SCB_CPACR   REG(0xE000ED88u)
#define DEMCR       REG(0xE000EDFCu)
#define DWT_CTRL    REG(0xE0001000u)
#define SCG_CSR     REG(0x40044010u)
#define SCG_RCCR    REG(0x40044014u)
#define SCG_FIRCCSR REG(0x40044300u)
#define SCG_FIRCCFG REG(0x40044308u)
#define NVIC_ICER   ((volatile uint32_t *)0xE000E180u)
#define NVIC_ICPR   ((volatile uint32_t *)0xE000E280u)

volatile uint32_t g_counter;
volatile float g_sine;

/* Parameters the host reads instead of hard-coding. */
__attribute__((used)) volatile uint32_t g_tick_hz = TICK_HZ;
__attribute__((used)) volatile uint32_t g_cycles_per_tick = CORE_HZ / TICK_HZ;
__attribute__((used)) volatile uint32_t g_sine_ticks = SINE_TICKS;

/* Nested data for testing the variable tree. Everything follows from g_counter. */
typedef struct { float kp, ki; } gains_t;
typedef struct { int16_t x, y; } point_t;
typedef struct {
    uint32_t ticks;               /* g_counter */
    gains_t gains;                /* 1.5, 0.25 */
    int16_t axis[3];              /* (g_counter % 1000 - 500) * (1, 2, 3) */
    uint8_t low_byte;             /* g_counter & 0xFF */
    unsigned phase : 3;           /* g_counter & 7 */
    signed offset : 4;            /* (g_counter & 15) - 8 */
    union { uint32_t word; uint8_t byte[4]; } raw; /* ~g_counter */
    struct { int32_t negative; }; /* -g_counter, in an anonymous struct */
    uint64_t wide;                /* g_counter << 28, so the high half changes all the time */
    int64_t around;               /* up and down through 0, in steps of 1 << 29 */
    double real;                  /* g_counter * 1.1 */
} motor_t;

volatile motor_t g_motor = {.gains = {1.5f, 0.25f}};
volatile point_t g_points[4];     /* x = index, y = g_counter % 100 + index */
volatile float g_history[256];    /* the last 256 values of g_sine */
volatile uint8_t g_grid[2][3];    /* row * 10 + column */

/* For testing how values are shown and edited. Only the host changes these. */
typedef enum { MODE_OFF, MODE_SLOW, MODE_FAST = 5, MODE_NEGATIVE = -1 } mode_e;
typedef struct {
    mode_e mode;
    _Bool on;
    char letter;
    char name[12];
    const char *text;
    double precise;
    int64_t big;
    uint16_t half[2];
    struct { unsigned a : 5; signed b : 6; unsigned c : 21; } bits;
} values_t;
__attribute__((used)) volatile values_t g_values = {
    MODE_FAST, 1, 'A', "board", "pointed \"at\"", 0.1, -5000000000, {1, 2}, {3, -4, 5}};

/* 48 kHz stereo, by the core's clock: 24 frames every 5 ticks. Left is a 1 kHz sine of
 * amplitude 20000, right the low 16 bits of the frame number. */
#define BLOCK 24
#define BLOCK_TICKS 5
BMD_STREAM(audio_in, BMD_S16, 2, 48000, 4096, BLOCK);
static int16_t s_tone[48];
static uint32_t s_frame;
#ifdef HAVE_RTT
static uint32_t s_rtt_data[4096]; /* the same frames through RTT up-buffer 1 */
#endif

static void audio_block(void)
{
    int16_t block[BLOCK][2];
    for (int i = 0; i < BLOCK; i++, s_frame++) {
        block[i][0] = s_tone[s_frame % 48u];
        block[i][1] = (int16_t)s_frame;
    }
    bmd_write(&audio_in, block, BLOCK);
#ifdef HAVE_RTT
    SEGGER_RTT_Write(1, block, sizeof block);
#endif
}

/* Text through RTT buffer 0: a line now and then, and an echo of what comes in. */
/* "swo 0000005000\n" twice a second through the ITM, if a debugger has switched it on: four bytes
 * per tick, and only if there is room, so nothing ever waits. */
static void swo_output(uint32_t n)
{
    static union { char text[16]; uint32_t words[4]; } line = {"swo 0000000000\n"};
    if (!(*(volatile uint32_t *)0xE0000E80u & 1u)) return; /* ITM_TCR */
    const uint32_t i = n % (TICK_HZ / 2u);
    if (i >= 4) return;
    if (i == 0)
        for (uint32_t k = 13, v = n; k > 3; k--, v /= 10u) line.text[k] = (char)('0' + v % 10u);
    volatile uint32_t *port = (volatile uint32_t *)0xE0000000u;
    if (*port & 1u) *port = line.words[i];
}

static void text_output(uint32_t n)
{
#ifdef HAVE_RTT
    static char line[24] = "you said ";
    static unsigned length = 9;
    if (n % 5000u == 0) {
        char text[] = "\x1b[32mtick 0000000000\x1b[0m\n";
        for (uint32_t i = 19, v = n; i > 9; i--, v /= 10u) text[i] = (char)('0' + v % 10u);
        SEGGER_RTT_Write(0, text, sizeof text - 1);
    }
    char c;
    while (SEGGER_RTT_Read(0, &c, 1)) {
        line[length++] = c;
        if (c == '\n' || length == sizeof line) {
            SEGGER_RTT_Write(0, line, length);
            length = 9;
        }
    }
#else
    (void)n;
#endif
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__, __stack_limit__;
#ifdef IN_FLASH
extern uint32_t __data_start__, __data_end__, __data_load__;
#endif

void SysTick_Handler(void)
{
    uint32_t n = g_counter + 1u;
    g_counter = n;
    float s = sinf((float)(n % SINE_TICKS) * (6.28318530718f / (float)SINE_TICKS));
    g_sine = s;
    g_history[n % 256u] = s;

    int a = (int)(n % 1000u) - 500;
    g_motor.ticks = n;
    for (int i = 0; i < 3; i++) g_motor.axis[i] = (int16_t)(a * (i + 1));
    g_motor.low_byte = (uint8_t)n;
    g_motor.phase = n & 7u;
    g_motor.offset = (int)(n & 15u) - 8;
    g_motor.raw.word = ~n;
    g_motor.negative = -(int32_t)n;
    g_motor.wide = (uint64_t)n << 28;
    g_motor.around = ((int64_t)abs((int)(n % 256u) - 128) - 64) * (1 << 29);
    g_motor.real = n * 1.1;
    for (int i = 0; i < 4; i++) {
        g_points[i].x = (int16_t)i;
        g_points[i].y = (int16_t)((int)(n % 100u) + i);
    }
    if (n % BLOCK_TICKS == 0) audio_block();
    text_output(n);
    swo_output(n);
}

/* Distinct loop so a crash is obvious in a debugger. */
void Fault_Handler(void)
{
    for (;;) { }
}

extern void (*const g_vectors[])(void);

#ifdef NRF54L
static void core_clock(void)
{
    REG(0x50120800u) = 3; /* OSCILLATORS PLL.FREQ: 64 MHz */
    while ((REG(0x50120804u) & 3u) != 3u) { }
}
#else
static void select_clock(uint32_t source)
{
    SCG_RCCR = source << 24;
    while (((SCG_CSR >> 24) & 0xFu) != source) { }
}

static void core_clock(void)
{
    select_clock(2);                 /* SIRC 12 MHz while FIRC is reconfigured */
    SCG_FIRCCSR &= ~(1u << 23);      /* unlock */
    SCG_FIRCCSR &= ~1u;              /* FIRC off */
    SCG_FIRCCFG = 0;                 /* 48 MHz range */
    SCG_FIRCCSR |= 1u;
    while (!(SCG_FIRCCSR & (1u << 24))) { } /* FIRCVLD */
    select_clock(3);                 /* FIRC */
}
#endif

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;
#ifdef IN_FLASH
    const uint32_t *from = &__data_load__;
    for (uint32_t *p = &__data_start__; p < &__data_end__; p++) *p = *from++;
#endif

    for (int i = 0; i < 16; i++) { /* drop anything the previous program left on */
        NVIC_ICER[i] = 0xFFFFFFFFu;
        NVIC_ICPR[i] = 0xFFFFFFFFu;
    }
    SCB_VTOR = (uint32_t)g_vectors;
    SCB_CPACR |= 0xFu << 20; /* FPU on */
    __asm volatile("dsb\n isb");

    core_clock();
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 3; c++) g_grid[r][c] = (uint8_t)(r * 10 + c);

    for (int i = 0; i < 48; i++) s_tone[i] = (int16_t)(20000.0f * sinf((float)i * (6.28318530718f / 48.0f)));
    bmd_init(&audio_in);
#ifdef HAVE_RTT
    SEGGER_RTT_ConfigUpBuffer(1, "JScope_i2i2", s_rtt_data, sizeof s_rtt_data, SEGGER_RTT_MODE_NO_BLOCK_SKIP);
#endif

    DEMCR |= 1u << 24;   /* TRCENA */
    DWT_CTRL |= 1u;      /* free-running cycle counter */

    SYST_RVR = CORE_HZ / TICK_HZ - 1u;
    SYST_CVR = 0;
    SYST_CSR = 7u;       /* core clock, interrupt, enable */
    __asm volatile("cpsie i");

    for (;;) __asm volatile("nop"); /* no wfi: keep the clocks steady */
}

#ifdef IN_FLASH
int main(void) { start(); }
#define FIRST main
#else
#define FIRST start
#endif

__attribute__((naked, noreturn)) void Reset_Handler(void)
{
    __asm volatile(
        "cpsid i\n"
        "movs r0, #0\n"
        "msr control, r0\n"
        "isb\n"
        "msr msplim, r0\n"
        "ldr r0, =__stack_top__\n"
        "msr msp, r0\n"
        "ldr r0, =__stack_limit__\n"
        "msr msplim, r0\n"
        "b %c0\n" : : "i"(FIRST));
}

__attribute__((section(".vectors"), used, aligned(128)))
void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler,
    Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
    0, 0, 0, Fault_Handler, Fault_Handler, 0, Fault_Handler, SysTick_Handler,
};

/* For following pointers: a ring of three. The host moves g_first. */
typedef struct link {
    struct link *next;
    uint32_t id;
    volatile motor_t *motor;
    uint32_t *number;
} link_t;
static uint32_t s_number = 1234;
static link_t s_links[3] = {{&s_links[1], 10, &g_motor, &s_number}, {&s_links[2], 20, 0, 0}, {&s_links[0], 30, &g_motor, 0}};
__attribute__((used)) link_t *volatile g_first = &s_links[0];
