# Set RISCV if that compiler has another name or is not on the path
CC := arm-none-eabi-gcc
RISCV ?= $(firstword $(patsubst %gcc,%,$(wildcard $(foreach p,riscv-none-elf riscv32-elf riscv64-elf riscv32-unknown-elf riscv64-unknown-elf,$(addsuffix /$(p)-gcc,$(subst :, ,$(PATH)) $(wildcard $(HOME)/.local/xpack/*/bin))))))
FLAGS := -Os -std=gnu11 -Wall -Wextra -Werror -ffreestanding --param=min-pagesize=0 -fno-toplevel-reorder -fno-ident -nostdlib \
	-T routines.ld -Wl,--build-id=none,--no-warn-rwx-segments

all: routines.FLM routines-riscv.FLM
routines.FLM: routines.c routines.ld Makefile
	$(CC) -mcpu=cortex-m33 -mthumb $(FLAGS) $< -o $@
	arm-none-eabi-strip --strip-debug $@
routines-riscv.FLM: routines.c routines.ld Makefile
	$(RISCV)gcc -march=rv32imac_zicsr_zifencei -mabi=ilp32 -msmall-data-limit=0 $(FLAGS) $< -o $@
	$(RISCV)strip --strip-debug $@
.PHONY: all
