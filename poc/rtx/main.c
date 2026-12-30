/* A CMSIS-RTOS2 program with RTX5 for testing the Tasks panel: a thread in each state, and one for
 * each thing that a thread can wait for. Runs from SRAM like the other test programs, at the
 * 12 MHz that the core has after a debugger's reset. */
#include "cmsis_os2.h"
#include "rtx_os.h"
#include "device.h"

uint32_t SystemCoreClock = 12000000;

osMessageQueueId_t g_commands, g_full; /* always empty, always full */
osSemaphoreId_t g_signal;
osMutexId_t g_lock;
osEventFlagsId_t g_events;
osMemoryPoolId_t g_blocks;
osThreadId_t g_long;

volatile uint32_t g_worked, g_ticks, g_created, g_deep_free;

static void burn(uint32_t n) { while (n--) __NOP(); }
static void worker(void *p) { (void)p; for (;;) { burn(9000); g_worked++; osDelay(10); } }
static void quick(void *p) { (void)p; for (;;) { burn(200); g_ticks++; osDelay(1); } }
static void sleeper(void *p) { (void)p; for (;;) osDelay(5000); }
static void receiver(void *p) { uint32_t m; (void)p; for (;;) osMessageQueueGet(g_commands, &m, NULL, osWaitForever); }
static void sender(void *p) { uint32_t m = 0; (void)p; for (;;) osMessageQueuePut(g_full, &m, 0, 7000); }
static void signalled(void *p) { (void)p; for (;;) osSemaphoreAcquire(g_signal, osWaitForever); }
static void signalled2(void *p) { (void)p; for (;; g_created++) osSemaphoreAcquire(g_signal, osWaitForever); }
static void events(void *p) { (void)p; for (;;) osEventFlagsWait(g_events, 5, osFlagsWaitAll, osWaitForever); }
static void flags(void *p) { (void)p; for (;;) osThreadFlagsWait(6, osFlagsWaitAny, osWaitForever); }
static void blocked(void *p) { (void)p; for (;;) osMemoryPoolAlloc(g_blocks, osWaitForever); }
static void joiner(void *p) { (void)p; for (;;) osThreadJoin(g_long); }
static void joined(void *p) { (void)p; for (;;) osDelay(8000); }
static void stopped(void *p) { (void)p; for (;;) osThreadSuspend(osThreadGetId()); }
static void holder(void *p) { (void)p; osMutexAcquire(g_lock, osWaitForever); for (;;) osThreadSuspend(osThreadGetId()); }
static void wanter(void *p) { (void)p; osDelay(5); for (;;) osMutexAcquire(g_lock, osWaitForever); }

/* Waits a few calls deep, with a number in a register of the FPU. */
volatile float g_level = 2.5f;
static __attribute__((noinline)) float settle(float level, uint32_t rounds)
{
    float held = level * 3;
    for (uint32_t i = 0; i < rounds; i++) osDelay(60000);
    return held + (float)rounds;
}
static __attribute__((noinline)) void adjust(uint32_t rounds) { g_level = settle(g_level, rounds) - 9; }
static void filter(void *p) { (void)p; for (;;) adjust(4); }

/* Uses more of its stack bit by bit, and asks how much of it was never used. */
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
        g_deep_free = osThreadGetStackSpace(osThreadGetId());
        osDelay(300);
    }
}

static void brief(void *p) { (void)p; osDelay(30); }
static void churn(void *p)
{
    static const osThreadAttr_t attr = {.name = "brief", .stack_size = 512};
    (void)p;
    for (;;) {
        if (osThreadNew(brief, NULL, &attr)) g_created++;
        osDelay(50);
    }
}

static const struct { const char *name; osThreadFunc_t run; osPriority_t priority; } kThreads[] = {
    {"worker", worker, osPriorityLow}, {"quick", quick, osPriorityHigh}, {"sleeper", sleeper, osPriorityNormal},
    {"receiver", receiver, osPriorityHigh}, {"sender", sender, osPriorityNormal}, {"signalled", signalled, osPriorityNormal},
    {"signalled2", signalled2, osPriorityNormal}, {"events", events, osPriorityNormal}, {"flags", flags, osPriorityNormal},
    {"blocked", blocked, osPriorityNormal}, {"stopped", stopped, osPriorityNormal}, {"holder", holder, osPriorityBelowNormal},
    {"wanter", wanter, osPriorityRealtime}, {"filter", filter, osPriorityNormal}, {"churn", churn, osPriorityAboveNormal},
};

__attribute__((noreturn)) static void start(void)
{
    static const osMessageQueueAttr_t commands = {.name = "commands"}, full = {.name = "full"};
    static const osSemaphoreAttr_t signal = {.name = "signal"};
    static const osMutexAttr_t lock = {.name = "lock", .attr_bits = osMutexPrioInherit};
    static const osEventFlagsAttr_t events_attr = {.name = "events"};
    static const osMemoryPoolAttr_t blocks = {.name = "blocks"};
    uint32_t zero = 0;
    osKernelInitialize();
    g_commands = osMessageQueueNew(4, 4, &commands);
    g_full = osMessageQueueNew(1, 4, &full);
    osMessageQueuePut(g_full, &zero, 0, 0);
    g_signal = osSemaphoreNew(1, 0, &signal);
    g_lock = osMutexNew(&lock);
    g_events = osEventFlagsNew(&events_attr);
    g_blocks = osMemoryPoolNew(1, 16, &blocks);
    osMemoryPoolAlloc(g_blocks, 0);
    for (unsigned i = 0; i < sizeof kThreads / sizeof *kThreads; i++)
        osThreadNew(kThreads[i].run, NULL, &(osThreadAttr_t){.name = kThreads[i].name, .stack_size = 640, .priority = kThreads[i].priority});
    osThreadNew(deep, NULL, &(osThreadAttr_t){.name = "deep", .stack_size = 1024});
    g_long = osThreadNew(joined, NULL, &(osThreadAttr_t){.name = "joined", .stack_size = 512, .attr_bits = osThreadJoinable});
    osThreadNew(joiner, NULL, &(osThreadAttr_t){.name = "joiner", .stack_size = 512});
    osKernelStart();
    for (;;) { }
}

extern uint32_t __bss_start__, __bss_end__, __stack_top__;
extern void (*const g_vectors[16])(void);
__attribute__((noreturn, used)) static void run(void)
{
    for (uint32_t *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    SysTick->CTRL = 0; /* a tick left on by the previous program must not come before the kernel is ready */
    SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk | SCB_ICSR_PENDSVCLR_Msk;
    SCB->VTOR = (uint32_t)g_vectors;
    SCB->CPACR |= 0xFu << 20;
    __DSB();
    __ISB();
    __enable_irq();
    start();
}

void SVC_Handler(void);
void PendSV_Handler(void);
void SysTick_Handler(void);
static void fault(void) { for (;;) { } }
__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    /* The chip's boot ROM leaves a limit for its own stack behind. */
    __asm volatile("cpsid i\n movs r0, #0\n msr msplim, r0\n msr control, r0\n isb\n ldr r0, =__stack_top__\n msr msp, r0\n b %c0" ::"i"(run));
}

__attribute__((section(".vectors"), used)) void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler, fault, fault, fault, fault, fault, 0, 0, 0, 0,
    SVC_Handler, fault, 0, PendSV_Handler, SysTick_Handler};
