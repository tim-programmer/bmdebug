/* Programs the flash of an ESP32-C6, in the form of the routines in CMSIS packs. It is the chip's boot ROM that does the work. The addresses of its
 * functions are those that ESP-IDF publishes. The ROM must have started and wait for a download, so that its variables are in place.
 * The start of the flash is taken to be at the start of the area where programs see it. `make` turns this into routines.FLM. */
#include <stdint.h>

#define REG(a)   (*(volatile uint32_t *)(a))
#define FLASH    0x42000000u
#define ROM(address, result, ...) ((result (*)(__VA_ARGS__))(address))
#define UNLOCK            ROM(0x40000154, int, void)
#define ERASE_SECTOR      ROM(0x40000144, int, uint32_t)
#define WRITE             ROM(0x4000014c, int, uint32_t, const uint32_t *, int32_t)
#define CONFIGURE         ROM(0x40000160, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)
#define ATTACH            ROM(0x400001dc, void, uint32_t, int)
#define CACHE_INVALIDATE  ROM(0x4000064c, void, void)
#define CACHE_DISABLE     ROM(0x40000690, uint32_t, void)
#define CACHE_ENABLE      ROM(0x40000694, void, uint32_t)

int Init(uint32_t address, uint32_t clock, uint32_t why)
{
    (void)address, (void)clock, (void)why;
    __asm volatile("csrci mstatus, 8"); /* the ROM listens to USB with interrupts */
    CACHE_DISABLE();
    ATTACH(0, 0);
    /* Its size is in its ID, as a power of two. The ROM refuses what is beyond that. */
    REG(0x60003058) = 0;
    REG(0x60003000) = 1u << 28; /* read the ID */
    while (REG(0x60003000))
        ;
    const uint32_t id = REG(0x60003058) & 0xFFFFFF, size = id >> 16;
    if (size < 18 || size > 28)
        return 3;
    if (CONFIGURE(id, size > 24 ? 16u << 20 : 1u << size, 0x10000, 0x1000, 256, 0xFFFF))
        return 1;
    return UNLOCK() ? 2 : 0;
}

/* The flash can be read after this, all of it and from its start. */
int UnInit(uint32_t why)
{
    (void)why;
    REG(0x60002384) &= ~(3u << 3); /* pages of 64 KB */
    for (uint32_t i = 0; i < 256; i++) {
        REG(0x60002380) = i;
        REG(0x6000237C) = 0x200 | i;
    }
    CACHE_INVALIDATE();
    CACHE_ENABLE(0);
    REG(0x600C8004) &= ~3u; /* open to instructions and data */
    return 0;
}

int EraseSector(uint32_t address)
{
    return ERASE_SECTOR((address - FLASH) / 0x1000);
}

int ProgramPage(uint32_t address, uint32_t size, const uint8_t *data)
{
    return WRITE(address - FLASH, (const uint32_t *)data, (int32_t)((size + 3) & ~3u));
}

/* Our own addition: says that the flash is only safe to read after Init and UnInit. */
int MapFlash(void)
{
    const int error = Init(0, 0, 0);
    return error ? error : UnInit(0);
}

__attribute__((section("DevDscr"), used)) const struct {
    uint16_t version;
    char name[128];
    uint16_t type;
    uint32_t start, size, page, reserved;
    uint8_t empty;
    uint32_t programMs, eraseMs;
    uint32_t sectors[4];
} FlashDevice = {0x0101, "ESP32-C6", 5, FLASH, 16u << 20, 4096, 0, 0xFF, 500, 2000, {0x1000, 0, ~0u, ~0u}};
