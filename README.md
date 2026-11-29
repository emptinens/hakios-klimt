<div align="center">

# HakiOS · klimt

**Apple's XNU kernel and iOS 16.5 user space on the Xiaomi 15T Pro, with its Mali GPU brought up from scratch**

![device](https://img.shields.io/badge/device-Xiaomi%2015T%20Pro%20(klimt)-orange)
![soc](https://img.shields.io/badge/SoC-MediaTek%20MT6991-blue)
![gpu](https://img.shields.io/badge/GPU-Mali--G925%20Immortalis%20(CSF)-purple)
![kernel](https://img.shields.io/badge/kernel-xnu--12377-lightgrey)
![status](https://img.shields.io/badge/GPU-user%20space%20submits%20work-brightgreen)

</div>

This is the klimt port of [HakiOS](README.hakios.md): Darwin's kernel booting on a MediaTek MT6991 (Dimensity
9400+) phone up to SpringBoard, and a driver for its Mali-G925 GPU, worked out from the stock Android driver with
Linux's panthor and Mesa as references. The goal is GPU-accelerated Metal for iOS's own CoreAnimation.

## Where the GPU is

Every line is a verdict read from a real boot's log (`ok=1` lines in the kernel's ramoops), not a hope.

| Stage | What runs on the phone | |
| --- | --- | :---: |
| MCU | The CSF firmware boots through GPUEB (`GLB_VERSION 3.10`) | ✅ |
| C1–C4 | Interface discovery, queue bind, first command stream, first compute shader | ✅ |
| C5 | Repeated submits on one stream; a suspended group resumed (RESUME, not START) | ✅ |
| H2 | Completion signals (`SYNC_ADD32`; this GPU rejects `SYNC_ADD64`) | ✅ |
| H3 / H4 | A second stream in the group; suspend/resume with a queue blocked mid-stream | ✅ |
| IRQ | JOB / MMU / GPU interrupts through the GICv3 | ✅ |
| C6 | A group on a user address space (AS1), page tables in ordinary wired memory | ✅ |
| UAPI | `HakiosMali` IOKit service: buffers, VM bind, groups, submit, wait — six jobs from a user program | ✅ |
| Next | panthor-exact requests and syncobjs → Mesa panfrost → OpenGL ES → Metal | ⏳ |

The full checklist and the plan: [`hakios-klimt/plan.md`](hakios-klimt/plan.md).

## How it fits together

```mermaid
flowchart TB
    CA["CoreAnimation · Metal.framework (iOS 16.5)"] --> PLUG["HakiosMetal plug-in (components/metal)"]
    PLUG --> MESA["Mesa panfrost + Valhall compiler"]
    MESA --> DRM["darwin-drm: DRM requests as IOKit calls"]
    TEST["mali_uapi_test"] --> SVC
    DRM --> SVC["HakiosMali service · drivers/iokit/BoardMali.cpp"]
    SVC --> DRV["Mali driver · drivers/board/mali.c<br/>MCU boot · CSG/CS scheduling · AS1 VM · IRQs"]
    DRV --> GPU["Mali-G925 MC12 (CSF, arch 13)"]
    classDef done fill:#1f6f43,color:#fff,stroke:#1f6f43
    classDef todo fill:#555,color:#fff,stroke:#555
    class TEST,SVC,DRV,GPU done
    class CA,PLUG,MESA,DRM todo
```

A submission is shaped as Linux's panthor does it: the user writes a command stream into its own buffer, the
kernel's ring for the queue gets a `CALL` of it and a `SYNC_ADD32` of the queue's sequence number. Each submission
starts on a fresh 256-byte window of the ring, because the command processor executes the window it prefetched.

## What is where

| Path | What |
| --- | --- |
| [`drivers/board/mali.c`](drivers/board/mali.c) | The GPU driver: power-up through GPUEB, firmware load, MCU boot, the self tests (C1–C6), the kernel API |
| [`drivers/iokit/BoardMali.cpp`](drivers/iokit/BoardMali.cpp) | The `HakiosMali` service and its user client |
| [`drivers/iokit/HakiosMaliUAPI.h`](drivers/iokit/HakiosMaliUAPI.h) | The requests, shared with user space |
| [`hakios-klimt/uapi/`](hakios-klimt/uapi) | `mali_uapi_test`, the user-space test of the service |
| [`hakios-klimt/klimt_*.c`, `klimt_shim.S`](hakios-klimt) | The boot shim LK starts: display, UFS, device tree, the XNU handoff |
| [`hakios-klimt/dumps/gpu/csprobe/`](hakios-klimt/dumps/gpu/csprobe) | On-phone probes that read the stock driver's command-stream encodings (GLES and Vulkan) |
| [`tools/make_klimt_boot.py`](tools/make_klimt_boot.py) | Builds `boot_test.img` (Android boot v4) around the shim and the payload |

## Building

```sh
env DARWIN_SDK=/path/to/iPhoneOS16.5.sdk make kernel
python3 arch/arm64/boot/mkpayload.py -o build/images/klimt/klimt.payload \
    kernel=../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837 \
    ramdisk=SMALL_IMAGE.apfs identity=IDENTITY.bin
python3 tools/make_klimt_boot.py          # -> hakios-klimt/boot_test.img, verified
```

Check before flashing that the kernel's sha256 changed and that the payload holds the kernel, the 4 MiB small
image and the identity. Never `make image`: that is a different (UEFI) payload.

## Running

```sh
adb reboot bootloader
fastboot flash boot_a hakios-klimt/boot_test.img
fastboot reboot
# back in Android (restore boot_a from your backup):
adb shell su -c "cat /sys/fs/pstore/console-ramoops-0" > run.log
grep -a "ok=" run.log
```

If the phone hangs: hold Power 10–15 s, then Power + Volume Down for fastboot, and flash your stock `boot_a` back.
Nothing here writes anything but `boot_a`.

## Credits and licence

Built on [HakiOS](README.hakios.md) (its kernel tree, loader, IOKit stand-ins and the Adreno Metal driver this port
follows). Linux's panthor driver, Mesa's panfrost/genxml and Arm's kbase were the references; no vendor binary or
firmware is in this repository.

Our work is MIT (`LICENSES/preferred/MIT`); what extends Apple's kernel and what came from HakiOS is APSL 2.0
(`LICENSES/other/APSL-2.0`). [NOTICE.md](NOTICE.md) has the list.
