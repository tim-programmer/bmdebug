/* Goes wrong on command, for testing what a debugger makes of it. Runs from SRAM. Write one
 * of enum fault to g_fault, after choosing how with the other variables. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define SYST_CSR REG(0xE000E010u)
#define SYST_RVR REG(0xE000E014u)
#define ICSR REG(0xE000ED04u)
#define VTOR REG(0xE000ED08u)
#define CCR REG(0xE000ED14u)
#define SHCSR REG(0xE000ED24u)
#define CFSR REG(0xE000ED28u)
#define HFSR REG(0xE000ED2Cu)
#define CPACR REG(0xE000ED88u)
#define MPU_CTRL REG(0xE000ED94u)
#define MPU_RNR REG(0xE000ED98u)
#define MPU_RBAR REG(0xE000ED9Cu)
#define MPU_RLAR REG(0xE000EDA0u)
#define MPU_MAIR0 REG(0xE000EDC0u)

enum fault {
    FAULT_NONE, FAULT_UNDEFINED, FAULT_DIVIDE, FAULT_UNALIGNED, FAULT_BUS_READ, FAULT_BUS_WRITE, FAULT_MPU,
    FAULT_JUMP, FAULT_NO_THUMB, FAULT_NO_FPU, FAULT_STACK, FAULT_BKPT
};
volatile enum fault g_fault;
volatile uint32_t g_separate;  /* 1: the classes of fault have their own handlers, 0: all are hard faults */
volatile uint32_t g_recover;   /* handlers skip the bad instruction and return */
volatile uint32_t g_in_handler; /* the hard fault handler goes wrong as well: lockup */
volatile uint32_t g_interrupt; /* in the tick instead of the main loop */
volatile uint32_t g_process;   /* the main loop is on the process stack, as tasks are */

volatile uint32_t g_ready, g_alive, g_ticks, g_handled, g_after, g_zero;
volatile float g_float = 1.5f;
static uint32_t s_guarded[16] __attribute__((aligned(32))) = {1};
static uint32_t s_process_stack[256] __attribute__((aligned(8)));

static __attribute__((noinline)) uint32_t overflow(uint32_t n)
{
    volatile uint32_t block[8];
    block[n & 7] = n;
    return overflow(n + 1) + block[0];
}

static __attribute__((noinline)) void go_wrong(enum fault f)
{
    volatile uint32_t local = 0x1234;
    switch (f) {
    case FAULT_UNDEFINED: __asm volatile("udf #0"); break;
    case FAULT_DIVIDE: g_after = local / g_zero; break;
    case FAULT_UNALIGNED: __asm volatile("ldrd r2, r3, [%0]" ::"r"((uint32_t)&local + 2) : "r2", "r3"); break;
    case FAULT_BUS_READ: local = REG(0x2F000010u); break;
    case FAULT_BUS_WRITE: REG(0x2F000020u) = local; break;
    case FAULT_MPU: ((volatile uint32_t *)s_guarded)[2] = local; break;
    case FAULT_JUMP: ((void (*)(void))0xF0000001u)(); break;
    case FAULT_NO_THUMB: __asm volatile("blx %0" ::"r"(0x20020100u) : "lr"); break;
    case FAULT_NO_FPU:
        CPACR &= ~(0xFu << 20);
        __asm volatile("dsb\n isb\n vadd.f32 s0, s0, s0");
        break;
    case FAULT_STACK: g_after = overflow(0); break;
    case FAULT_BKPT: __asm volatile("bkpt #7"); break;
    default: break;
    }
    g_after++;
}

static __attribute__((noinline)) void middle(enum fault f)
{
    volatile int depth = 2;
    g_float = g_float * 1.0f; /* so that the frame may hold floating-point registers */
    go_wrong(f);
    (void)depth;
}

static void maybe(void)
{
    const enum fault f = g_fault;
    if (f) {
        g_fault = FAULT_NONE;
        middle(f);
    }
}

__attribute__((used)) static void handle(uint32_t *frame)
{
    g_handled++;
    if (g_in_handler) __asm volatile("udf #1");
    if (g_recover) {
        const uint16_t first = *(uint16_t *)frame[6];
        frame[6] += (first >> 11) >= 0x1D ? 4 : 2;
        CFSR = CFSR;
        HFSR = HFSR;
        return;
    }
    for (;;) ;
}

#define HANDLER(name) \
    __attribute__((naked)) void name(void) \
    { __asm volatile("tst lr, #4\n ite eq\n mrseq r0, msp\n mrsne r0, psp\n b handle"); }
HANDLER(HardFault_Handler)
HANDLER(MemManage_Handler)
HANDLER(BusFault_Handler)
HANDLER(UsageFault_Handler)
HANDLER(SecureFault_Handler)
static void unexpected(void) { for (;;) ; }

void SysTick_Handler(void)
{
    g_ticks++;
    if (g_interrupt && g_ready) maybe();
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__, __stack_limit__;
extern void (*const g_vectors[16])(void);

__attribute__((noinline)) static void loop(void)
{
    g_ready = 1;
    for (;;) {
        g_alive++;
        if (!g_interrupt) maybe();
    }
}

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    SYST_CSR = 0;
    ICSR = 1u << 25 | 1u << 27;
    VTOR = (uint32_t)g_vectors;
    CPACR |= 0xFu << 20;
    CCR |= 1u << 4; /* trap division by zero */
    /* Memory protection: s_guarded can only be read. */
    MPU_MAIR0 = 0x44;
    MPU_RNR = 0;
    MPU_RBAR = (uint32_t)s_guarded | 3u << 1 | 1u;
    MPU_RLAR = ((uint32_t)s_guarded + 32u) | 1u;
    MPU_CTRL = 5;
    CFSR = 0xFFFFFFFFu;
    HFSR = 0xFFFFFFFFu;
    __asm volatile("dsb\n isb");
    SYST_RVR = 12000 - 1;
    SYST_CSR = 7;
    __asm volatile("cpsie i");
    while (!g_ready) { /* the debugger sets this once it has chosen */
    }
    if (g_separate) SHCSR |= 0xFu << 16;
    if (g_process) {
        __asm volatile("msr psp, %0\n msr psplim, %1\n msr control, %2\n isb"
                       ::"r"(s_process_stack + 256), "r"(s_process_stack), "r"(2u));
        loop();
    }
    loop();
    for (;;) ;
}

__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    __asm volatile("cpsid i\n movs r0, #0\n msr control, r0\n isb\n msr msplim, r0\n ldr r0, =__stack_top__\n msr msp, r0\n"
                   " ldr r0, =__stack_limit__\n msr msplim, r0\n b %c0" ::"i"(start));
}

__attribute__((section(".vectors"), used)) void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler, unexpected, HardFault_Handler, MemManage_Handler, BusFault_Handler,
    UsageFault_Handler, SecureFault_Handler, 0, 0, 0, unexpected, unexpected, 0, unexpected, SysTick_Handler};
