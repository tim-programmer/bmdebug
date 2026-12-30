# Needs a copy of the FreeRTOS kernel (tested with V11.3.3) and SEGGER's target sources, which come
# with SystemView (tested with 3.60e). Both are used in place.
FREERTOS_DIR ?= $(HOME)/Projects/alloy/examples/freertos/kernel
SYSVIEW_DIR ?= /opt/SEGGER/Target-src
PORT := $(FREERTOS_DIR)/portable/GCC/ARM_CM33_NTZ/non_secure
CC   := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -I. -isystem $(FREERTOS_DIR)/include -isystem $(PORT) \
          -isystem $(SYSVIEW_DIR)/SEGGER -isystem $(SYSVIEW_DIR)/Config -isystem $(SYSVIEW_DIR)/Sample/FreeRTOSV11 \
          -DSEGGER_SYSVIEW_RTT_BUFFER_SIZE=4096
LDFLAGS := -T ../firmware/sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs
SRC := main.c $(addprefix $(FREERTOS_DIR)/,tasks.c queue.c list.c portable/MemMang/heap_4.c) $(PORT)/port.c $(PORT)/portasm.c \
       $(addprefix $(SYSVIEW_DIR)/SEGGER/,SEGGER_RTT.c SEGGER_RTT_ASM_ARMv7M.S) $(SYSVIEW_DIR)/SEGGER/SEGGER_SYSVIEW.c $(SYSVIEW_DIR)/Sample/FreeRTOSV11/SEGGER_SYSVIEW_FreeRTOS.c

all: build/events.elf build/events-systick.elf build/events-ticks.elf
STAMP = '-DSEGGER_SYSVIEW_GET_TIMESTAMP()=SEGGER_SYSVIEW_X_GetTimestamp()'
build/events-systick.elf: CFLAGS += $(STAMP) -DCLOCK=1
build/events-ticks.elf: CFLAGS += $(STAMP) -DCLOCK=2

build/events.elf build/events-systick.elf build/events-ticks.elf: main.c FreeRTOSConfig.h ../rtos/FreeRTOSConfig.h Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@
