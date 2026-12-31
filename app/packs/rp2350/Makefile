CC := arm-none-eabi-gcc
routines.FLM: routines.c routines.ld Makefile
	$(CC) -mcpu=cortex-m33 -mthumb -Os -std=gnu11 -Wall -Wextra -Werror -ffreestanding --param=min-pagesize=0 -fno-toplevel-reorder -fno-ident -nostdlib \
	    -T routines.ld -Wl,--build-id=none,--no-warn-rwx-segments $< -o $@
	arm-none-eabi-strip --strip-debug $@
