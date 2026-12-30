/* Records its events with SEGGER SystemView: tasks, the tick, a timer interrupt of a known rate
 * and length, marks and messages. Keeps its own account of the timer, to check the debugger's. */
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#include "SEGGER_RTT.h"
#include "SEGGER_SYSVIEW.h"
#include "../../target/bmd_stream.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define SYST_CSR REG(0xE000E010u)
#define ICSR REG(0xE000ED04u)
#define VTOR REG(0xE000ED08u)
#define CYCCNT REG(0xE0001004u)
#define CTIMER0 0x4000C000u
#define SYSCON 0x40000000u
#define TIMER_IRQ 31

volatile uint32_t g_timer_hz = 500, g_timer_length = 480; /* rate, and how long the handler works, in cycles */
volatile uint32_t g_timer_count;
volatile uint32_t g_starts[256]; /* cycle count at the start of each, by g_timer_count */
volatile uint32_t g_event_cost, g_event_cost_max; /* cycles for one event */
volatile uint32_t g_flood; /* marks to record in one go, to overrun the buffer */
volatile uint32_t g_flooded;
/* Where the time stamps come from: the cycle counter, or as on a Cortex-M0+, which has none, SysTick and a
 * count of ticks, or that count alone. SysTick runs at 48 MHz here, 4,000 ticks a second. */
#define CLOCK_CYCLES 0
#define CLOCK_SYSTICK 1
#define CLOCK_TICKS 2
#ifndef CLOCK
#define CLOCK CLOCK_CYCLES
#endif
static volatile uint32_t s_ticks;
void SysTick_Handler(void);
#if CLOCK == CLOCK_CYCLES
#define Tick_Handler SysTick_Handler
#else
static void Tick_Handler(void) { s_ticks++; SysTick_Handler(); } /* before anything is recorded */
#endif
U32 SEGGER_SYSVIEW_X_GetTimestamp(void)
{
#if CLOCK == CLOCK_TICKS
    return s_ticks;
#else
    const uint32_t period = REG(0xE000E014u) + 1;
    uint32_t left = REG(0xE000E018u), ticks = s_ticks;
    if (ICSR & 1u << 26) { /* it has just begun anew, and the handler is still to come */
        left = REG(0xE000E018u);
        ticks++;
    }
    return ticks * period + (period - left);
#endif
}
extern const SEGGER_SYSVIEW_OS_API SYSVIEW_X_OS_TraceAPI;
static SemaphoreHandle_t s_every_tenth;
BMD_STREAM(counted, BMD_S32, 1, 500, 256, 1); /* a stream at the same time */

static void burn(uint32_t cycles) { const uint32_t from = CYCCNT; while (CYCCNT - from < cycles) ; }

static void Timer_IRQHandler(void)
{
    const uint32_t start = CYCCNT;
    BaseType_t woken = pdFALSE;
    SEGGER_SYSVIEW_RecordEnterISR();
    const uint32_t cost = CYCCNT - start;
    g_event_cost = cost;
    if (cost > g_event_cost_max) g_event_cost_max = cost;
    REG(CTIMER0) = 1; /* done with this one */
    REG(CTIMER0 + 0x78) = 12000000u / g_timer_hz - 1; /* for the next */
    const uint32_t n = g_timer_count;
    g_starts[n % 256] = start;
    g_timer_count = n + 1;
    const int32_t frame = (int32_t)n;
    bmd_write(&counted, &frame, 1);
    burn(g_timer_length);
    if (n % 10 == 9) xSemaphoreGiveFromISR(s_every_tenth, &woken);
    if (woken) SEGGER_SYSVIEW_RecordExitISRToScheduler();
    else SEGGER_SYSVIEW_RecordExitISR();
    portYIELD_FROM_ISR(woken);
}

static void waiter(void *p) { (void)p; for (;;) { xSemaphoreTake(s_every_tenth, portMAX_DELAY); burn(1200); } }
static void worker(void *p)
{
    TickType_t t = xTaskGetTickCount();
    (void)p;
    SEGGER_SYSVIEW_NameMarker(2, "filter");
    for (;;) {
        SEGGER_SYSVIEW_NameMarker(1, "sync");
        SEGGER_SYSVIEW_NameMarker(2, "filter");
        for (int i = 0; i < 10; i++) {
            SEGGER_SYSVIEW_MarkStart(2);
            burn(24000);
            SEGGER_SYSVIEW_MarkStop(2);
            vTaskDelayUntil(&t, 20);
        }
        SEGGER_SYSVIEW_Mark(1);
    }
}
static void talker(void *p)
{
    (void)p;
    for (int n = 0;; n++) {
        SEGGER_SYSVIEW_PrintfHost("pass %d of %u, 0x%04x", -n, 3u, 0xABu);
        if (n % 4 == 3) SEGGER_SYSVIEW_Warn("four more");
        const uint32_t flood = g_flood;
        g_flood = 0;
        for (uint32_t i = 0; i < flood; i++) SEGGER_SYSVIEW_Mark(3);
        g_flooded += flood;
        vTaskDelay(100);
    }
}
static void low(void *p) { (void)p; for (;;) { burn(36000); vTaskDelay(5); } }

static void describe(void)
{
    SEGGER_SYSVIEW_SendSysDesc("N=events,D=MCXN947,O=FreeRTOS,I#15=SysTick");
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__;
extern void (*const g_vectors[16 + TIMER_IRQ + 1])(void);

__attribute__((noreturn, used)) static void run(void)
{
    for (uint32_t *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    SYST_CSR = 0;
    ICSR = 1u << 25 | 1u << 27;
    VTOR = (uint32_t)g_vectors;
    REG(0xE000EDFCu) |= 1u << 24; /* the cycle counter, for the time stamps */
    REG(0xE0001000u) |= 1;
    SEGGER_SYSVIEW_Init(CLOCK == CLOCK_CYCLES ? configCPU_CLOCK_HZ : CLOCK == CLOCK_SYSTICK ? 48000000 : 4000, configCPU_CLOCK_HZ, &SYSVIEW_X_OS_TraceAPI, describe);
    SEGGER_SYSVIEW_SetRAMBase(0x20000000);

    bmd_init(&counted);
    s_every_tenth = xSemaphoreCreateBinary();
    xTaskCreate(waiter, "waiter", 256, NULL, 4, NULL);
    xTaskCreate(worker, "worker", 256, NULL, 3, NULL);
    xTaskCreate(talker, "talker", 256, NULL, 2, NULL);
    xTaskCreate(low, "low", 256, NULL, 1, NULL);

    REG(SYSCON + 0x224) = 1u << 26; /* clock and reset of CTIMER0, from the 12 MHz oscillator */
    REG(SYSCON + 0x144) = 1u << 26;
    REG(SYSCON + 0x26C) = 4;
    REG(SYSCON + 0x3D0) = 0;
    REG(CTIMER0 + 0x04) = 2;
    REG(CTIMER0 + 0x0C) = 0;
    REG(CTIMER0 + 0x18) = REG(CTIMER0 + 0x78) = 12000000u / g_timer_hz - 1;
    REG(CTIMER0 + 0x14) = 3u | 1u << 24; /* interrupt, start again, and take the next period from the shadow register */
    REG(CTIMER0) = 0xFF;
    ((volatile uint8_t *)0xE000E400u)[TIMER_IRQ] = 0x40;
    REG(0xE000E280u) = 1u << TIMER_IRQ;
    REG(0xE000E100u) = 1u << TIMER_IRQ;
    REG(CTIMER0 + 0x04) = 1;
    vTaskStartScheduler();
    for (;;) ;
}

void SVC_Handler(void);
void PendSV_Handler(void);
static void fault(void) { for (;;) ; }
__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    __asm volatile("cpsid i\n ldr r0, =__stack_top__\n msr msp, r0\n b %c0" ::"i"(run));
}

__attribute__((section(".vectors"), used, aligned(256))) void (*const g_vectors[16 + TIMER_IRQ + 1])(void) = {
    [0] = (void (*)(void))&__stack_top__, [1] = Reset_Handler, [2 ... 6] = fault, [11] = SVC_Handler, [12] = fault,
    [14] = PendSV_Handler, [15] = Tick_Handler, [16 + TIMER_IRQ] = Timer_IRQHandler};
