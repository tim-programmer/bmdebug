/* The application. Set g_crash to 1 to make it fail, which ends up in the bootloader. */
#include "shared.h"

struct { uint32_t depth; float level; } g_app = {3, 0.5f};
volatile uint32_t g_counter;
volatile uint32_t g_crash;
struct boot_info g_info __attribute__((section(".noinit")));
#ifdef OTHER
const char g_variant[] = "the other one";
#else
const char g_variant[] = "the usual one";
#endif

__attribute__((noinline)) static void store(volatile uint32_t *where, uint32_t value) { *where = value; }

__attribute__((noinline)) static void work(uint32_t step)
{
#ifdef OTHER
    step *= 2; /* so that the code differs near the start */
#endif
    if (g_crash)
        store((volatile uint32_t *)0xEFFFFFF0u, step); /* nothing is there */
    g_counter = g_counter + step;
}

int main(void)
{
    for (;;) {
        work(1);
        g_app.level = (float)(g_counter & 1023);
    }
}

/* Remembers that it went wrong, and starts over. */
__attribute__((used)) void Fault_Handler(void)
{
    g_info.crashes++;
    g_info.stay = 1;
    reset();
}

__attribute__((section(".vectors"), used)) const void *const g_vectors[16] = {
    &__stack_top__, Reset_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
};
