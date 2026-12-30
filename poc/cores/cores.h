/* What both programs share: registers, and how they start. */
#pragma once
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))

void program(void) __attribute__((noreturn));
void start_tick(void);
