// Knows some of what its pointers lead to only by name.
struct task;
struct other;
struct nothing;
typedef struct item {
    struct item *next;
    struct { short x, y; } at;
    struct task *owner;
    const struct other *other;
    struct nothing *nothing;
    void (*call)(void);
    void *any;
} item_t;
extern struct task g_task;
item_t g_ring[2] = {{&g_ring[1], {1, 2}, &g_task}, {&g_ring[0], {3, 4}, &g_task}};
item_t *volatile g_list = g_ring;
void start(void) { g_list = g_list->next; }
