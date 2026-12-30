/* A Zephyr program for testing the Tasks panel: a thread in each state, and one for each thing
 * that a thread can wait for. */
#include <zephyr/kernel.h>

K_MSGQ_DEFINE(commands, 4, 4, 4); /* always empty */
K_MSGQ_DEFINE(full, 4, 1, 4);     /* always full */
K_SEM_DEFINE(signal, 0, 1);
K_MUTEX_DEFINE(lock);
K_EVENT_DEFINE(happened);
K_FIFO_DEFINE(orders);
K_CONDVAR_DEFINE(changed);
K_MUTEX_DEFINE(guard);
K_MEM_SLAB_DEFINE(blocks, 16, 1, 4);
K_HEAP_DEFINE(heap, 256);
static struct { int unused; struct k_sem ready[2]; } device_data; /* one inside something else */

volatile uint32_t g_worked, g_ticks, g_created, g_deep_free;

static void burn(uint32_t us) { k_busy_wait(us); }
static void run_worker(void) { for (;;) { burn(2000); g_worked++; k_sleep(K_TICKS(9)); } }
static void run_quick(void) { for (;;) { burn(50); g_ticks++; k_sleep(K_TICKS(1)); } }
static void run_sleeper(void) { for (;;) k_sleep(K_TICKS(5000)); }
static void run_receiver(void) { uint32_t m; for (;;) k_msgq_get(&commands, &m, K_FOREVER); }
static void run_sender(void) { uint32_t m = 0; for (;;) k_msgq_put(&full, &m, K_TICKS(7000)); }
static void run_signalled(void) { for (;;) k_sem_take(&signal, K_FOREVER); }
static void run_inside(void) { for (;;) k_sem_take(&device_data.ready[1], K_FOREVER); }
static void run_events(void) { for (;;) k_event_wait_all(&happened, 5, false, K_FOREVER); }
static void run_ordered(void) { for (;;) k_fifo_get(&orders, K_FOREVER); }
static void run_condition(void) { k_mutex_lock(&guard, K_FOREVER); for (;;) k_condvar_wait(&changed, &guard, K_FOREVER); }
static void run_blocked(void) { void *m; for (;;) k_mem_slab_alloc(&blocks, &m, K_FOREVER); }
static void run_hungry(void) { for (;;) k_heap_alloc(&heap, 150, K_FOREVER); }
static void run_poller(void)
{
    struct k_poll_event e = K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SEM_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &signal);
    for (;;) k_poll(&e, 1, K_FOREVER);
}
static void run_stopped(void) { for (;;) k_thread_suspend(k_current_get()); }
static void run_finished(void) { }
static void run_holder(void) { k_mutex_lock(&lock, K_FOREVER); for (;;) k_thread_suspend(k_current_get()); }
static void run_wanter(void) { k_sleep(K_TICKS(5)); for (;;) k_mutex_lock(&lock, K_FOREVER); }
static void run_joined(void) { for (;;) k_sleep(K_TICKS(8000)); }

/* Waits a few calls deep, with a number in a register of the FPU. */
volatile float g_level = 2.5f;
static __noinline float settle(float level, uint32_t rounds)
{
    float held = level * 3;
    for (uint32_t i = 0; i < rounds; i++) k_sleep(K_TICKS(60000));
    return held + (float)rounds;
}
static __noinline void adjust(uint32_t rounds) { g_level = settle(g_level, rounds) - 9; }
static void run_filter(void) { for (;;) adjust(4); }

/* Uses more of its stack bit by bit, and asks how much of it was never used. */
static __noinline uint32_t sink(uint32_t n)
{
    volatile uint32_t block[16];
    for (int i = 0; i < 16; i++) block[i] = n;
    return n ? sink(n - 1) + block[3] : block[0];
}
static void run_deep(void)
{
    for (uint32_t n = 0;; n = n < 6 ? n + 1 : n) {
        sink(n);
#ifdef CONFIG_INIT_STACKS
        size_t left = 0;
        k_thread_stack_space_get(k_current_get(), &left);
        g_deep_free = left;
#endif
        k_sleep(K_TICKS(300));
    }
}

static struct k_thread s_brief;
K_THREAD_STACK_DEFINE(s_brief_stack, 512);
static void run_brief(void *a, void *b, void *c) { ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c); k_sleep(K_TICKS(30)); }
static void run_churn(void)
{
    for (;;) {
        k_thread_create(&s_brief, s_brief_stack, K_THREAD_STACK_SIZEOF(s_brief_stack), run_brief, NULL, NULL, NULL, 8, 0, K_NO_WAIT);
        k_thread_name_set(&s_brief, "brief");
        g_created++;
        k_sleep(K_TICKS(50));
        k_thread_join(&s_brief, K_FOREVER);
        k_sleep(K_TICKS(20));
    }
}

#define THREAD(name, priority) K_THREAD_DEFINE(name, 640, run_##name, NULL, NULL, NULL, priority, 0, 0)
THREAD(worker, 14); THREAD(quick, 4); THREAD(sleeper, 8); THREAD(receiver, 4); THREAD(sender, 8); THREAD(signalled, 8);
THREAD(inside, 8); THREAD(events, 12); THREAD(ordered, 12); THREAD(condition, 12); THREAD(blocked, 12); THREAD(hungry, 12);
THREAD(poller, 12); THREAD(stopped, 12); THREAD(finished, 12); THREAD(holder, 13); THREAD(wanter, -2); THREAD(filter, 12);
THREAD(churn, 6); THREAD(joined, 12);
K_THREAD_DEFINE(deep, 1024, run_deep, NULL, NULL, NULL, 8, 0, 0);
static void run_joiner(void) { for (;;) k_thread_join(joined, K_FOREVER); }
THREAD(joiner, 12);

static int prepare(void)
{
    void *m;
    uint32_t zero = 0;
    k_sem_init(&device_data.ready[1], 0, 1);
    k_msgq_put(&full, &zero, K_NO_WAIT);
    k_mem_slab_alloc(&blocks, &m, K_NO_WAIT);
    k_heap_alloc(&heap, 100, K_NO_WAIT);
    return 0;
}
SYS_INIT(prepare, APPLICATION, 0);
int main(void) { return 0; }
