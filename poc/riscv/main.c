/* Live-variable and debugging target for a RISC-V core of an RP2350, or with CHIP=esp32c6 of an ESP32-C6.
 *
 * Runs from SRAM, so loading it never touches flash. No SDK. It selects 150 MHz itself, from the board's 12 MHz crystal. The ESP32-C6
 * stays at the 40 MHz of its crystal. 10,000 times a second tick() counts g_counter and all that follows from it. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#ifdef ESP32C6
#define CORE_HZ 40000000u
#define BAD_ADDRESS 0x10u /* reads as 0, without a fault */
#else
#define CORE_HZ 150000000u
#define BAD_ADDRESS 0x30000000u
#endif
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
volatile uint32_t g_ask;         /* the host sets it: 1 runs into an EBREAK, 2 into an illegal instruction, 3 reads a bad address, 4 calls one, 5 uses ECALL ten times */
volatile uint32_t g_answered;
volatile uint32_t g_trapped;     /* mcause of the last exception */
__attribute__((used)) volatile uint32_t g_tick_hz = TICK_HZ;
__attribute__((used)) volatile uint32_t g_core_hz = CORE_HZ;

extern uint32_t __bss_start__, __bss_end__;

static inline uint32_t cycles(void)
{
    uint32_t v;
#ifdef ESP32C6
    __asm volatile("csrr %0, 0x7E2" : "=r"(v)); /* mpccr, its own counter */
#else
    __asm volatile("csrr %0, mcycle" : "=r"(v));
#endif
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
__attribute__((interrupt("machine"), aligned(256))) static void trap(void)
{
    uint32_t cause, at, from;
    __asm volatile("csrr %0, mcause\n csrr %1, mepc\n mv %2, ra" : "=r"(cause), "=r"(at), "=r"(from));
    g_trapped = cause;
    if (at == 0xF0000000u) at = from; /* there is no instruction there */
    else at += (*(volatile uint16_t *)at & 3u) == 3u ? 4u : 2u;
    __asm volatile("csrw mepc, %0" : : "r"(at));
}

#ifdef ESP32C6
/* The boot ROM has not run, or has left the watchdogs on. */
static void set_up(void)
{
    const uint32_t key = 0x50D83AA1u;
    for (uint32_t group = 0x60008000u; group <= 0x60009000u; group += 0x1000u) {
        REG(group + 0x64u) = key;
        REG(group + 0x48u) = 0;
        REG(group + 0x64u) = 0;
    }
    REG(0x600B1C18u) = key;
    REG(0x600B1C00u) = 0;
    REG(0x600B1C18u) = 0;
    REG(0x600B1C20u) = key;
    REG(0x600B1C1Cu) |= 1u << 18;
    REG(0x600B1C20u) = 0;
    REG(0x60096110u) &= ~(3u << 16); /* clocked by the crystal: a reset leaves what the last program chose */
    __asm volatile("csrw 0x7E0, %0\n csrw 0x7E1, %0" : : "r"(1u)); /* count cycles */
}
#else
static void set_up(void)
{
    REG(0x40048000) = 0xFABAA0u;                      /* the crystal */
    while (!(REG(0x40048004) >> 31)) { }
    REG(0x40023000) = 1u << 23;                       /* TIMER0 counts microseconds of the crystal's 12 MHz */
    while (!(REG(0x40020008) & 1u << 23)) { }
    REG(0x4010801C) = 12;
    REG(0x40108018) = 1;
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
#endif

int main(void)
{
    set_up();
    __asm volatile("csrw mtvec, %0" : : "r"(trap));
    uint32_t next = cycles(), n = 0;
    for (;;) {
        g_loops++;
        if (g_ask != g_answered) {
            const uint32_t ask = g_ask;
            if (ask == 1) __asm volatile("ebreak");
            if (ask == 2) __asm volatile(".half 0");
            if (ask == 3) (void)REG(BAD_ADDRESS);
            if (ask == 4) ((void (*)(void))0xF0000000u)();
            if (ask == 5) for (int i = 0; i < 10; i++) __asm volatile("ecall");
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
#ifndef ESP32C6
    __asm volatile("csrw mcountinhibit, zero");
#endif
    __asm volatile("csrw mie, zero\n la sp, __stack_top__\n mv ra, zero\n j start\n");
}
