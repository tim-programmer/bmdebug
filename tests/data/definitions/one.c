// See build.sh. "D name" marks where something is defined, and the test looks for that.
#include "shared.h"
static int helper(int x);
motor_t g_motor;                                     // D g_motor
static int same = 1;                                 // D same in one.c
int count = 3;                                       // D count
__attribute__((noinline)) static int helper(int x)   // D helper in one.c
{
    int count = x * 2;                               // D count in helper
    static int calls;                                // D calls
    calls += count;                                  // U helper
    return calls + same;
}
__attribute__((noinline)) int second(motor_t *motor, int n) // D motor in second
{
    int sum = 0;                                     // D sum
    for (int i = 0; i < n; i++) {
        int n = i * 3;                               // D inner n
        sum += helper(n) + count;                    // U inner
    }
    sum += motor->next->gains[1].kp + motor->speed;  // U second
    return sum + n + same + MODE_ON;                 // U end of second
}
void _start(void)
{
    g_motor.next = &g_motor;
    // U before
    second(&g_motor, shared_function(g_motor.count));
    (void)*(volatile char *)g_hidden;                // U start
}
