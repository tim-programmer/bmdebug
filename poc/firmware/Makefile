CC     := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard \
          -O2 -g3 -std=gnu11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
LDFLAGS := -T sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs

build/poc.elf: main.c sram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(LDFLAGS) -lm -o $@
	arm-none-eabi-size $@

clean:
	rm -rf build
.PHONY: clean
