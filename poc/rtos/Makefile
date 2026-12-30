# Needs a copy of the FreeRTOS kernel (tested with V11.3.3).
FREERTOS_DIR ?= $(HOME)/Projects/alloy/examples/freertos/kernel
PORT := $(FREERTOS_DIR)/portable/GCC/ARM_CM33_NTZ/non_secure
CC   := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -I. -isystem $(FREERTOS_DIR)/include -isystem $(PORT)
LDFLAGS := -T ../firmware/sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs
SRC := main.c $(addprefix $(FREERTOS_DIR)/,tasks.c queue.c list.c event_groups.c portable/MemMang/heap_4.c) \
       $(PORT)/port.c $(PORT)/portasm.c
NAME := $(if $(MINIMAL),minimal,$(if $(TICK16),ticks16,rtos))

build/$(NAME).elf: main.c FreeRTOSConfig.h Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) $(if $(MINIMAL),-DMINIMAL) $(if $(TICK16),-DTICK16) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@
