#!/bin/sh
# Makes the ELFs here. The folder in the debug info is /src, and dwarf5.elf has
# relative names in it.
set -e
cd "$(dirname "$0")"
for v in 4 5; do
    p=.; [ $v = 5 ] || p=$PWD
    f="-mcpu=cortex-m33 -mthumb -Og -gdwarf-$v -ffreestanding -fno-exceptions -ffile-prefix-map=$PWD=/src"
    arm-none-eabi-gcc $f -c "$p/one.c" -o one.o
    arm-none-eabi-g++ $f -c "$p/two.cpp" -o two.o
    arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -nostdlib -Wl,-Ttext=0x10000 -Wl,-Tdata=0x20000000 one.o two.o -lgcc -o "dwarf$v.elf"
    rm one.o two.o
done
