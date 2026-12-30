// The data of a small Zephyr program, with its names but only what is needed of its layout.
// arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -g -O2 -ffreestanding -nostdlib -fdebug-prefix-map=$PWD=. -Wl,-Ttext=0x10000,-Tdata=0x20000000,-e0,--build-id=none zephyr.c -o zephyr.elf
// zephyr-minimal.elf: the same with -DMINIMAL
typedef unsigned char uint8_t; typedef signed char int8_t; typedef unsigned uint32_t; typedef unsigned long long uint64_t;
typedef struct _dnode { struct _dnode *next, *prev; } sys_dnode_t;
typedef struct { sys_dnode_t waitq; } _wait_q_t;
struct _timeout { sys_dnode_t node; long long dticks; void (*fn)(void); };
struct k_thread {
    struct { _wait_q_t *pended_on; int8_t prio; uint8_t sched_locked, thread_state; struct _timeout timeout; } base;
    struct { uint32_t v1, v2, v3, v4, v5, v6, v7, v8, psp; } callee_saved;
    _wait_q_t join_queue;
    uint32_t events;
#ifndef MINIMAL
    struct k_thread *next_thread;
    char name[16];
#endif
    struct { uint32_t start, size, delta; } stack_info;
    struct { sys_dnode_t *head, *tail; } held_mutexes;
    int8_t orig_prio;
    struct { float preempt_float[16]; union { uint32_t mode; struct { uint8_t mode_bits, mode_exc_return; }; }; } arch;
};
struct k_sem { _wait_q_t wait_q; uint32_t count, limit; };
struct k_mutex { _wait_q_t wait_q; struct k_thread *owner; uint32_t lock_count; };
struct k_msgq { _wait_q_t wait_q; uint32_t max_msgs, used_msgs; };
struct z_kernel {
    struct { uint32_t nested; struct k_thread *current, *idle_thread; } cpus[1];
#ifndef MINIMAL
    struct k_thread *threads;
#endif
};

struct z_kernel _kernel;
struct k_thread z_idle_threads[1], z_main_thread, _k_thread_obj_reader, _k_thread_obj_writer, workers[2];
struct k_msgq orders;
struct k_mutex lock;
struct { int unused; struct k_sem ready[2]; } device;
sys_dnode_t timeout_list, a_timer[2];
uint64_t curr_tick;
uint32_t stack[6][64];
void *use(int i)
{
    void *const all[] = {&_kernel, z_idle_threads, &z_main_thread, &_k_thread_obj_reader, &_k_thread_obj_writer, workers, &orders, &lock, &device,
                         &timeout_list, a_timer, &curr_tick, stack};
    return all[i];
}
void *memcpy(void *to, const void *from, unsigned n) { for (unsigned i = 0; i < n; i++) ((char *)to)[i] = ((const char *)from)[i]; return to; }
