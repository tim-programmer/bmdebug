# Needs a copy of ThreadX (tested with 6.5.2):
#   git clone --depth 1 https://github.com/eclipse-threadx/threadx
THREADX_DIR ?= $(HOME)/Projects/threadx
PORT := $(THREADX_DIR)/ports/cortex_m33/gnu
CC   := arm-none-eabi-gcc
# The paths of the kernel's sources are the same in everyone's build.
CFLAGS := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -g3 -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -DTX_INCLUDE_USER_DEFINE_FILE -I. \
          -isystem $(THREADX_DIR)/common/inc -isystem $(PORT)/inc -ffile-prefix-map=$(THREADX_DIR)=threadx
LDFLAGS := -T ../firmware/sram.ld -nostartfiles -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs
SRC := main.c $(wildcard $(THREADX_DIR)/common/src/*.c) \
       $(addprefix $(PORT)/src/,tx_thread_context_restore.S tx_thread_context_save.S tx_thread_interrupt_control.S \
         tx_thread_interrupt_disable.S tx_thread_interrupt_restore.S tx_thread_schedule.S tx_thread_stack_build.S \
         tx_thread_system_return.S tx_timer_interrupt.S)

build/threadx.elf: main.c tx_user.h Makefile ../firmware/sram.ld
	mkdir -p build
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) -o $@
	arm-none-eabi-size $@

clean:
	rm -rf build
.PHONY: clean
