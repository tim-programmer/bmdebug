/* What the low-power core of the chip runs, for the tests. Counts about every millisecond. With lp_sleep it does so once, and sleeps until
 * the timer wakes it 10 ms later, when it starts from the beginning. */
#include "ulp_lp_core_utils.h"
#include <stdint.h>

volatile uint32_t lp_counter, lp_crash, lp_sleep;
volatile int32_t lp_wave;

__attribute__((noinline)) void lp_step(uint32_t n)
{
    lp_counter = n;
}

__attribute__((noinline)) static int32_t triangle(uint32_t n)
{
    const int32_t phase = (int32_t)(n % 200);
    lp_step(n);
    return phase < 100 ? phase : 200 - phase;
}

int main(void)
{
    for (uint32_t n = lp_counter + 1;; n++) {
        lp_wave = triangle(n);
        if (lp_crash)
            __asm volatile(".balign 4\n .word 0");
        if (lp_sleep)
            return 0;
        ulp_lp_core_delay_us(1000);
    }
}
