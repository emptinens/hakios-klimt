#!/bin/sh
# Check the islands of a64emu_isles.c on an arm64 Linux or Android machine: over adb when this one is not arm64.
set -e
cd "$(dirname "$0")"; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
# (its kernel headers: empty, a64emu_isles_test.c has what it takes from them)
sed -n 's/^#include <\(.*\)>$/\1/p' ../kernel/a64emu_isles.c | grep -v a64emu_isle.h | while read -r h; do mkdir -p "$T/i/$(dirname "$h")"; : > "$T/i/$h"; done
mkdir -p "$T/i/arm64"; cp ../kernel/a64emu_isle.h "$T/i/arm64/"
clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-builtin -fno-stack-protector -mgeneral-regs-only -nostdlib -static -Wall -Wno-unused-function \
	-I"$T/i" -fuse-ld=lld -Wl,-z,max-page-size=65536 -o "$T/a64emu_isles_test" a64emu_isle_test.S a64emu_isles_test.c
if [ "$(uname -m)" = aarch64 ]; then exec "$T/a64emu_isles_test"; fi
adb push "$T/a64emu_isles_test" /data/local/tmp/ > /dev/null
adb shell 'cd /data/local/tmp && ./a64emu_isles_test; r=$?; rm -f a64emu_isles_test; exit $r'
