#!/bin/sh
# Check the vector's CSSC emulation on an arm64 Linux or Android machine: over adb when this one is not arm64.
set -e
cd "$(dirname "$0")"; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-builtin -fno-stack-protector -mgeneral-regs-only -nostdlib -static \
	-fuse-ld=lld -o "$T/a64emu_fast_test" a64emu_fast_test.S a64emu_fast_test.c
if [ "$(uname -m)" = aarch64 ]; then exec "$T/a64emu_fast_test"; fi
adb push "$T/a64emu_fast_test" /data/local/tmp/ > /dev/null
adb shell 'cd /data/local/tmp && ./a64emu_fast_test; r=$?; rm -f a64emu_fast_test; exit $r'
