#!/bin/sh
# Builds build/zephyr.elf, and build/zephyr-minimal.elf without anything that helps a debugger.
# Needs ZEPHYR_BASE (tested with Zephyr 4.5.0, and SDK 1.0.1), and west or its packages in PATH.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)} # over 100 MB
mkdir -p "$here/build"
for kind in full minimal; do
    cmake -GNinja -S "$here" -B "$work/$kind" -DBOARD=frdm_mcxn947/mcxn947/cpu0 -DEXTRA_CONF_FILE=$kind.conf \
        -DEXTRA_CFLAGS="-ffile-prefix-map=$ZEPHYR_BASE=zephyr -ffile-prefix-map=$(dirname "$ZEPHYR_BASE")=workspace -ffile-prefix-map=$here=app -ffile-prefix-map=$work=build" > "$work/$kind.log"
    ninja -C "$work/$kind" | tail -3
done
cp "$work/full/zephyr/zephyr.elf" "$here/build/zephyr.elf"
cp "$work/minimal/zephyr/zephyr.elf" "$here/build/zephyr-minimal.elf"
