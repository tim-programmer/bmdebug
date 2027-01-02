/* A FreeRTOS program for testing the Tasks panel: one task in each state, and one for each
 * thing that a task can wait for. Runs from SRAM like the other test program. */
#include "FreeRTOS.h"
#include "event_groups.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"

#ifndef __riscv
#define SYST_CSR (*(volatile uint32_t *)0xE000E010u)
#define ICSR (*(volatile uint32_t *)0xE000ED04u)
#define VTOR (*(volatile uint32_t *)0xE000ED08u)
#else
#define REG(a) (*(volatile uint32_t *)(a))
#endif

QueueHandle_t g_commands;       /* always empty */
struct { QueueHandle_t full; } g_queues; /* always full */
SemaphoreHandle_t g_lock, g_signal;
EventGroupHandle_t g_events;
static StaticTask_t s_deep;
static StackType_t s_deep_stack[256];
static StaticQueue_t s_mailbox;
static uint8_t s_mailbox_data[4];

volatile uint32_t g_busy, g_created;
volatile uint32_t g_deep_free; /* bytes never used, by FreeRTOS's own count */

static void busy(void *p) { (void)p; for (;;) g_busy++; }
/* Cycles that these two had by FreeRTOS's own count, up to their latest start. */
volatile uint32_t g_worker_cycles, g_quick_cycles;
#ifndef MINIMAL
#define COUNT(to) (to) = ulTaskGetRunTimeCounter(NULL)
#else
#define COUNT(to) (void)0
#endif
static void burn(uint32_t n) { while (n--) __asm volatile("nop"); }
static void worker(void *p) { TickType_t t = xTaskGetTickCount(); (void)p; for (;;) { COUNT(g_worker_cycles); burn(9000); vTaskDelayUntil(&t, 10); } }
static void quick(void *p) { TickType_t t = xTaskGetTickCount(); (void)p; for (;;) { COUNT(g_quick_cycles); burn(200); vTaskDelayUntil(&t, 1); } }
static void sleeper(void *p) { (void)p; for (;;) vTaskDelay(5000); }
static void receiver(void *p) { char c; (void)p; for (;;) xQueueReceive(g_commands, &c, portMAX_DELAY); }
static void sender(void *p) { char c = 0; (void)p; for (;;) xQueueSend(g_queues.full, &c, 7000); }
static void mailbox(void *p) { (void)p; for (;;) xQueueReceive((QueueHandle_t)&s_mailbox, s_mailbox_data, 9000); }
static void signalled(void *p) { (void)p; for (;;) xSemaphoreTake(g_signal, portMAX_DELAY); }
static void notified(void *p) { (void)p; for (;;) ulTaskNotifyTake(pdTRUE, portMAX_DELAY); }
static void events(void *p) { (void)p; for (;;) xEventGroupWaitBits(g_events, 5, pdFALSE, pdTRUE, portMAX_DELAY); }

/* Waits a few calls deep, with a number in a register of the FPU. */
volatile float g_level = 2.5f;
static __attribute__((noinline)) float settle(float level, uint32_t rounds)
{
    float held = level * 3;
    for (uint32_t i = 0; i < rounds; i++) vTaskDelay(60000);
    return held + (float)rounds;
}
static __attribute__((noinline)) void adjust(uint32_t rounds) { g_level = settle(g_level, rounds) - 9; }
static void filter(void *p) { (void)p; for (;;) adjust(4); }

static void stopped(void *p) { (void)p; for (;;) vTaskSuspend(NULL); }

static void holder(void *p)
{
    (void)p;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    for (;;) vTaskSuspend(NULL);
}

static void wanter(void *p)
{
    (void)p;
    vTaskDelay(5); /* so that the holder has it first */
    for (;;) xSemaphoreTake(g_lock, portMAX_DELAY);
}

static __attribute__((noinline)) uint32_t sink(uint32_t n)
{
    volatile uint32_t block[16];
    for (int i = 0; i < 16; i++) block[i] = n;
    return n ? sink(n - 1) + block[3] : block[0];
}

static void deep(void *p)
{
    (void)p;
    for (uint32_t n = 0;; n = n < 6 ? n + 1 : n) {
        sink(n);
#ifndef MINIMAL
        g_deep_free = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
#endif
        vTaskDelay(300);
    }
}

static void brief(void *p) { (void)p; vTaskDelay(30); vTaskDelete(NULL); }
static void churn(void *p)
{
    (void)p;
    for (;;) {
        if (xTaskCreate(brief, "brief", 128, NULL, 3, NULL) == pdPASS) g_created++;
        vTaskDelay(50);
    }
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__;
#ifndef __riscv
extern void (*const g_vectors[16])(void);
static void set_up(void)
{
    SYST_CSR = 0; /* a tick left on by the previous program must not come before the kernel is ready */
    ICSR = 1u << 25 | 1u << 27;
    VTOR = (uint32_t)g_vectors;
}
#else
/* A RISC-V core of the RP2350, at the 12 MHz of its crystal. The RISC-V timer counts the same cycles. */
extern void freertos_risc_v_trap_handler(void);
static void set_up(void)
{
    REG(0x40048000) = 0xFABAA0u;
    while (!(REG(0x40048004) >> 31)) { }
    REG(0x4001003C) = 0;
    while (!(REG(0x40010044) & 1u)) { }
    REG(0x40010030) = 2;
    while (!(REG(0x40010038) & 4u)) { }
    REG(0xD00001A4) = 3;
    __asm volatile("csrw mcountinhibit, zero\n csrw mtvec, %0" : : "r"(freertos_risc_v_trap_handler));
}
#endif

__attribute__((noreturn, used)) static void run(void)
{
    for (uint32_t *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    set_up();
    g_commands = xQueueCreate(4, 1);
    g_queues.full = xQueueCreate(1, 1);
    char c = 0;
    xQueueSend(g_queues.full, &c, 0);
    g_lock = xSemaphoreCreateMutex();
    g_signal = xSemaphoreCreateBinary();
    g_events = xEventGroupCreate();
    xQueueCreateStatic(1, 4, s_mailbox_data, &s_mailbox);
    xTaskCreate(busy, "busy", 128, NULL, 0, NULL); /* shares its time with the idle task, which frees deleted ones */
    xTaskCreate(worker, "worker", 160, NULL, 1, NULL);
    xTaskCreate(quick, "quick", 160, NULL, 4, NULL);
    xTaskCreate(sleeper, "sleeper", 160, NULL, 3, NULL);
    xTaskCreate(receiver, "receiver", 160, NULL, 4, NULL);
    xTaskCreate(sender, "sender", 160, NULL, 3, NULL);
    xTaskCreate(mailbox, "mailbox", 160, NULL, 3, NULL);
    xTaskCreate(signalled, "signalled", 160, NULL, 3, NULL);
    xTaskCreate(notified, "notified", 160, NULL, 2, NULL);
    xTaskCreate(events, "events", 160, NULL, 2, NULL);
    xTaskCreate(filter, "filter", 160, NULL, 2, NULL);
    xTaskCreate(stopped, "stopped", 160, NULL, 2, NULL);
    xTaskCreate(holder, "holder", 160, NULL, 2, NULL);
    xTaskCreate(wanter, "wanter", 160, NULL, 5, NULL);
    xTaskCreate(churn, "churn", 160, NULL, 4, NULL);
    xTaskCreateStatic(deep, "deep", 256, NULL, 3, s_deep_stack, &s_deep);
    vTaskStartScheduler();
    for (;;) ;
}

#ifdef __riscv
__attribute__((naked, used, section(".first"))) void _start(void)
{
    __asm volatile("csrci mstatus, 8\n la sp, __stack_top__\n j run");
}
#else
void SVC_Handler(void);
void PendSV_Handler(void);
void SysTick_Handler(void);
static void fault(void) { for (;;) ; }
__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    __asm volatile("cpsid i\n ldr r0, =__stack_top__\n msr msp, r0\n b %c0" ::"i"(run));
}

__attribute__((section(".vectors"), used)) void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler, fault, fault, fault, fault, fault, 0, 0, 0, 0,
    SVC_Handler, fault, 0, PendSV_Handler, SysTick_Handler};
#endif
