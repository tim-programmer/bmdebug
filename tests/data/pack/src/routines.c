/* Flash routines in the form of a CMSIS pack, for a made-up chip. The unit test does not run
 * them, but pretends to. Build with build.sh; the result is checked in. */
#include <stdint.h>
struct { uint16_t version; char name[128]; uint16_t type; uint32_t start, size, page, reserved; uint8_t empty, pad[3];
         uint32_t program_ms, erase_ms; uint32_t sectors[8]; }
const FlashDevice __attribute__((section("DevDscr"), used)) = {
    0x0101, "Made-up flash", 1, 0x08000000, 0x20000, 256, 0, 0xFF, {0}, 100, 500,
    {0x1000, 0, 0x4000, 0x4000, ~0u, ~0u, ~0u, ~0u}}; /* four of 4 KB, then 16 KB each */
__attribute__((section("PrgData"))) volatile uint32_t state = 7;
#define CODE __attribute__((section("PrgCode"), used, noinline))
CODE int Init(uint32_t a, uint32_t c, uint32_t f) { (void)a; (void)c; state = f; return 0; }
CODE int UnInit(uint32_t f) { (void)f; state = 0; return 0; }
CODE int EraseSector(uint32_t a) { state = a; return 0; }
CODE int ProgramPage(uint32_t a, uint32_t n, uint8_t *b) { state = a + n + *b; return 0; }
