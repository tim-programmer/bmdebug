/* A program for both cores of an RP2040 or an RP2350, as one ELF, the way the Pico SDK makes them.
 *
 * Runs from SRAM, so loading it never touches flash. No SDK. The clock is the board's 12 MHz crystal. */
#include <stdint.h>

#define REG(a)       (*(volatile uint32_t *)(a))
#define SYST_CSR     REG(0xE000E010u)
#define SYST_RVR     REG(0xE000E014u)
#define SYST_CVR     REG(0xE000E018u)
#define SCB_VTOR     REG(0xE000ED08u)
#define NVIC_ICER    REG(0xE000E180u)
#define NVIC_ICPR    REG(0xE000E280u)
#ifdef RP2350
#define XOSC         0x40048000u
#define CLOCKS       0x40010000u
#define PSM          0x40018000u
#define PSM_PROC1    (1u << 24)
#else
#define XOSC         0x40024000u
#define CLOCKS       0x40008000u
#define PSM          0x40010000u
#define PSM_PROC1    (1u << 16)
#endif
#define XOSC_CTRL    REG(XOSC)
#define XOSC_STATUS  REG(XOSC + 4u)
#define CLK_REF_CTRL REG(CLOCKS + 0x30u)
#define CLK_REF_SEL  REG(CLOCKS + 0x38u)
#define CLK_SYS_CTRL REG(CLOCKS + 0x3Cu)
#define CLK_SYS_SEL  REG(CLOCKS + 0x44u)
#define SIO_CPUID    REG(0xD0000000u)
#define FIFO_ST      REG(0xD0000050u)
#define FIFO_WR      REG(0xD0000054u)
#define FIFO_RD      REG(0xD0000058u)
#define PSM_FRCE_OFF_SET REG(PSM + 0x2004u)
#define PSM_FRCE_OFF_CLR REG(PSM + 0x3004u)
#define PSM_FRCE_OFF REG(PSM + 4u)

#define CORE_HZ 12000000u

extern uint32_t __bss_start__, __bss_end__, __stack_top__, __stack1_top__;
extern void (*const g_vectors[])(void);

volatile uint32_t g_ticks;       /* 1 kHz, by core 0 */
volatile uint32_t g_beats;       /* 2 kHz, by core 1 */
volatile uint32_t g_squares;     /* the sum of i * i for i up to g_beats % 100 */
volatile uint32_t g_hold;        /* the host sets it to keep core 1 in reset for so many ms */

void SysTick_Handler(void)
{
    if (SIO_CPUID == 0) g_ticks++; else g_beats++;
}

void Fault_Handler(void)
{
    for (;;) { }
}

static void start_tick(uint32_t hz)
{
    SYST_RVR = CORE_HZ / hz - 1u;
    SYST_CVR = 0;
    SYST_CSR = 7u; /* core clock, interrupt, enable */
    __asm volatile("cpsie i");
}

__attribute__((noinline)) uint32_t square(uint32_t i)
{
    return i * i;
}

__attribute__((noreturn)) void core1(void)
{
    start_tick(2000);
    for (;;) {
        const uint32_t n = g_beats % 100u;
        uint32_t sum = 0;
        for (uint32_t i = 1; i <= n; i++) {
            sum += square(i);
        }
        g_squares = sum;
    }
}

/* It waits in the boot ROM for these words, and sends each of them back. */
static void start_core1(void)
{
    const uint32_t words[] = {0, 0, 1, (uint32_t)g_vectors, (uint32_t)&__stack1_top__, (uint32_t)core1};
    for (unsigned i = 0; i < 6;) {
        if (words[i] == 0) {
            while (FIFO_ST & 1u) (void)FIFO_RD;
            __asm volatile("sev");
        }
        while (!(FIFO_ST & 2u)) { }
        FIFO_WR = words[i];
        __asm volatile("sev");
        while (!(FIFO_ST & 1u)) __asm volatile("wfe");
        i = FIFO_RD == words[i] ? i + 1 : 0;
    }
}

static void stop_core1(void)
{
    PSM_FRCE_OFF_SET = PSM_PROC1;
    while (!(PSM_FRCE_OFF & PSM_PROC1)) { }
}

static void clock_12mhz(void)
{
    XOSC_CTRL = 0xFABAA0u;
    while (!(XOSC_STATUS & 1u << 31)) { }
    CLK_SYS_CTRL &= ~1u; /* clk_ref */
    while (!(CLK_SYS_SEL & 1u)) { }
    CLK_REF_CTRL = 2u;   /* the crystal */
    while (!(CLK_REF_SEL & 4u)) { }
}

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;
    NVIC_ICER = 0xFFFFFFFFu; /* drop anything the previous program left on */
    NVIC_ICPR = 0xFFFFFFFFu;
#ifdef RP2350
    REG(0xE000E184u) = 0xFFFFFFFFu;
    REG(0xE000E284u) = 0xFFFFFFFFu;
#endif
    SCB_VTOR = (uint32_t)g_vectors;
    __asm volatile("dsb\n isb");
#ifdef RP2350
    /* Core 1 only listens once both of these are set. The boot ROM does that, but does not run if a debugger starts this. */
    REG(0xE000ED88u) |= 3u << 14; /* access to coprocessor 7 */
    __asm volatile("dsb\n isb\n"
                   "mrc p7, #1, APSR_nzcv, c0, c0, #0\n"
                   "bmi 1f\n"
                   "mcrr p7, #8, %0, %0, c0\n"
                   "mcrr p7, #8, %0, %0, c1\n"
                   "sev\n"
                   "1:" : : "r"(0x5A17u) : "cc");
#endif
    clock_12mhz();
    start_tick(1000);
    stop_core1();
    PSM_FRCE_OFF_CLR = PSM_PROC1;
    start_core1();
    for (;;) {
        while (!g_hold) { }
        stop_core1();
        const uint32_t since = g_ticks;
        while (g_ticks - since < g_hold) { }
        g_hold = 0;
        PSM_FRCE_OFF_CLR = PSM_PROC1;
        start_core1();
    }
}

__attribute__((naked, noreturn)) void Reset_Handler(void)
{
    __asm volatile(
        "cpsid i\n"
        "movs r0, #0\n"
        "msr control, r0\n"
#ifdef RP2350
        "msr msplim, r0\n" /* the boot ROM leaves one behind */
#endif
        "isb\n"
        "ldr r0, =__stack_top__\n"
        "msr msp, r0\n"
        "ldr r0, =start\n"
        "bx r0\n");
}

__attribute__((section(".vectors"), used, aligned(256)))
void (*const g_vectors[48])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler, Fault_Handler, Fault_Handler,
    0, 0, 0, 0, 0, 0, 0, Fault_Handler, 0, 0, Fault_Handler, SysTick_Handler,
};
