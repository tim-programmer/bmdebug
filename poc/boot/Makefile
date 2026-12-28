# A bootloader and an application, for testing with several ELFs. app-other.elf is linked for
# the same place as app.elf.
CFLAGS := -mcpu=cortex-m33 -mthumb -mfloat-abi=soft -Og -g3 -std=gnu11 -Wall -Wextra -Werror -ffreestanding -nostdlib
all: build/boot.elf build/app.elf build/app-other.elf build/broken.elf build/boot-plain.elf
build/boot.elf: SRC = boot.c -Wl,--defsym=ORIGIN_=0x10000000
build/boot-plain.elf: SRC = -DKEEP_VTOR boot.c -Wl,--defsym=ORIGIN_=0x10000000
build/app.elf: SRC = app.c -Wl,--defsym=ORIGIN_=0x10010000
build/app-other.elf: SRC = -DOTHER app.c -Wl,--defsym=ORIGIN_=0x10010000
build/broken.elf: SRC = broken.c -Wl,--defsym=ORIGIN_=0x10010000
build/%.elf: broken.c boot.c app.c shared.h flash.ld Makefile
	mkdir -p build
	arm-none-eabi-gcc $(CFLAGS) $(SRC) -T flash.ld -lgcc -o $@
clean:
	rm -rf build
.PHONY: all clean
