/* An ordinary program of the Pico SDK for both cores, which runs from flash. */
#include "pico/multicore.h"
#include "pico/stdlib.h"

volatile uint32_t g_laps; /* 1 kHz, by core 0 */
volatile uint32_t g_beats; /* 2 kHz, by core 1 */
volatile uint32_t g_sum;

__attribute__((noinline)) uint32_t square(uint32_t i) { return i * i; }
__attribute__((noinline)) uint32_t beat(uint32_t i) { return i + 1; }

static void core1(void)
{
    for (;;) {
        g_beats = beat(g_beats);
        sleep_us(500);
    }
}

int main(void)
{
    multicore_launch_core1(core1);
    for (;;) {
        uint32_t sum = 0;
        for (uint32_t i = 1; i <= 10; i++)
            sum += square(i);
        g_sum = sum;
        g_laps++;
        sleep_ms(1);
    }
}
