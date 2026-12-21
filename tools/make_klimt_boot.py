#!/usr/bin/env python3
"""Build a boot-v4 test image for Xiaomi 15T Pro (klimt) with display handoff and XNU payload."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys

REPO = Path(__file__).resolve().parents[1]
KLIMT_DIR = REPO / "hakios-klimt"
DUMPS_DIR = KLIMT_DIR / "dumps"
PAYLOAD_PATH = REPO / "build/images/klimt/klimt.payload"
BOOT_BACKUP = DUMPS_DIR / "backup/boot_a.img"
OUTPUT_IMG = KLIMT_DIR / "boot_test.img"
PAGE_SIZE = 4096
PARTITION_LIMIT = 67108864 # 64 MiB

def main():
    print("=== Building HakiOS klimt boot_test.img ===")
    if not PAYLOAD_PATH.is_file():
        sys.exit(f"Missing payload: {PAYLOAD_PATH}")
    if not BOOT_BACKUP.is_file():
        sys.exit(f"Missing backup boot image: {BOOT_BACKUP}")

    shim_s = KLIMT_DIR / "klimt_shim.S"
    display_c = KLIMT_DIR / "klimt_display.c"
    ufs_c = KLIMT_DIR / "klimt_ufs.c"
    shim_o = KLIMT_DIR / "klimt_shim.o"
    display_o = KLIMT_DIR / "klimt_display.o"
    ufs_o = KLIMT_DIR / "klimt_ufs.o"
    shim_elf = KLIMT_DIR / "klimt_shim.elf"
    shim_bin = KLIMT_DIR / "klimt_shim.bin"

    print("1. Assembling klimt_shim.S and compiling klimt_display.c + klimt_ufs.c...")
    subprocess.run(["clang", "--target=aarch64-none-elf", "-c", str(shim_s), "-o", str(shim_o)], check=True)
    subprocess.run(["clang", "--target=aarch64-none-elf", "-ffreestanding", "-fno-builtin", "-nostdlib", "-mgeneral-regs-only", "-mstrict-align", "-O2", "-c", str(display_c), "-o", str(display_o)], check=True)
    subprocess.run(["clang", "--target=aarch64-none-elf", "-ffreestanding", "-fno-builtin", "-nostdlib", "-mgeneral-regs-only", "-mstrict-align", "-O2", "-c", str(ufs_c), "-o", str(ufs_o)], check=True)
    subprocess.run(["ld.lld", "-m", "aarch64elf", "--image-base=0x80080000", "-Ttext=0x80080000", "-e", "_start", str(shim_o), str(display_o), str(ufs_o), "-o", str(shim_elf)], check=True)
    # .bss as zeroes in the file: left out, its addresses are those of the payload that follows the shim
    subprocess.run(["llvm-objcopy", "--set-section-flags", ".bss=alloc,load,contents", "-O", "binary",
                    str(shim_elf), str(shim_bin)], check=True)
    end = max(int(line.split()[0], 16) for line in subprocess.run(["llvm-nm", str(shim_elf)], check=True,
              capture_output=True, text=True).stdout.splitlines() if line.split()[0] != "U")
    if end - 0x80080000 > shim_bin.stat().st_size:
        sys.exit(f"The shim's data ends at {end:#x}, past its {shim_bin.stat().st_size} bytes: it would overlap the payload")

    shim_data = bytearray(shim_bin.read_bytes())
    if len(shim_data) % PAGE_SIZE != 0:
        shim_data += b"\0" * (-len(shim_data) % PAGE_SIZE)

    payload_data = PAYLOAD_PATH.read_bytes()
    payload_offset = len(shim_data)
    print(f"   Shim size: {len(shim_data)} bytes, Payload size: {len(payload_data)} bytes, Payload offset: {hex(payload_offset)}")

    # Combine shim + payload
    raw_kernel = bytearray(shim_data + payload_data)
    if len(raw_kernel) % PAGE_SIZE != 0:
        raw_kernel += b"\0" * (-len(raw_kernel) % PAGE_SIZE)

    # Patch ARM64 Image header
    # Offset 16 is image_size (64-bit unsigned int)
    struct.pack_into("<Q", raw_kernel, 16, len(raw_kernel))
    # Offset 32 is payload_offset (64-bit unsigned int)
    struct.pack_into("<Q", raw_kernel, 32, payload_offset)
    print(f"   Total raw kernel size: {len(raw_kernel)} bytes ({len(raw_kernel) // 1024 // 1024} MiB)")

    # Verify payload magic at payload_offset
    p_magic = raw_kernel[payload_offset:payload_offset+4]
    if p_magic != b"XNUP":
        sys.exit(f"Payload magic verification failed! Expected b'XNUP', got {p_magic}")
    print(f"   Payload verified at offset {hex(payload_offset)}: magic={p_magic.decode()}")

    # Verify ARM64 header
    magic = raw_kernel[56:60]
    if magic != b"ARM\x64":
        sys.exit(f"Invalid ARM64 header magic: {magic}")
    print(f"   ARM64 header verified: magic={magic.decode()}, text_offset={hex(struct.unpack_from('<Q', raw_kernel, 8)[0])}")

    # Compress with legacy LZ4 (LK requirement)
    print("2. Compressing kernel with legacy LZ4 (lz4 -l -c)...")
    proc = subprocess.run(["lz4", "-l", "-c"], input=bytes(raw_kernel), capture_output=True, check=True)
    compressed_kernel = proc.stdout
    if compressed_kernel[:4] != bytes.fromhex("02214c18"):
        sys.exit(f"Expected legacy LZ4 magic 0x184C2102, got: {compressed_kernel[:4].hex()}")

    # Round trip verify
    decompressed = subprocess.run(["lz4", "-d", "-c"], input=compressed_kernel, capture_output=True, check=True).stdout
    if decompressed != bytes(raw_kernel):
        sys.exit("LZ4 decompression test failed!")
    print(f"   Compressed kernel size: {len(compressed_kernel)} bytes ({len(compressed_kernel) // 1024 // 1024} MiB)")

    # Read original Android boot v4 header
    print("3. Assembling Android Boot v4 image...")
    orig_boot = BOOT_BACKUP.read_bytes()
    if orig_boot[:8] != b"ANDROID!":
        sys.exit("Original backup is not an Android boot image")
    version = struct.unpack_from("<I", orig_boot, 40)[0]
    if version != 4:
        sys.exit(f"Expected boot header v4, got v{version}")

    header = bytearray(orig_boot[:PAGE_SIZE])
    # Update kernel_size at offset 8
    struct.pack_into("<I", header, 8, len(compressed_kernel))
    # Set ramdisk_size to 0 at offset 12
    struct.pack_into("<I", header, 12, 0)
    # Clear signature size at offset 1580
    struct.pack_into("<I", header, 1580, 0)

    # Pad compressed kernel to PAGE_SIZE
    padded_kernel = compressed_kernel + b"\0" * (-len(compressed_kernel) % PAGE_SIZE)
    boot_img = bytes(header) + padded_kernel

    if len(boot_img) > PARTITION_LIMIT:
        sys.exit(f"Output image exceeds partition limit: {len(boot_img)} > {PARTITION_LIMIT}")

    OUTPUT_IMG.write_bytes(boot_img)
    sha = hashlib.sha256(boot_img).hexdigest()
    print(f"4. Success! Written {OUTPUT_IMG}:")
    print(f"   Size: {len(boot_img)} bytes ({len(boot_img) / 1024 / 1024:.2f} MiB / 64 MiB limit)")
    print(f"   SHA-256: {sha}")

    # Unpack test verification
    print("5. Verifying with unpack_bootimg...")
    test_dir = KLIMT_DIR / "verify_unpack"
    test_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["unpack_bootimg", "--boot_img", str(OUTPUT_IMG), "--out", str(test_dir)], check=True)
    unpacked_k = (test_dir / "kernel").read_bytes()
    if unpacked_k != compressed_kernel:
        sys.exit("Unpacked kernel does not match compressed stream!")
    print("   Verification PASSED!")

    # Cleanup temp build files
    shim_o.unlink(missing_ok=True)
    display_o.unlink(missing_ok=True)
    ufs_o.unlink(missing_ok=True)
    shim_elf.unlink(missing_ok=True)
    shim_bin.unlink(missing_ok=True)
    for p in test_dir.glob("*"):
        p.unlink()
    test_dir.rmdir()

if __name__ == "__main__":
    main()
