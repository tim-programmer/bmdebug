/* Records its events with SEGGER SystemView on a Cortex-M0+, which has no cycle counter: the time stamps come from
 * SysTick, as docs/events.md says. The chip's microsecond timer keeps an account of its own, to check the debugger's.
 * Runs from SRAM on core 0; core 1 stays in the boot ROM. */
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#include "SEGGER_SYSVIEW.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define RESETS_CLR   REG(0x4000C000u + 0x3000u)
#define RESET_DONE   REG(0x4000C008u)
#define PLL_SYS      0x40028000u
#define TIMER        0x40054000u
#define MICROS       REG(TIMER + 0x28)

volatile uint32_t g_timer_us = 2000, g_timer_length = 40; /* time from one to the next, which varies, and in the handler, in us */
volatile uint32_t g_timer_count;
volatile uint32_t g_starts[1024], g_lengths[1024]; /* by g_timer_count, in us */
volatile uint32_t g_fast_us, g_fast_length = 30; /* a second interrupt, for more load; 0: none */
volatile uint32_t g_fast_count;
unsigned int SystemCoreClock = configCPU_CLOCK_HZ; /* for SEGGER's file */
extern const SEGGER_SYSVIEW_OS_API SYSVIEW_X_OS_TraceAPI;
static SemaphoreHandle_t s_every_tenth;
static uint32_t s_next, s_next_fast;

static void burn(uint32_t us) { const uint32_t from = MICROS; while (MICROS - from < us) ; }

static void next(uint32_t alarm, uint32_t *at, uint32_t after)
{
    *at += after;
    if ((int32_t)(*at - MICROS) < 5) *at = MICROS + 5; /* or it would come after an hour */
    REG(TIMER + 0x10 + 4 * alarm) = *at;
}

static void Timer_IRQHandler(void)
{
    const uint32_t start = MICROS, n = g_timer_count;
    BaseType_t woken = pdFALSE;
    SEGGER_SYSVIEW_RecordEnterISR();
    REG(TIMER + 0x34) = 1;
    next(0, &s_next, g_timer_us + n * 7919 % 97);
    g_starts[n % 1024] = start;
    burn(g_timer_length + n % 7 * 5);
    if (n % 10 == 9) xSemaphoreGiveFromISR(s_every_tenth, &woken);
    g_lengths[n % 1024] = MICROS - start;
    g_timer_count = n + 1;
    if (woken) SEGGER_SYSVIEW_RecordExitISRToScheduler();
    else SEGGER_SYSVIEW_RecordExitISR();
    portYIELD_FROM_ISR(woken);
}

static void Fast_IRQHandler(void)
{
    SEGGER_SYSVIEW_RecordEnterISR();
    REG(TIMER + 0x34) = 2;
    next(1, &s_next_fast, g_fast_us ? g_fast_us : 10000);
    g_fast_count++;
    burn(g_fast_length);
    SEGGER_SYSVIEW_RecordExitISR();
}

void SysTick_Handler(void);
static void Tick_Handler(void) { SEGGER_SYSVIEW_TickCnt++; SysTick_Handler(); } /* before anything is recorded */

static void waiter(void *p) { (void)p; for (;;) { xSemaphoreTake(s_every_tenth, portMAX_DELAY); burn(100); } }
static void worker(void *p)
{
    (void)p;
    for (;;) {
        SEGGER_SYSVIEW_NameMarker(2, "filter");
        SEGGER_SYSVIEW_MarkStart(2);
        burn(2000);
        SEGGER_SYSVIEW_MarkStop(2);
        vTaskDelay(10);
    }
}
static void low(void *p) { (void)p; for (;;) { burn(3000); vTaskDelay(5); } }

static void describe(void) { SEGGER_SYSVIEW_SendSysDesc("N=events,D=RP2040,O=FreeRTOS,I#15=SysTick"); }

static void clocks(void)
{
    REG(0x40024000u) = 0xFABAA0u; /* the 12 MHz crystal */
    while (!(REG(0x40024004u) & 1u << 31)) { }
    REG(0x4000803Cu) &= ~1u; /* clk_sys from clk_ref */
    while (!(REG(0x40008044u) & 1u)) { }
    REG(0x40008030u) = 2u; /* and that from the crystal */
    while (!(REG(0x40008038u) & 4u)) { }
    RESETS_CLR = 1u << 12 | 1u << 21; /* the PLL and the timer */
    while ((RESET_DONE & (1u << 12 | 1u << 21)) != (1u << 12 | 1u << 21)) { }
    REG(PLL_SYS) = 1;
    REG(PLL_SYS + 8) = 64; /* 768 MHz */
    REG(PLL_SYS + 4) = 1u << 3;
    while (!(REG(PLL_SYS) & 1u << 31)) { }
    REG(PLL_SYS + 12) = 4u << 16 | 4u << 12; /* / 4 / 4 */
    REG(PLL_SYS + 4) = 0;
    REG(0x4000803Cu) = 0;
    REG(0x4000803Cu) = 1u;
    while (!(REG(0x40008044u) & 2u)) { }
    REG(0x4005802Cu) = 1u << 9 | 12; /* 1 MHz for the timer */
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__;
extern void (*const g_vectors[48])(void);

__attribute__((noreturn, used)) static void run(void)
{
    for (uint32_t *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    REG(0xE000E010u) = 0; /* what an earlier program left on */
    REG(0xE000E180u) = REG(0xE000E280u) = 0xFFFFFFFFu;
    REG(0xE000ED04u) = 1u << 25 | 1u << 27;
    REG(0xE000ED08u) = (uint32_t)g_vectors;
    clocks();
    SEGGER_SYSVIEW_Init(configCPU_CLOCK_HZ, configCPU_CLOCK_HZ, &SYSVIEW_X_OS_TraceAPI, describe);
    SEGGER_SYSVIEW_SetRAMBase(0x20000000);
    s_every_tenth = xSemaphoreCreateBinary();
    xTaskCreate(waiter, "waiter", 256, NULL, 4, NULL);
    xTaskCreate(worker, "worker", 256, NULL, 3, NULL);
    xTaskCreate(low, "low", 256, NULL, 1, NULL);
    REG(TIMER + 0x20) = REG(TIMER + 0x34) = 0xF;
    REG(TIMER + 0x38) = 3;
    s_next = s_next_fast = MICROS + 5000;
    REG(TIMER + 0x10) = REG(TIMER + 0x14) = s_next;
    REG(0xE000E400u) = 0x4000; /* the first above the second, and both above the tick */
    REG(0xE000E100u) = 3;
    vTaskStartScheduler();
    for (;;) ;
}

void SVC_Handler(void);
void PendSV_Handler(void);
static void fault(void) { for (;;) ; }
__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    __asm volatile("cpsid i\n movs r0, #0\n msr control, r0\n isb\n ldr r0, =__stack_top__\n msr msp, r0\n ldr r0, =run\n bx r0\n");
}

__attribute__((section(".vectors"), used, aligned(256))) void (*const g_vectors[48])(void) = {
    [0] = (void (*)(void))&__stack_top__, [1] = Reset_Handler, [2] = fault, [3] = fault, [11] = SVC_Handler,
    [14] = PendSV_Handler, [15] = Tick_Handler, [16] = Timer_IRQHandler, [17] = Fast_IRQHandler};
