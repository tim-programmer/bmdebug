/* What the bootloader and the application have in common. Both use the same RAM otherwise. */
#pragma once
#include <stdint.h>
#define MAGIC 0xB007B007u
struct boot_info { uint32_t magic, starts, crashes, stay; };
extern struct boot_info g_info; /* survives a reset */
#define REG(a) (*(volatile uint32_t *)(a))
#define VTOR REG(0xE000ED08)
#define AIRCR REG(0xE000ED0C)
#define APP 0x10010000u

static inline void reset(void)
{
    __asm volatile("dsb");
    AIRCR = 0x05FA0004;
    for (;;) { }
}

extern uint32_t __bss_start__, __bss_end__, __data_start__, __data_end__, __data_load__, __stack_top__;
int main(void);

__attribute__((noreturn, used)) static void start(void)
{
    for (uint32_t *s = &__data_load__, *d = &__data_start__; d < &__data_end__;) *d++ = *s++;
    for (uint32_t *p = &__bss_start__; p < &__bss_end__; p++) *p = 0;
    main();
    for (;;) { }
}
__attribute__((naked, noreturn)) void Reset_Handler(void) { __asm volatile("cpsid i\n b %c0" : : "i"(start)); }
