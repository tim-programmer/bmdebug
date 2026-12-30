// The data of a small FreeRTOS program, with its names and layout but none of its code.
// clang --target=thumbv8m.main-none-eabi -g -O2 -mglobal-merge -ffreestanding -fdebug-compilation-dir=. -Dtick_t=uint32_t -c kernel.c -o kernel.o (kernel16.elf: -Dtick_t=uint16_t)
// ld.lld -n -Ttext=0x10000 -Tdata=0x20000000 -e 0 kernel.o -o kernel.elf
typedef unsigned uint32_t; typedef unsigned short uint16_t;
typedef unsigned char uint8_t;
typedef uint32_t StackType_t;

struct xLIST_ITEM {
    volatile tick_t xItemValue;
    struct xLIST_ITEM *volatile pxNext, *volatile pxPrevious;
    void *pvOwner;
    struct xLIST *volatile pxContainer;
};
typedef struct xLIST_ITEM ListItem_t;
typedef struct xLIST {
    volatile uint32_t uxNumberOfItems;
    ListItem_t *volatile pxIndex;
    struct { volatile tick_t xItemValue; struct xLIST_ITEM *volatile pxNext, *volatile pxPrevious; } xListEnd;
} List_t;
typedef struct tskTaskControlBlock {
    volatile StackType_t *volatile pxTopOfStack;
    ListItem_t xStateListItem, xEventListItem;
    uint32_t uxPriority;
    StackType_t *pxStack;
    char pcTaskName[8];
    uint32_t uxBasePriority;
    volatile uint32_t ulNotifiedValue[1];
    volatile uint8_t ucNotifyState[1];
    uint32_t uxTCBNumber, uxTaskNumber; // with configUSE_TRACE_FACILITY
    uint32_t ulRunTimeCounter;          // with configGENERATE_RUN_TIME_STATS
} TCB_t;

typedef struct QueueDefinition {
    char *pcHead, *pcWriteTo;
    union {
        struct { char *pcTail, *pcReadFrom; } xQueue;
        struct { TCB_t *xMutexHolder; uint32_t uxRecursiveCallCount; } xSemaphore;
    } u;
    List_t xTasksWaitingToSend, xTasksWaitingToReceive;
    volatile uint32_t uxMessagesWaiting;
    uint32_t uxLength, uxItemSize;
    uint32_t uxQueueNumber;
    uint8_t ucQueueType;
} xQUEUE;
typedef struct QueueDefinition *QueueHandle_t;

TCB_t *volatile pxCurrentTCB = (TCB_t *)4;
static List_t pxReadyTasksLists[3] = {{1}}, xDelayedTaskList1 = {1}, xDelayedTaskList2 = {1}, xSuspendedTaskList = {1};
static List_t *volatile pxDelayedTaskList = &xDelayedTaskList1;
static volatile uint32_t uxCurrentNumberOfTasks = 1; static volatile tick_t xTickCount = 1;
static volatile int xSchedulerRunning = 1;

// What a program would allocate.
TCB_t tcb[4] = {{(StackType_t *)4}};
StackType_t stack[4][64] = {{1}};
xQUEUE queue = {(char *)4};
QueueHandle_t handle = &queue;

__attribute__((used)) uint32_t use(int i)
{
    xTickCount++;
    pxDelayedTaskList = &xDelayedTaskList2;
    pxReadyTasksLists[i].uxNumberOfItems++;
    xDelayedTaskList1.uxNumberOfItems++;
    xDelayedTaskList2.uxNumberOfItems++;
    xSuspendedTaskList.uxNumberOfItems++;
    uxCurrentNumberOfTasks++;
    xSchedulerRunning++;
    handle->uxMessagesWaiting++;
    return pxCurrentTCB->uxPriority + tcb[i].uxPriority + stack[i][i];
}
