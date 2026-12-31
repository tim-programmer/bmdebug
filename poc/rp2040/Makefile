CC     := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m0plus -mthumb -O1 -g3 -std=gnu11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
LDFLAGS := -T ram.ld -nostartfiles -Wl,--gc-sections,--no-warn-rwx-segments --specs=nano.specs --specs=nosys.specs

build/rp2040.elf: main.c ram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(LDFLAGS) -o $@
	arm-none-eabi-size $@
clean:
	rm -rf build
.PHONY: clean
