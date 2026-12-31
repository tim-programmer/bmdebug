# Needs FreeRTOS and SEGGER's target sources: see ../../events/Makefile.
FREERTOS_DIR ?= $(HOME)/Projects/alloy/examples/freertos/kernel
SYSVIEW_DIR ?= /opt/SEGGER/Target-src
PORT := $(FREERTOS_DIR)/portable/GCC/ARM_CM0
CC   := arm-none-eabi-gcc
CFLAGS := -mcpu=cortex-m0plus -mthumb -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -I. -isystem $(FREERTOS_DIR)/include -isystem $(PORT) \
          -isystem $(SYSVIEW_DIR)/SEGGER -isystem $(SYSVIEW_DIR)/Config -isystem $(SYSVIEW_DIR)/Sample/FreeRTOSV11 \
          -DSEGGER_SYSVIEW_RTT_BUFFER_SIZE=8192 '-DSEGGER_SYSVIEW_GET_INTERRUPT_ID()=SEGGER_SYSVIEW_X_GetInterruptId()'
LDFLAGS := -T ../ram.ld -nostartfiles -Wl,--gc-sections,--no-warn-rwx-segments --specs=nano.specs --specs=nosys.specs
SRC := main.c $(addprefix $(FREERTOS_DIR)/,tasks.c queue.c list.c portable/MemMang/heap_4.c) $(PORT)/port.c $(PORT)/portasm.c \
       $(SYSVIEW_DIR)/SEGGER/SEGGER_RTT.c $(SYSVIEW_DIR)/SEGGER/SEGGER_SYSVIEW.c $(SYSVIEW_DIR)/Sample/FreeRTOSV11/SEGGER_SYSVIEW_FreeRTOS.c \
       $(SYSVIEW_DIR)/Sample/NoOS/Config/Cortex-M0/SEGGER_SYSVIEW_Config_NoOS_CM0.c

../build/events.elf: main.c FreeRTOSConfig.h ../../rtos/FreeRTOSConfig.h Makefile ../ram.ld
	mkdir -p ../build
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@
