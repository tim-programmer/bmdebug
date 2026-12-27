/* Live-variable test target for the FRDM-MCXN947, core 0.
 *
 * Runs entirely from SRAM, so loading it never touches flash. No SDK. It selects
 * the 48 MHz FRO itself, because the clock left after reset depends on how far the
 * boot ROM got (12 MHz was measured after a debugger reset-and-halt).
 *
 * Every SysTick (TICK_HZ) the ISR increments g_counter, then sets g_sine to
 * sin(2*pi * (g_counter % SINE_TICKS) / SINE_TICKS). The host can therefore
 * check one variable against the other as well as against the cycle counter.
 */
#include <math.h>
#include <stdint.h>

#define CORE_HZ    48000000u
#define TICK_HZ    10000u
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
    uint64_t wide;                /* cannot be read in one go */
} motor_t;

volatile motor_t g_motor = {.gains = {1.5f, 0.25f}};
volatile point_t g_points[4];     /* x = index, y = g_counter % 100 + index */
volatile float g_history[256];    /* the last 256 values of g_sine */
volatile uint8_t g_grid[2][3];    /* row * 10 + column */

extern uint32_t __bss_start__, __bss_end__, __stack_top__, __stack_limit__;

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
    g_motor.wide = n;
    for (int i = 0; i < 4; i++) {
        g_points[i].x = (int16_t)i;
        g_points[i].y = (int16_t)((int)(n % 100u) + i);
    }
}

/* Distinct loop so a crash is obvious in a debugger. */
void Fault_Handler(void)
{
    for (;;) { }
}

extern void (*const g_vectors[])(void);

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

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;

    for (int i = 0; i < 16; i++) { /* drop anything the previous program left on */
        NVIC_ICER[i] = 0xFFFFFFFFu;
        NVIC_ICPR[i] = 0xFFFFFFFFu;
    }
    SCB_VTOR = (uint32_t)g_vectors;
    SCB_CPACR |= 0xFu << 20; /* FPU on */
    __asm volatile("dsb\n isb");

    clock_48mhz();
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 3; c++) g_grid[r][c] = (uint8_t)(r * 10 + c);

    DEMCR |= 1u << 24;   /* TRCENA */
    DWT_CTRL |= 1u;      /* free-running cycle counter */

    SYST_RVR = CORE_HZ / TICK_HZ - 1u;
    SYST_CVR = 0;
    SYST_CSR = 7u;       /* core clock, interrupt, enable */
    __asm volatile("cpsie i");

    for (;;) __asm volatile("nop"); /* no wfi: keep the clocks steady */
}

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
        "b %c0\n" : : "i"(start));
}

__attribute__((section(".vectors"), used, aligned(128)))
void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler,
    Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
    0, 0, 0, Fault_Handler, Fault_Handler, 0, Fault_Handler, SysTick_Handler,
};
