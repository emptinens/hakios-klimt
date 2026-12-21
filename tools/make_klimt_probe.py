#!/usr/bin/env python3
"""Build a tiny (~70 KB) bare-metal hardware probe boot image for Xiaomi 15T Pro (klimt)."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys

REPO = Path(__file__).resolve().parents[1]
KLIMT_DIR = REPO / "hakios-klimt"
BOOT_BACKUP = KLIMT_DIR / "dumps/backup/boot_a.img"
PAGE_SIZE = 4096

def main():
    args = sys.argv[1:]
    # Optional "--out NAME": output file name inside hakios-klimt/ (default unchanged).
    out_name = None
    if "--out" in args:
        i = args.index("--out")
        if i + 1 >= len(args) or not args[i + 1] or "/" in args[i + 1]:
            sys.exit(f"Usage: {Path(sys.argv[0]).name} --out NAME (bare file name)")
        out_name = args[i + 1]
        del args[i:i + 2]
    # "--pmif-read-only": PMIF read-only probe (no PMIC/GPIO/GPU writes), defines PMIF_READ_ONLY.
    pmif_read_only = args == ["--pmif-read-only"]
    if pmif_read_only:
        args = []
    # "--usb": read-only USB/SSUSB (MTU3) sanity probe (reports/usb/06 step 1), defines USB_PROBE.
    usb_probe = args == ["--usb"]
    if usb_probe:
        args = []
    # "--usb-dev": device-mode re-enumeration probe (logs the EP0 SETUP stream), defines USB_DEV_PROBE.
    usb_dev_probe = args == ["--usb-dev"]
    if usb_dev_probe:
        args = []
    modes = ([], ["--gpu-only"], ["--gpu-csf"], ["--gpu-csf-kbase-pte"], ["--gpu-csf-kbase-all"], ["--gpu-csf-kbase-mgm"], ["--gpu-csf-highmem-kbase-all"], ["--gpu-csf-highmem-leaf-rw"], ["--gpu-csf-highmem-kbase-ate"], ["--gpu-csf-lowmem-kbase-ate"])
    if args not in modes:
        sys.exit(f"Usage: {Path(sys.argv[0]).name} [--pmif-read-only] [--out NAME] [--gpu-only|--gpu-csf|--gpu-csf-kbase-pte|--gpu-csf-kbase-all|--gpu-csf-kbase-mgm|--gpu-csf-highmem-kbase-all|--gpu-csf-highmem-leaf-rw|--gpu-csf-highmem-kbase-ate|--gpu-csf-lowmem-kbase-ate]")
    gpu_only = args != []
    gpu_highmem = args in (["--gpu-csf-highmem-kbase-all"], ["--gpu-csf-highmem-leaf-rw"], ["--gpu-csf-highmem-kbase-ate"])
    gpu_highmem_leaf_rw = args == ["--gpu-csf-highmem-leaf-rw"]
    gpu_highmem_ate = args == ["--gpu-csf-highmem-kbase-ate"]
    gpu_lowmem_ate = args == ["--gpu-csf-lowmem-kbase-ate"]
    gpu_csf = args in modes[2:]
    gpu_kbase_pte = args in (["--gpu-csf-kbase-pte"], ["--gpu-csf-kbase-all"], ["--gpu-csf-kbase-mgm"], ["--gpu-csf-highmem-kbase-all"], ["--gpu-csf-highmem-kbase-ate"], ["--gpu-csf-lowmem-kbase-ate"])
    gpu_kbase_table = args in (["--gpu-csf-kbase-all"], ["--gpu-csf-kbase-mgm"], ["--gpu-csf-highmem-kbase-all"], ["--gpu-csf-highmem-kbase-ate"], ["--gpu-csf-lowmem-kbase-ate"])
    gpu_kbase_mgm = args in (["--gpu-csf-kbase-mgm"], ["--gpu-csf-highmem-kbase-all"], ["--gpu-csf-highmem-kbase-ate"], ["--gpu-csf-lowmem-kbase-ate"])
    output_name = "gpu_csf_lowmem_ate_probe_boot.img" if gpu_lowmem_ate else "gpu_csf_highmem_ate_probe_boot.img" if gpu_highmem_ate else "gpu_csf_highmem_leaf_rw_probe_boot.img" if gpu_highmem_leaf_rw else "gpu_csf_highmem_probe_boot.img" if gpu_highmem else "gpu_csf_kbase_mgm_probe_boot.img" if args == ["--gpu-csf-kbase-mgm"] else "gpu_csf_kbaseall_probe_boot.img" if args == ["--gpu-csf-kbase-all"] else "gpu_csf_kbasepte_probe_boot.img" if args == ["--gpu-csf-kbase-pte"] else "gpu_csf_probe_boot.img" if gpu_csf else "gpu_probe_boot.img" if gpu_only else "probe_boot.img"
    if pmif_read_only:
        output_name = "probe_pmif.img"
    if usb_probe:
        output_name = "usb_probe_boot.img"
    if usb_dev_probe:
        output_name = "usb_dev_probe_boot.img"
    if out_name is not None:
        output_name = out_name
    output_img = KLIMT_DIR / output_name

    if not BOOT_BACKUP.is_file():
        sys.exit(f"Missing backup boot image: {BOOT_BACKUP}")

    shim_s = KLIMT_DIR / "klimt_shim.S"
    probe_c = KLIMT_DIR / "klimt_probe.c"
    shim_o = KLIMT_DIR / "klimt_shim_p.o"
    probe_o = KLIMT_DIR / "klimt_probe.o"
    probe_elf = KLIMT_DIR / "klimt_probe.elf"
    probe_bin = KLIMT_DIR / "klimt_probe.bin"
    fw_obj = KLIMT_DIR / "klimt_gpu_fw.o"
    fw_embed_s = KLIMT_DIR / "klimt_gpu_fw_embed.S"
    fw_path = KLIMT_DIR / "dumps/gpu/mali_csffw.bin"

    subprocess.run(["clang", "--target=aarch64-none-elf", "-c", str(shim_s), "-o", str(shim_o)], check=True)
    compile_args = ["clang", "--target=aarch64-none-elf", "-ffreestanding", "-fno-builtin", "-nostdlib",
                    "-mgeneral-regs-only", "-mstrict-align", "-O2"]
    if pmif_read_only:
        compile_args.append("-DPMIF_READ_ONLY")
    if usb_probe:
        compile_args.append("-DUSB_PROBE")
    if usb_dev_probe:
        compile_args.append("-DUSB_DEV_PROBE")
    if gpu_only:
        compile_args.append("-DGPU_ONLY")
    if gpu_csf:
        if not fw_path.is_file():
            sys.exit(f"Missing local Mali CSF firmware: {fw_path}")
        compile_args.append("-DGPU_CSF")
        if gpu_kbase_pte:
            compile_args.append("-DGPU_KBASE_PTE")
        if gpu_kbase_table:
            compile_args.append("-DGPU_KBASE_TABLE")
        if gpu_kbase_mgm:
            compile_args.append("-DGPU_KBASE_MGM")
        if gpu_highmem:
            compile_args.extend(["-DGPU_HIGH_MEM", "-DGPU_KBASE_TABLE", "-DGPU_KBASE_MGM"])
        if gpu_highmem_leaf_rw:
            compile_args.append("-DGPU_KBASE_LEAF_RW")
        if gpu_highmem_ate or gpu_lowmem_ate:
            compile_args.append("-DGPU_KBASE_ATE")
        fw_embed_s.write_text(
            '.section .rodata.gpu_fw, "a"\n.balign 16\n.global _gpu_fw_start\n_gpu_fw_start:\n'
            f'.incbin "{fw_path.resolve()}"\n.global _gpu_fw_end\n_gpu_fw_end:\n'
        )
        subprocess.run(["clang", "--target=aarch64-none-elf", "-c", str(fw_embed_s), "-o", str(fw_obj)], check=True)
    subprocess.run(compile_args + ["-c", str(probe_c), "-o", str(probe_o)], check=True)
    link_inputs = [str(shim_o), str(probe_o)] + ([str(fw_obj)] if gpu_csf else [])
    subprocess.run(["ld.lld", "-m", "aarch64elf", "--image-base=0x80080000", "-Ttext=0x80080000",
                    "-e", "_start", *link_inputs, "-o", str(probe_elf)], check=True)
    subprocess.run(["llvm-objcopy", "-O", "binary", str(probe_elf), str(probe_bin)], check=True)

    raw = bytearray(probe_bin.read_bytes())
    if len(raw) % PAGE_SIZE != 0:
        raw += b"\0" * (-len(raw) % PAGE_SIZE)
    struct.pack_into("<Q", raw, 16, len(raw))

    compressed = subprocess.run(["lz4", "-l", "-c"], input=bytes(raw), capture_output=True, check=True).stdout
    orig_boot = BOOT_BACKUP.read_bytes()
    header = bytearray(orig_boot[:PAGE_SIZE])
    struct.pack_into("<I", header, 8, len(compressed))
    struct.pack_into("<I", header, 12, 0)
    struct.pack_into("<I", header, 1580, 0)

    padded = compressed + b"\0" * (-len(compressed) % PAGE_SIZE)
    output_img.write_bytes(bytes(header) + padded)
    for f in (shim_o, probe_o, probe_elf, probe_bin, fw_obj, fw_embed_s):
        f.unlink(missing_ok=True)
    sha = hashlib.sha256(output_img.read_bytes()).hexdigest()
    print(f"Written {output_img}: {output_img.stat().st_size} bytes, SHA-256={sha}")

if __name__ == "__main__":
    main()
