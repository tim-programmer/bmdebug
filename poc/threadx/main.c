/* A ThreadX program for testing the Tasks panel: a thread in each state, and one for each thing
 * that a thread can wait for. Runs from SRAM like the other test programs, at the 12 MHz that
 * the core has after a debugger's reset. */
#include "tx_api.h"

#define SYST ((volatile ULONG *)0xE000E010u)
#define ICSR (*(volatile ULONG *)0xE000ED04u)
#define VTOR (*(volatile ULONG *)0xE000ED08u)
#define SHPR ((volatile ULONG *)0xE000ED18u)
#define CPACR (*(volatile ULONG *)0xE000ED88u)

TX_QUEUE g_commands, g_full; /* always empty, always full */
TX_SEMAPHORE g_signal;
TX_MUTEX g_lock;
TX_EVENT_FLAGS_GROUP g_events;
TX_BYTE_POOL g_heap;
TX_BLOCK_POOL g_blocks;
static ULONG s_commands[4], s_full[1], s_heap[32], s_blocks[8];

volatile ULONG g_worked, g_ticks, g_created, g_deep_free;

static void burn(ULONG n) { while (n--) __asm volatile("nop"); }
static void worker(ULONG p) { (void)p; for (;;) { burn(9000); g_worked++; tx_thread_sleep(10); } }
static void quick(ULONG p) { (void)p; for (;;) { burn(200); g_ticks++; tx_thread_sleep(1); } }
static void sleeper(ULONG p) { (void)p; for (;;) tx_thread_sleep(5000); }
static void receiver(ULONG p) { ULONG m; (void)p; for (;;) tx_queue_receive(&g_commands, &m, TX_WAIT_FOREVER); }
static void sender(ULONG p) { ULONG m = 0; (void)p; for (;;) tx_queue_send(&g_full, &m, 7000); }
static void signalled(ULONG p) { (void)p; for (;;) tx_semaphore_get(&g_signal, TX_WAIT_FOREVER); }
static void events(ULONG p) { ULONG f; (void)p; for (;;) tx_event_flags_get(&g_events, 5, TX_AND, &f, TX_WAIT_FOREVER); }
static void hungry(ULONG p) { void *m; (void)p; for (;;) tx_byte_allocate(&g_heap, &m, 100, TX_WAIT_FOREVER); }
static void blocked(ULONG p) { void *m; (void)p; for (;;) tx_block_allocate(&g_blocks, &m, TX_WAIT_FOREVER); }
static void stopped(ULONG p) { (void)p; for (;;) tx_thread_suspend(tx_thread_identify()); }
static void finished(ULONG p) { (void)p; }
static void holder(ULONG p) { (void)p; tx_mutex_get(&g_lock, TX_WAIT_FOREVER); for (;;) tx_thread_suspend(tx_thread_identify()); }
static void wanter(ULONG p) { (void)p; tx_thread_sleep(5); for (;;) tx_mutex_get(&g_lock, TX_WAIT_FOREVER); }

/* Waits a few calls deep, with a number in a register of the FPU. */
volatile float g_level = 2.5f;
static __attribute__((noinline)) float settle(float level, ULONG rounds)
{
    float held = level * 3;
    for (ULONG i = 0; i < rounds; i++) tx_thread_sleep(60000);
    return held + (float)rounds;
}
static __attribute__((noinline)) void adjust(ULONG rounds) { g_level = settle(g_level, rounds) - 9; }
static void filter(ULONG p) { (void)p; for (;;) adjust(4); }

/* Uses more of its stack bit by bit, and counts how much of it was never used. */
static TX_THREAD s_deep;
static __attribute__((noinline)) ULONG sink(ULONG n)
{
    volatile ULONG block[16];
    for (int i = 0; i < 16; i++) block[i] = n;
    return n ? sink(n - 1) + block[3] : block[0];
}
static void deep(ULONG p)
{
    (void)p;
    for (ULONG n = 0;; n = n < 6 ? n + 1 : n) {
        sink(n);
        const ULONG *w = s_deep.tx_thread_stack_start;
        while (*w == 0xEFEFEFEFu) w++;
        g_deep_free = (ULONG)w - (ULONG)s_deep.tx_thread_stack_start;
        tx_thread_sleep(300);
    }
}

static TX_THREAD s_brief;
static ULONG s_brief_stack[128];
static void brief(ULONG p) { (void)p; tx_thread_sleep(30); }
static void churn(ULONG p)
{
    (void)p;
    for (;;) {
        if (tx_thread_create(&s_brief, "brief", brief, 0, s_brief_stack, sizeof s_brief_stack, 8, 8, TX_NO_TIME_SLICE, TX_AUTO_START) == TX_SUCCESS) g_created++;
        tx_thread_sleep(50);
        tx_thread_terminate(&s_brief);
        tx_thread_delete(&s_brief);
        tx_thread_sleep(20);
    }
}

static const struct { char *name; void (*run)(ULONG); UINT priority; } kThreads[] = {
    {"worker", worker, 20}, {"quick", quick, 4}, {"sleeper", sleeper, 8}, {"receiver", receiver, 4}, {"sender", sender, 8},
    {"signalled", signalled, 8}, {"events", events, 12}, {"hungry", hungry, 12}, {"blocked", blocked, 12}, {"stopped", stopped, 12},
    {"finished", finished, 12}, {"holder", holder, 12}, {"wanter", wanter, 3}, {"filter", filter, 12}, {"churn", churn, 6},
};
#define THREADS (sizeof kThreads / sizeof *kThreads)
static TX_THREAD s_threads[THREADS];
static ULONG s_stacks[THREADS][160], s_deep_stack[256];

void tx_application_define(void *unused)
{
    void *m;
    ULONG zero = 0;
    (void)unused;
    tx_queue_create(&g_commands, "commands", TX_1_ULONG, s_commands, sizeof s_commands);
    tx_queue_create(&g_full, "full", TX_1_ULONG, s_full, sizeof s_full);
    tx_queue_send(&g_full, &zero, TX_NO_WAIT);
    tx_semaphore_create(&g_signal, "signal", 0);
    tx_mutex_create(&g_lock, "lock", TX_INHERIT);
    tx_event_flags_create(&g_events, "events");
    tx_byte_pool_create(&g_heap, "heap", s_heap, sizeof s_heap);
    tx_byte_allocate(&g_heap, &m, 60, TX_NO_WAIT);
    tx_block_pool_create(&g_blocks, "blocks", 16, s_blocks, sizeof s_blocks);
    while (tx_block_allocate(&g_blocks, &m, TX_NO_WAIT) == TX_SUCCESS) { }
    for (UINT i = 0; i < THREADS; i++)
        tx_thread_create(&s_threads[i], kThreads[i].name, kThreads[i].run, 0, s_stacks[i], sizeof s_stacks[i],
                         kThreads[i].priority, kThreads[i].priority, TX_NO_TIME_SLICE, TX_AUTO_START);
    tx_thread_create(&s_deep, "deep", deep, 0, s_deep_stack, sizeof s_deep_stack, 8, 8, TX_NO_TIME_SLICE, TX_AUTO_START);
}

extern VOID *_tx_initialize_unused_memory;
void _tx_initialize_low_level(void)
{
    __asm volatile("cpsid i");
    SHPR[1] = 0xFF000000u; /* SVCall */
    SHPR[2] = 0x40FF0000u; /* SysTick above PendSV, which is where the kernel idles */
    SYST[1] = 12000u - 1u;
    SYST[2] = 0;
    SYST[0] = 7;
}

extern ULONG __bss_start__, __bss_end__, __stack_top__;
extern void (*const g_vectors[16])(void);
__attribute__((noreturn, used)) static void run(void)
{
    for (ULONG *b = &__bss_start__; b < &__bss_end__; b++) *b = 0;
    SYST[0] = 0; /* a tick left on by the previous program must not come before the kernel is ready */
    ICSR = 1u << 25 | 1u << 27;
    VTOR = (ULONG)g_vectors;
    CPACR |= 0xFu << 20;
    __asm volatile("dsb\n isb");
    tx_kernel_enter();
    for (;;) { }
}

void PendSV_Handler(void);
void _tx_timer_interrupt(void);
void SysTick_Handler(void) { _tx_timer_interrupt(); }
static void fault(void) { for (;;) { } }
__attribute__((naked, noreturn, used)) void Reset_Handler(void)
{
    /* The chip's boot ROM leaves a limit for its own stack behind. */
    __asm volatile("cpsid i\n movs r0, #0\n msr msplim, r0\n ldr r0, =__stack_top__\n msr msp, r0\n b %c0" ::"i"(run));
}

__attribute__((section(".vectors"), used)) void (*const g_vectors[16])(void) = {
    (void (*)(void))&__stack_top__, Reset_Handler, fault, fault, fault, fault, fault, 0, 0, 0, 0,
    fault, fault, 0, PendSV_Handler, SysTick_Handler};
