# Needs copies of the FreeRTOS kernel (tested with V11.3.3), of CMSIS 6, and of the interface between them:
#   git clone --depth 1 https://github.com/ARM-software/CMSIS_6
#   git clone --depth 1 https://github.com/ARM-software/CMSIS-FreeRTOS
FREERTOS_DIR ?= $(HOME)/Projects/FreeRTOS-Kernel
CMSIS_DIR    ?= $(HOME)/Projects/CMSIS_6
WRAPPER_DIR  ?= $(HOME)/Projects/CMSIS-FreeRTOS/CMSIS/RTOS2/FreeRTOS
PORT := $(FREERTOS_DIR)/portable/GCC/ARM_CM33_NTZ/non_secure
CC := arm-none-eabi-gcc
# The paths of the kernel's sources are the same in everyone's build.
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -I. -DDOMAIN_NS=0 '-DCMSIS_device_header="device.h"' \
          -isystem $(CMSIS_DIR)/CMSIS/Core/Include -isystem $(CMSIS_DIR)/CMSIS/RTOS2/Include \
          -isystem $(WRAPPER_DIR)/Include -isystem $(FREERTOS_DIR)/include -isystem $(PORT) \
          -ffile-prefix-map=$(FREERTOS_DIR)=freertos -ffile-prefix-map=$(CMSIS_DIR)=cmsis -ffile-prefix-map=$(WRAPPER_DIR)=wrapper
LDFLAGS := -T ../firmware/sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs
SRC := main.c $(addprefix $(FREERTOS_DIR)/,tasks.c queue.c list.c event_groups.c timers.c portable/MemMang/heap_4.c) \
       $(PORT)/port.c $(PORT)/portasm.c $(WRAPPER_DIR)/Source/cmsis_os2.c $(CMSIS_DIR)/CMSIS/RTOS2/Source/os_systick.c

build/cmsis.elf: main.c device.h FreeRTOSConfig.h Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@

clean:
	rm -rf build
.PHONY: clean
