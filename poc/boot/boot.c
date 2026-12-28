/* A small bootloader. It starts the application, unless that has crashed: then it stays here,
 * as real ones do to wait for an update. Set g_leave to 1 to try the application again. */
#include "shared.h"

volatile uint32_t g_counter; /* the application has one too, at another address or not */
volatile uint32_t g_leave;
volatile enum { STARTING, WAITING_FOR_UPDATE, LEAVING } g_state;
struct boot_info g_info __attribute__((section(".noinit")));

__attribute__((noinline)) static void wait_for_update(void)
{
    g_state = WAITING_FOR_UPDATE;
    while (!g_leave)
        g_counter = g_counter + 1;
}

__attribute__((noinline, noreturn)) static void start_application(void)
{
    g_state = LEAVING;
    const uint32_t *vectors = (const uint32_t *)APP;
#ifndef KEEP_VTOR /* some do not care */
    VTOR = APP;
#endif
    __asm volatile("msr msp, %0\n dsb\n isb\n bx %1" : : "r"(vectors[0]), "r"(vectors[1]));
    __builtin_unreachable();
}

int main(void)
{
    VTOR = 0x10000000;
    if (g_info.magic != MAGIC)
        g_info = (struct boot_info){.magic = MAGIC};
    g_info.starts++;
    if (g_info.stay)
        wait_for_update();
    g_info.stay = 0;
    start_application();
}

__attribute__((used)) void Fault_Handler(void) { for (;;) { } }

__attribute__((section(".vectors"), used)) const void *const g_vectors[16] = {
    &__stack_top__, Reset_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
};
