#!/bin/sh
# Makes ../Made.Up.pack. Needs arm-none-eabi-gcc and zip (or python3).
set -e
cd "$(dirname "$0")"
t=$(mktemp -d)
mkdir "$t/flash"
arm-none-eabi-gcc -mcpu=cortex-m0 -mthumb -Os -fropi -frwpi -nostdlib -Wl,-T,routines.ld routines.c -o "$t/flash/routines.FLM" 2>/dev/null ||
    arm-none-eabi-gcc -mcpu=cortex-m0 -mthumb -Os -nostdlib -Wl,-T,routines.ld routines.c -o "$t/flash/routines.FLM"
cp Made.Up.pdsc "$t"
rm -f ../Made.Up.pack
python3 - "$t" ../Made.Up.pack <<'P'
import sys, zipfile
with zipfile.ZipFile(sys.argv[2], "w", zipfile.ZIP_DEFLATED) as z:
    for name in "Made.Up.pdsc", "flash/routines.FLM":
        z.write(f"{sys.argv[1]}/{name}", name)
P
rm -r "$t"
