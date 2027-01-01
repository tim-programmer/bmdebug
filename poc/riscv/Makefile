# Set CROSS if the compiler has another name or is not on the path
CROSS  ?= $(firstword $(patsubst %gcc,%,$(wildcard $(foreach p,riscv-none-elf riscv32-elf riscv64-elf riscv32-unknown-elf riscv64-unknown-elf,$(addsuffix /$(p)-gcc,$(subst :, ,$(PATH)) $(wildcard $(HOME)/.local/xpack/*/bin))))))
CC     := $(CROSS)gcc
CFLAGS := -march=rv32imac_zicsr_zifencei -mabi=ilp32 -O1 -g3 -std=gnu11 -Wall -Wextra -Werror -ffreestanding -msmall-data-limit=0
LDFLAGS := -T ram.ld -nostartfiles -nostdlib -Wl,--no-warn-rwx-segments

build/riscv.elf: main.c ram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(LDFLAGS) -lgcc -o $@
	$(CROSS)size $@
clean:
	rm -rf build
.PHONY: clean
