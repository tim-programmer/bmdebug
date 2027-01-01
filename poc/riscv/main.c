/* Live-variable and debugging target for a RISC-V core of an RP2350.
 *
 * Runs from SRAM, so loading it never touches flash. No SDK. It selects 150 MHz itself, from the board's 12 MHz crystal.
 * Every 15,000 cycles (10 kHz) tick() counts g_counter and all that follows from it. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE_HZ 150000000u
#define TICK_HZ 10000u

typedef struct {
    uint32_t counter, inverse; /* g_counter, ~g_counter */
    int16_t axis[2];           /* g_counter % 1000 - 500, and twice that */
    float half;                /* g_counter / 2 */
} live_t;
volatile uint32_t g_counter;
volatile live_t g_live;
volatile uint32_t g_far[4][256]; /* [i][0]: the counter plus i */
volatile uint32_t g_loops;       /* rounds of the main loop since the start */
volatile uint32_t g_depth;       /* of the last call to descend() */
volatile uint32_t g_ask;         /* the host sets it: 1 runs into an EBREAK, 2 into an illegal instruction, 3 reads a bad address */
volatile uint32_t g_answered;
volatile uint32_t g_trapped;     /* mcause of the last exception */
__attribute__((used)) volatile uint32_t g_tick_hz = TICK_HZ;
__attribute__((used)) volatile uint32_t g_core_hz = CORE_HZ;

extern uint32_t __bss_start__, __bss_end__;

static inline uint32_t cycles(void)
{
    uint32_t v;
    __asm volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

__attribute__((noinline)) uint32_t descend(uint32_t n)
{
    volatile uint32_t here = n;
    return n ? descend(n - 1) + here : 0;
}

__attribute__((noinline)) void tick(uint32_t n)
{
    g_counter = n;
    g_live.counter = n;
    g_live.inverse = ~n;
    const int32_t a = (int32_t)(n % 1000u) - 500;
    g_live.axis[0] = (int16_t)a;
    g_live.axis[1] = (int16_t)(2 * a);
    g_live.half = (float)n / 2;
    for (uint32_t i = 0; i < 4; i++) g_far[i][0] = n + i;
}

/* Notes what happened, and goes on after the instruction. */
__attribute__((interrupt("machine"), aligned(4))) static void trap(void)
{
    uint32_t cause, at;
    __asm volatile("csrr %0, mcause\n csrr %1, mepc" : "=r"(cause), "=r"(at));
    g_trapped = cause;
    at += (*(volatile uint16_t *)at & 3u) == 3u ? 4u : 2u;
    __asm volatile("csrw mepc, %0" : : "r"(at));
}

static void clock_150mhz(void)
{
    REG(0x40048000) = 0xFABAA0u;                      /* the crystal */
    while (!(REG(0x40048004) >> 31)) { }
    REG(0x4001003C) = 0;                              /* clk_sys from clk_ref */
    while (!(REG(0x40010044) & 1u)) { }
    REG(0x40010030) = 2;                              /* clk_ref from the crystal */
    while (!(REG(0x40010038) & 4u)) { }
    REG(0x40022000) = 1u << 14;                       /* reset the PLL */
    REG(0x40023000) = 1u << 14;
    while (!(REG(0x40020008) & 1u << 14)) { }
    REG(0x40050000) = 1;
    REG(0x40050008) = 125;                            /* 1500 MHz */
    REG(0x40053004) = 0x21;
    while (!(REG(0x40050000) >> 31)) { }
    REG(0x4005000C) = 5u << 16 | 2u << 12;            /* by 10 */
    REG(0x40053004) = 8;
    REG(0x4001003C) = 1;                              /* clk_sys from the PLL */
    while (!(REG(0x40010044) & 2u)) { }
}

int main(void)
{
    clock_150mhz();
    __asm volatile("csrw mtvec, %0" : : "r"(trap));
    uint32_t next = cycles(), n = 0;
    for (;;) {
        g_loops++;
        if (g_ask != g_answered) {
            const uint32_t ask = g_ask;
            if (ask == 1) __asm volatile("ebreak");
            if (ask == 2) __asm volatile(".half 0");
            if (ask == 3) (void)REG(0x30000000u);
            g_answered = ask;
        }
        if ((int32_t)(cycles() - next) < 0) continue;
        next += CORE_HZ / TICK_HZ;
        tick(++n);
        if (n % 16u == 0) g_depth = descend(5);
    }
}

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;
    main();
    for (;;) { }
}

__attribute__((naked, used, section(".first"))) void _start(void)
{
    __asm volatile("csrw mie, zero\n csrw mcountinhibit, zero\n la sp, __stack_top__\n mv ra, zero\n j start\n");
}
