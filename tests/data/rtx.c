// The data of a small RTX5 program, with its names but only what is needed of its layout.
// arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -g -O2 -ffreestanding -nostdlib -fdebug-prefix-map=$PWD=. -Wl,-Ttext=0x10000,-Tdata=0x20000000,-e0,--build-id=none rtx.c -o rtx.elf
typedef unsigned char uint8_t; typedef signed char int8_t; typedef unsigned uint32_t;
typedef struct osRtxThread_s {
    uint8_t id, state, flags, attr;
    const char *name;
    struct osRtxThread_s *thread_next, *thread_prev, *delay_next, *delay_prev, *thread_join;
    uint32_t delay;
    int8_t priority, priority_base;
    uint8_t stack_frame, flags_options;
    uint32_t wait_flags;
    void *stack_mem;
    uint32_t stack_size, sp;
} osRtxThread_t;
typedef struct osRtxMutex_s { uint8_t id, state, flags, attr; const char *name; osRtxThread_t *thread_list, *owner_thread; } osRtxMutex_t;
typedef struct { uint8_t id, state, flags, attr; const char *name; osRtxThread_t *thread_list; } osRtxObject_t;
typedef struct {
    const char *os_id;
    uint32_t version;
    struct { uint8_t state; volatile uint8_t blocked; uint32_t tick; } kernel;
    struct {
        struct { osRtxThread_t *curr, *next; } run;
        osRtxObject_t ready;
        osRtxThread_t *idle, *delay_list, *wait_list;
    } thread;
    struct { osRtxThread_t *thread; } timer;
} osRtxInfo_t;

osRtxInfo_t osRtxInfo;
osRtxThread_t threads[6];
osRtxObject_t queue;
osRtxMutex_t mutex;
uint32_t stack[6][64];
char names[8][8];
void *use(int i)
{
    void *const all[] = {&osRtxInfo, threads, &queue, &mutex, stack, names};
    return all[i];
}
void *memcpy(void *to, const void *from, unsigned n) { for (unsigned i = 0; i < n; i++) ((char *)to)[i] = ((const char *)from)[i]; return to; }
