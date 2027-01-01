CC     := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard \
          -O2 -g3 -std=gnu11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
CFLAGS += -I../../target

# SEGGER's own RTT code, used in place if it is installed. Without it the program just
# has no RTT stream. The default is where the Pico SDK package puts it.
RTT_DIR ?= /usr/share/pico-sdk/src/rp2_common/pico_stdio_rtt/SEGGER
RTT_SRC := $(wildcard $(RTT_DIR)/RTT/SEGGER_RTT.c)
ifneq ($(RTT_SRC),)
CFLAGS += -DHAVE_RTT -isystem $(RTT_DIR)/RTT -isystem $(RTT_DIR)/Config
endif
LDFLAGS := -T sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs

build/poc.elf: main.c ../../target/bmd_stream.h sram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(RTT_SRC) $(LDFLAGS) -lm -o $@
	arm-none-eabi-size $@

# The same in flash, for testing how the app programs it.
flash: build/poc-flash.elf
build/poc-flash.elf: main.c ../../target/bmd_stream.h flash.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) -DIN_FLASH main.c $(RTT_SRC) $(subst sram.ld,flash.ld,$(LDFLAGS)) -lm -o $@
	arm-none-eabi-size $@

# In RAM of an nRF54L, such as the one on the nRF54LM20-DK.
nrf54l: build/poc-nrf54l.elf
build/poc-nrf54l.elf: main.c ../../target/bmd_stream.h sram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) -DNRF54L main.c $(RTT_SRC) $(LDFLAGS) -lm -o $@
	arm-none-eabi-size $@

clean:
	rm -rf build
.PHONY: clean flash nrf54l
