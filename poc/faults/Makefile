CC := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O1 -g3 -std=gnu11 -Wall -Wextra -Wno-infinite-recursion
build/faults.elf: main.c Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) main.c -T ../firmware/sram.ld -nostartfiles --specs=nano.specs --specs=nosys.specs -o $@
	arm-none-eabi-size $@
