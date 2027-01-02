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

# The same on a RISC-V core of the RP2350, in RAM: build/riscv.elf. With RISCV_NAME=old and the FREERTOS_DIR of a kernel up to V11.1, build/old.elf.
CROSS ?= $(firstword $(patsubst %gcc,%,$(wildcard $(foreach p,riscv-none-elf riscv32-elf riscv64-elf riscv32-unknown-elf riscv64-unknown-elf,$(addsuffix /$(p)-gcc,$(subst :, ,$(PATH)) $(wildcard $(HOME)/.local/xpack/*/bin))))))
RISCV := $(FREERTOS_DIR)/portable/GCC/RISC-V
RISCV_NAME ?= riscv
RISCV_FLAGS := -march=rv32imac_zicsr_zifencei -mabi=ilp32 -O2 -g3 -std=gnu11 -Wall -Wextra -msmall-data-limit=0 -I. -isystem $(FREERTOS_DIR)/include -isystem $(RISCV) \
               -I$(RISCV)/chip_specific_extensions/RISCV_MTIME_CLINT_no_extensions
riscv: build/$(RISCV_NAME).elf
build/$(RISCV_NAME).elf: main.c FreeRTOSConfig.h Makefile ../riscv/ram.ld
	mkdir -p build
	$(CROSS)gcc $(RISCV_FLAGS) main.c $(addprefix $(FREERTOS_DIR)/,tasks.c queue.c list.c event_groups.c portable/MemMang/heap_4.c) $(RISCV)/port.c $(RISCV)/portASM.S \
	    -T ../riscv/ram.ld -Wl,--defsym=ORIGIN_OF_RAM=0x20000000 -nostartfiles --specs=nano.specs --specs=nosys.specs -Wl,--no-warn-rwx-segments -o $@
	$(CROSS)size $@
.PHONY: riscv
