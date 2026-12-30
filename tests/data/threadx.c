// The data of a small ThreadX program, with its names but only what is needed of its layout.
// arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -g -O2 -ffreestanding -nostdlib -fdebug-prefix-map=$PWD=. -Wl,-Ttext=0x10000,-Tdata=0x20000000,-e0,--build-id=none threadx.c -o threadx.elf
typedef unsigned ULONG;
typedef struct TX_TIMER_INTERNAL_STRUCT {
    ULONG tx_timer_internal_remaining_ticks;
    struct TX_TIMER_INTERNAL_STRUCT **tx_timer_internal_list_head;
} TX_TIMER_INTERNAL;
typedef struct TX_THREAD_STRUCT {
    ULONG tx_thread_id, tx_thread_run_count;
    void *tx_thread_stack_ptr, *tx_thread_stack_start, *tx_thread_stack_end;
    ULONG tx_thread_stack_size;
    char *tx_thread_name;
    ULONG tx_thread_priority, tx_thread_state;
    TX_TIMER_INTERNAL tx_thread_timer;
    void *tx_thread_suspend_control_block;
    ULONG tx_thread_suspend_info;
    struct TX_THREAD_STRUCT *tx_thread_created_next;
    ULONG tx_thread_user_priority;
} TX_THREAD;
typedef struct TX_QUEUE_STRUCT { ULONG tx_queue_id; char *tx_queue_name; ULONG tx_queue_enqueued; } TX_QUEUE;
typedef struct TX_MUTEX_STRUCT { ULONG tx_mutex_id; char *tx_mutex_name; TX_THREAD *tx_mutex_owner; } TX_MUTEX;

TX_THREAD threads[4], *_tx_thread_created_ptr, *_tx_thread_current_ptr;
TX_QUEUE queue;
TX_MUTEX mutex;
ULONG _tx_thread_created_count, _tx_timer_system_clock, _tx_thread_system_state, stack[4][64];
TX_TIMER_INTERNAL *_tx_timer_list[32], **_tx_timer_current_ptr;
char names[6][8];
void *use(int i)
{
    void *const all[] = {threads, &_tx_thread_created_ptr, &_tx_thread_current_ptr, &queue, &mutex, &_tx_thread_created_count, &_tx_timer_system_clock,
                         &_tx_thread_system_state, stack, _tx_timer_list, &_tx_timer_current_ptr, names};
    return all[i];
}
void *memcpy(void *to, const void *from, unsigned n) { for (unsigned i = 0; i < n; i++) ((char *)to)[i] = ((const char *)from)[i]; return to; }
