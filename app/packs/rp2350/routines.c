/* Programs the flash of an RP2350, in the form of the routines in CMSIS packs, as there is no pack for that chip.
 * It is the chip's boot ROM that does the work. `make` turns this into routines.FLM for the Arm cores and routines-riscv.FLM for the RISC-V ones. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define XIP    0x10000000u
#define CODE(a, b) ((a) | (b) << 8)

/* Runs from anywhere, so there must be no constants with addresses in here, and no variables. */
static __attribute__((always_inline)) inline void *rom(uint32_t code)
{
    typedef void *(*lookup)(uint32_t code, uint32_t flags);
#ifdef __riscv
    return ((lookup)(uint32_t)*(volatile uint16_t *)0x7DFA)(code, 1);
#else
    /* For Arm code in the secure state, which the chip is in after a reset. */
    return ((lookup)(uint32_t)*(volatile uint16_t *)0x16)(code, 4);
#endif
}

/* On a RISC-V core the ROM emulates Arm code for most of this, with a stack of its own. It only has one once the chip has started in the
 * usual way, before which the debugger halts it, so it gets one here for as long as a routine runs. */
#ifdef __riscv
#define ROM_STACK \
    uint32_t stack[512], place[2] = {(uint32_t)stack, sizeof stack}; \
    ((int (*)(uint32_t *))rom(CODE('S', 'S')))(place) /* set_bootrom_stack */
#else
#define ROM_STACK (void)0
#endif

int Init(uint32_t address, uint32_t clock, uint32_t why)
{
    (void)address, (void)clock, (void)why;
#ifndef __riscv
    /* The ROM checks itself with coprocessor 7, which has to be given a number once after a reset. The debugger
     * halts the core before the ROM does that. */
    REG(0xE000ED88) |= 3u << 14;
    __asm volatile("dsb\n isb\n"
                   "mrc p7, #1, APSR_nzcv, c0, c0, #0\n"
                   "bmi 1f\n"
                   "mcrr p7, #8, %0, %0, c0\n"
                   "mcrr p7, #8, %0, %0, c1\n"
                   "1:" : : "r"(0x5A17u) : "cc");
#endif
#ifdef __riscv
    /* Or it may take itself to be in the middle of emulating something, as its memory keeps that over a reset. */
    ((void (*)(uint32_t))rom(CODE('S', 'R')))(1); /* bootrom_state_reset, of this core */
#endif
    ROM_STACK;
    ((void (*)(void))rom(CODE('I', 'F')))(); /* connect_internal_flash */
    ((void (*)(void))rom(CODE('E', 'X')))(); /* flash_exit_xip */
    return 0;
}

/* The flash can be read after this, all of it and from its start: the old program may have mapped it differently. */
int UnInit(uint32_t why)
{
    (void)why;
    ROM_STACK;
    ((void (*)(void))rom(CODE('F', 'C')))(); /* flash_flush_cache */
    /* flash_select_xip_read_mode: command 0Bh, which every flash knows. At half the clock if that is still the 11 MHz after a
     * complete reset, so if the PLL is off. The full clock is too much: it reads wrong bits. */
    ((void (*)(uint32_t, uint32_t))rom(CODE('X', 'M')))(1, REG(0x40020000) >> 14 & 1 ? 2 : 6);
    ((void (*)(void))rom(CODE('R', 'A')))(); /* flash_reset_address_trans */
    return 0;
}

int EraseSector(uint32_t address)
{
    ROM_STACK;
    ((void (*)(uint32_t, uint32_t, uint32_t, uint32_t))rom(CODE('R', 'E')))(address - XIP, 0x1000, 0x10000, 0xD8);
    return 0;
}

int ProgramPage(uint32_t address, uint32_t size, const uint8_t *data)
{
    /* Whole pages of 256 bytes. The buffer has room for that. */
    ROM_STACK;
    ((void (*)(uint32_t, const uint8_t *, uint32_t))rom(CODE('R', 'P')))(address - XIP, data, (size + 255) & ~255u);
    return 0;
}

/* Our own addition: says that the flash is only safe to read after Init and UnInit. */
int MapFlash(void)
{
    Init(0, 0, 0);
    return UnInit(0);
}

__attribute__((section("DevDscr"), used)) const struct {
    uint16_t version;
    char name[128];
    uint16_t type;
    uint32_t start, size, page, reserved;
    uint8_t empty;
    uint32_t programMs, eraseMs;
    uint32_t sectors[4];
} FlashDevice = {0x0101, "RP2350", 5, XIP, 16u << 20, 4096, 0, 0xFF, 500, 2000, {0x1000, 0, ~0u, ~0u}};
