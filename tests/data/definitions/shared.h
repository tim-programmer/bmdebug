#pragma once
struct hidden; // declared only, its definition is in two.cpp
typedef struct { float kp, ki; } gains_t;            // D gains_t
typedef struct motor {
    gains_t gains[2];                                // D motor.gains
    struct motor *next;
    union { int speed; unsigned raw; };              // D motor.speed
    int count;                                       // D motor.count
} motor_t;
enum mode { MODE_OFF, MODE_ON = 5 };                 // D MODE_ON
#ifdef __cplusplus
extern "C" {
#endif
int shared_function(int value);
int second(motor_t *motor, int n);
extern struct hidden *g_hidden;
#ifdef __cplusplus
}
#endif
