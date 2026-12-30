# Needs copies of RTX5 (tested with 5.9.1) and of CMSIS 6:
#   git clone --depth 1 https://github.com/ARM-software/CMSIS-RTX
#   git clone --depth 1 https://github.com/ARM-software/CMSIS_6
RTX_DIR   ?= $(HOME)/Projects/CMSIS-RTX
CMSIS_DIR ?= $(HOME)/Projects/CMSIS_6
CC := arm-none-eabi-gcc
# The paths of the kernel's sources are the same in everyone's build.
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -I. -D_RTE_ -DDOMAIN_NS=0 \
          -DOS_TICK_FREQ=1000 -DOS_DYNAMIC_MEM_SIZE=16384 -DOS_STACK_WATERMARK=1 -DOS_IDLE_THREAD_STACK_SIZE=256 \
          -isystem $(CMSIS_DIR)/CMSIS/Core/Include -isystem $(CMSIS_DIR)/CMSIS/RTOS2/Include \
          -isystem $(RTX_DIR)/Include -isystem $(RTX_DIR)/Config -isystem $(RTX_DIR)/Source \
          -ffile-prefix-map=$(RTX_DIR)=rtx -ffile-prefix-map=$(CMSIS_DIR)=cmsis
LDFLAGS := -T ../firmware/sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs
SRC := main.c $(wildcard $(RTX_DIR)/Source/rtx_*.c) $(RTX_DIR)/Config/RTX_Config.c $(CMSIS_DIR)/CMSIS/RTOS2/Source/os_systick.c \
       $(RTX_DIR)/Source/GCC/irq_armv8mml.S

build/rtx.elf: main.c device.h RTE_Components.h Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@

clean:
	rm -rf build
.PHONY: clean
