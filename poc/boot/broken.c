/* Nothing that could run, in the application's place. The bootloader starts it all the same, so
 * the chip crashes and resets again and again. */
#include "shared.h"
int main(void) { return 0; }
__attribute__((section(".vectors"), used)) const uint32_t g_nothing[64] = {0};
