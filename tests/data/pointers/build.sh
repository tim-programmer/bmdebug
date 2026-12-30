#!/bin/sh
# Makes pointers.elf. There are no paths of this computer in it.
set -e
cd "$(dirname "$0")"
for f in one two; do arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -g -O1 -ffreestanding -fdebug-prefix-map="$PWD"=/src -c $f.c -o $f.o; done
arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -nostdlib -Wl,-Ttext=0x10000 -Wl,-Tdata=0x20000000 -Wl,-e,start one.o two.o -o pointers.elf
rm one.o two.o
