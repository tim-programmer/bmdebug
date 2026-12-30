# core0.elf holds both programs: load that one. core1.elf has the symbols of the one for core 1.
CC     := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33+nodsp+nofp -mthumb -mfloat-abi=soft \
          -O1 -g3 -std=gnu11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
LDFLAGS := -T ram.ld -nostartfiles -Wl,--gc-sections,--no-warn-rwx-segments --specs=nano.specs --specs=nosys.specs

all: build/core0.elf build/core1.elf
build/core1.elf: core1.c start.c cores.h ram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) -DTICK_HZ=2000u core1.c start.c $(LDFLAGS) -Wl,--defsym=ORIGIN_OF_RAM=0x20040000 -o $@
build/core1.bin: build/core1.elf
	arm-none-eabi-objcopy -O binary $< $@
build/core0.elf: core0.c start.c cores.h ram.ld image.S build/core1.bin Makefile
	$(CC) $(CFLAGS) -DTICK_HZ=1000u core0.c start.c image.S $(LDFLAGS) -Wl,--defsym=ORIGIN_OF_RAM=0x20020000 -o $@
	arm-none-eabi-size build/core0.elf build/core1.elf
# The same in flash, for testing resets: then core 0 starts by itself again, and starts core 1.
flash: build/core0-flash.elf
build/core0-flash.elf: core0.c start.c cores.h flash.ld image.S build/core1.bin Makefile
	$(CC) $(CFLAGS) -DTICK_HZ=1000u -DIN_FLASH core0.c start.c image.S $(subst ram.ld,flash.ld,$(LDFLAGS)) -o $@
	arm-none-eabi-size $@
clean:
	rm -rf build
.PHONY: all flash clean
