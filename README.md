<div align="center">

# HakiOS · klimt

XNU + iOS 16.5 on the Xiaomi 15T Pro, with its Mali-G925 GPU driven from scratch.

![device](https://img.shields.io/badge/Xiaomi%2015T%20Pro-klimt-orange)
![soc](https://img.shields.io/badge/MT6991-Dimensity%209400%2B-blue)
![gpu](https://img.shields.io/badge/Mali--G925-CSF-purple)
![uapi](https://img.shields.io/badge/UAPI-panthor%201.0-brightgreen)

</div>

## Status

| | Part | State |
| :---: | --- | --- |
| ✅ | Boot | LK → shim → XNU → iOS 16.5 → SpringBoard |
| ✅ | CPU | 7 cores (one drives the display), FDVFS 2.0–2.6 GHz, GICv3 interrupts |
| ✅ | Storage | system image read from UFS |
| ✅ | Display | composited by the GPU (OpenGL ES, no vsync from the panel yet) |
| ✅ | Touch | Goodix, polled over bit-banged SPI, ~40 Hz |
| 🟡 | GPU | driver, panthor UAPI, Mesa, OpenGL ES 3.1; CoreAnimation draws through it; Metal next |
| 🟡 | Battery | level only |
| ❌ | Audio | no sound |
| ❌ | Wi-Fi | no radio |
| ❌ | Backlight | not controlled |

GPU steps: [`hakios-klimt/plan.md`](hakios-klimt/plan.md).

## Stack

```
CoreAnimation / Metal.framework
  → HakiosMetal plug-in → Mesa panfrost → darwin-drm      (to do)
  → HakiosMali service    drivers/iokit/BoardMali.cpp     (done)
  → Mali driver           drivers/board/mali.c            (done)
  → Mali-G925
```

## Tutorial

### 0. What you need

- Linux host with this repo at `~/Desktop/hakios` and the kernel tree beside it (`../xnu-12377-hakios`, made by
  the first build).
- iPhoneOS 16.5 SDK (`DARWIN_SDK`), `ldid`, `adb`, `fastboot`.
- The phone unlocked, rooted (for `adb su`), with a backup of its stock `boot_a`.
- The small image tree (`root26-darwin-tree`, from `darwin/userland/root26-darwin.sh` with `IOS` set) and the
  identity blob of your IPSW. Nothing of Apple's or the vendor's is in this repo.

### 1. Build the kernel

```sh
cd ~/Desktop/hakios
env DARWIN_SDK=/path/to/iPhoneOS16.5.sdk make kernel
echo $?                                    # must be 0
sha256sum ../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837   # must change after every edit
```

The GPU driver is `drivers/board/mali.c`; `make kernel` copies it into the tree.

### 2. Build the user-space test (optional)

```sh
source darwin/userland/env.sh              # with IOS and DARWIN_SDK set
$DYN -framework IOKit -I drivers/iokit -o mali_uapi_test hakios-klimt/uapi/mali_uapi_test.c
ldid -S mali_uapi_test
```

Put it in the small image's `bin/` and a line `/hakios/bin/mali_uapi_test` in its `etc/rc`, before
`exec /sbin/launchd.darwin`, so its output lands in the kernel log.

### 3. Pack the small image

```sh
python3 tools/apfs/mkapfs.py -z --plain=fw -o small.apfs hakios=PATH/TO/TREE   # 4 MiB, fw/ uncompressed
```

### 4. Build the boot image

```sh
python3 arch/arm64/boot/mkpayload.py -o build/images/klimt/klimt.payload \
    kernel=../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837 \
    ramdisk=small.apfs identity=identity.bin
python3 tools/make_klimt_boot.py           # writes and verifies hakios-klimt/boot_test.img
```

The payload must hold the kernel, the 4194304-byte small image and the identity. Never use `make image` (a
different, UEFI payload).

### 5. Flash and boot

```sh
adb reboot bootloader
fastboot flash boot_a hakios-klimt/boot_test.img
fastboot reboot
```

When the run is over, go back to Android: Power + Volume Down into fastboot, flash your stock `boot_a`, reboot.

### 6. Read the result

```sh
adb shell "su -c 'cat /sys/fs/pstore/console-ramoops-0'" > run.log
grep -a "ok=" run.log
```

Expect `c4 ok=1` … `c6 ok=1`, `c5 irq ok=1`, `mali-uapi2: ok=1`. Read verdicts from the whole log, never from
a fragment.

### If it hangs

Hold Power 10–15 s, then Power + Volume Down for fastboot, and flash the stock `boot_a` back. Only `boot_a` is
ever written.

## Files

| Path | What |
| --- | --- |
| `drivers/board/mali.c` | GPU driver: power-up, firmware, MCU, self tests, kernel API |
| `drivers/iokit/BoardMali.cpp` | `HakiosMali` service (panthor UAPI) |
| `drivers/iokit/HakiosMaliUAPI.h` | How a program talks to it |
| `hakios-klimt/uapi/` | User-space test |
| `hakios-klimt/klimt_*` | Boot shim (display, UFS, XNU handoff) |
| `hakios-klimt/dumps/gpu/csprobe/` | On-phone probes of the stock driver's encodings |
| `tools/make_klimt_boot.py` | Boot image builder |

## Credits

Built on [HakiOS](README.hakios.md). References: Linux panthor, Mesa panfrost/genxml, Arm kbase. Our work is MIT;
what extends Apple's kernel or came from HakiOS is APSL 2.0 ([NOTICE.md](NOTICE.md)).
