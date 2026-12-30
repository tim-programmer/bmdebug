#include "cores.h"

#define SYST_CSR  REG(0xE000E010u)
#define SYST_RVR  REG(0xE000E014u)
#define SYST_CVR  REG(0xE000E018u)
#define SCB_VTOR  REG(0xE000ED08u)
#define NVIC_ICER ((volatile uint32_t *)0xE000E180u)
#define NVIC_ICPR ((volatile uint32_t *)0xE000E280u)

#ifdef IN_FLASH
extern uint32_t __data_start__, __data_end__, __data_load__, __core1_start__, __core1_end__, __core1_load__;
#endif
extern uint32_t __bss_start__, __bss_end__, __stack_top__, __stack_limit__;
extern void (*const g_vectors[])(void);
void SysTick_Handler(void);

void Fault_Handler(void)
{
    for (;;) { }
}

void start_tick(void)
{
    SYST_RVR = 48000000u / TICK_HZ - 1u;
    SYST_CVR = 0;
    SYST_CSR = 7u; /* core clock, interrupt, enable */
    __asm volatile("cpsie i");
}

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;
#ifdef IN_FLASH
    const uint32_t *from = &__data_load__;
    for (uint32_t *p = &__data_start__; p < &__data_end__; p++) *p = *from++;
    from = &__core1_load__;
    for (uint32_t *p = &__core1_start__; p < &__core1_end__; p++) *p = *from++;
#endif
    for (int i = 0; i < 16; i++) { /* drop anything the previous program left on */
        NVIC_ICER[i] = 0xFFFFFFFFu;
        NVIC_ICPR[i] = 0xFFFFFFFFu;
    }
    SCB_VTOR = (uint32_t)g_vectors;
    __asm volatile("dsb\n isb");
    program();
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
        "b start\n");
}

__attribute__((section(".vectors"), used, aligned(128)))
void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler,
    Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
    0, 0, 0, Fault_Handler, Fault_Handler, 0, Fault_Handler, SysTick_Handler,
};
