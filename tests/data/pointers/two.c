typedef struct item item_t;
struct other { int secret; };
struct task { unsigned ticks; item_t *waiting; struct other *o; };
struct task g_task;
