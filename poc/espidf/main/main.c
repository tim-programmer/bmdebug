/* A program of ESP-IDF, with FreeRTOS tasks, for the tests. Build it with the environment of ESP-IDF:
 *   idf.py -C poc/espidf -B BUILD_FOLDER -D SDKCONFIG=BUILD_FOLDER/sdkconfig build */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdint.h>
#include <stdlib.h>

#if CONFIG_ULP_COPROC_ENABLED
#include "ulp_lp_core.h"
extern const uint8_t g_lp_start[] __asm("_binary_lp_part_bin_start"), g_lp_end[] __asm("_binary_lp_part_bin_end");
static void start_low_power_core(void)
{
    ulp_lp_core_cfg_t how = {.wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU | ULP_LP_CORE_WAKEUP_SOURCE_LP_TIMER, .lp_timer_sleep_duration_us = 10000};
    ESP_ERROR_CHECK(ulp_lp_core_load_binary(g_lp_start, g_lp_end - g_lp_start));
    ESP_ERROR_CHECK(ulp_lp_core_run(&how));
}
#else
static void start_low_power_core(void) { }
#endif

volatile uint32_t g_counter, g_slow, g_crash;
/* In flash, and large enough that programming it takes a while. */
const uint32_t g_table[16384] = {[0] = 0x12345678, [1 ... 16383] = 0x5A5A5A5A};

__attribute__((noinline)) void step(uint32_t n)
{
    g_counter = n;
}

static void fast(void *unused)
{
    (void)unused;
    TickType_t last = xTaskGetTickCount();
    for (uint32_t n = 1;; n++) {
        step(n);
        vTaskDelayUntil(&last, 1);
    }
}

static void slow(void *unused)
{
    (void)unused;
    for (;;) {
        g_slow += g_table[0] == 0x12345678;
        if (g_crash == 1)
            abort();
        if (g_crash == 2)
            __asm volatile(".balign 4\n .word 0");
        vTaskDelay(100);
    }
}

void app_main(void)
{
    start_low_power_core();
    xTaskCreate(fast, "fast", 2048, 0, 10, 0);
    xTaskCreate(slow, "slow", 2048, 0, 3, 0);
}
