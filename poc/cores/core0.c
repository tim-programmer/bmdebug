/* Two programs for the FRDM-MCXN947, one for each core. This is the one for core 0. It starts
 * core 1, whose program it carries along, as a real one would.
 *
 * Runs from SRAM, so loading it never touches flash. No SDK. */
#include "cores.h"

#define SCG_CSR     REG(0x40044010u)
#define SCG_RCCR    REG(0x40044014u)
#define SCG_FIRCCSR REG(0x40044300u)
#define SCG_FIRCCFG REG(0x40044308u)
#define CPUCTRL     REG(0x40000800u)
#define CPBOOT      REG(0x40000804u)
#define CPU_KEY     0xC0C40000u /* writes without it are ignored */
#define CPU1_CLOCK  0x08u
#define CPU1_RESET  0x20u

extern const uint32_t g_core1[]; /* its program, linked to run right where it is loaded */

volatile uint32_t g_ticks;       /* 1 kHz */
__attribute__((used)) volatile uint32_t g_hold; /* the host sets it to stop core 1 for so many ms */

void SysTick_Handler(void) { g_ticks++; }

static void select_clock(uint32_t source)
{
    SCG_RCCR = source << 24;
    while (((SCG_CSR >> 24) & 0xFu) != source) { }
}

static void clock_48mhz(void)
{
    select_clock(2);                 /* SIRC 12 MHz while FIRC is reconfigured */
    SCG_FIRCCSR &= ~(1u << 23);      /* unlock */
    SCG_FIRCCSR &= ~1u;              /* FIRC off */
    SCG_FIRCCFG = 0;                 /* 48 MHz range */
    SCG_FIRCCSR |= 1u;
    while (!(SCG_FIRCCSR & (1u << 24))) { } /* FIRCVLD */
    select_clock(3);                 /* FIRC */
}

static void stop_core1(void) { CPUCTRL = CPU_KEY | CPU1_CLOCK | CPU1_RESET; }

static void start_core1(void)
{
    stop_core1();
    CPBOOT = (uint32_t)g_core1;
    __asm volatile("dsb");
    CPUCTRL = CPU_KEY | CPU1_CLOCK;
}

__attribute__((noreturn)) void program(void)
{
    clock_48mhz();
    start_tick();
    start_core1();
    for (;;) {
        while (!g_hold) { }
        stop_core1();
        const uint32_t since = g_ticks;
        while (g_ticks - since < g_hold) { }
        g_hold = 0;
        start_core1();
    }
}
