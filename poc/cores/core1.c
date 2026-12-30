/* The program for core 1, which has no FPU. Core 0 starts it: see core0.c. */
#include "cores.h"

volatile uint32_t g_beats;       /* 2 kHz */
volatile uint32_t g_squares;     /* the sum of i * i for i up to g_beats % 100 */
__attribute__((used)) volatile uint32_t g_which = 1;

void SysTick_Handler(void) { g_beats++; }

__attribute__((noinline)) uint32_t square(uint32_t i)
{
    return i * i;
}

__attribute__((noreturn)) void program(void)
{
    start_tick();
    for (;;) {
        const uint32_t n = g_beats % 100u;
        uint32_t sum = 0;
        for (uint32_t i = 1; i <= n; i++) {
            sum += square(i);
        }
        g_squares = sum;
    }
}
