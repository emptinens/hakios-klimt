<div align="center">

# HakiOS · klimt

XNU + iOS 27.0 on the Xiaomi 15T Pro, with its Mali-G925 GPU driven from scratch and Metal on top of it.

Experimental: a run lasts three minutes, then the phone restarts. Not a daily system.

![device](https://img.shields.io/badge/Xiaomi%2015T%20Pro-klimt-orange)
![soc](https://img.shields.io/badge/MT6991-Dimensity%209400%2B-blue)
![gpu](https://img.shields.io/badge/Mali--G925-CSF-purple)
![uapi](https://img.shields.io/badge/UAPI-panthor%201.0-brightgreen)

</div>

## Status

| | Part | State |
| :---: | --- | --- |
| ✅ | Boot | LK → shim → XNU (`xnu-12377.121.6`) → iOS 27.0 (24A437) → home screen |
| ✅ | CPU | 7 cores (one drives the display), up to 3.6 GHz with thermal steps; the CSSC instructions iOS 27 uses are emulated in the exception vector |
| ✅ | Storage | system image read from UFS; only the compiled shaders are written back and kept |
| ✅ | GPU | all 12 cores; own driver with panthor's UAPI, Mesa panfrost, up to 7 programs at once |
| 🟡 | Metal | the window server, WebKit, Notes, Photos and screenshot markup; other apps draw on the CPU |
| 🟡 | Speed | about 25 fps in use, 50 at best; the goal is 120. GPU work per frame and heat are the limits |
| 🟡 | Touch | Goodix over hardware SPI, 50 to 100 reads a second, one finger; some quick taps are missed |
| 🟡 | Dynamic Island | drawn as a plain pill; iOS does not enable the real one yet |
| 🟡 | Battery | level, current and temperature, read only |
| ❌ | USB | device mode for SSH is planned |
| ❌ | Audio | no sound |
| ❌ | Wi-Fi | no radio |
| ❌ | Backlight | not controlled |

Known problems: small glitches in some icons, `handwritingd`, `fileindexerd` and `promotedcontentd` crash and start again, the
phone gets warm.

### Measured

| Run | In use, average / best | Gaps over 35 ms | Slow shader compiles |
| --- | --- | --- | --- |
| boot_perf3, no saved shaders | 25 / 37 fps | 35 % | 204 (33 s) |
| boot_perf6, saved shaders | 24 / 51 fps | 19 % | 20 (2.4 s) |

From the kernel log of three-minute runs by hand; what was done in them differs.

GPU steps: [`hakios-klimt/plan.md`](hakios-klimt/plan.md).

## Stack

```
CoreAnimation / Metal.framework
  → HakiosMetal plug-in   components/metal                (Metal's shaders: AIR → NIR)
  → Mesa panfrost         → darwin-drm-mali
  → HakiosMali service    drivers/iokit/BoardMali.cpp
  → Mali driver           drivers/board/mali.c
  → Mali-G925
```

## Tutorial

### 0. What you need

- Linux host with this repo and the kernel tree beside it (`../xnu-12377-hakios`, made by the first build; `XNU_SRC` names
  another). No space in the path: XNU's makefiles cannot take one.
- iPhoneOS 16.5 SDK (`DARWIN_SDK`), clang and lld, `lz4`, `adb`, `fastboot`. `ldid`, or `tools/adhoc_sign.py` in its place for
  what needs no entitlements.
- The phone unlocked, rooted (for `adb su`), with a backup of its stock `boot_a`.
- The small image tree (`root26-darwin-tree`, from `darwin/userland/root26-darwin.sh` with `IOS` set) and the
  identity blob of your IPSW. Nothing of Apple's or the vendor's is in this repo.

### 1. Build the kernel

```sh
env DARWIN_SDK=/path/to/iPhoneOS16.5.sdk make kernel
echo $?                                    # must be 0
sha256sum ../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837   # must change after every edit
```

The drivers are in `drivers/`; `make kernel` copies them into the tree. A change made in the tree goes back with
`kernel/export.sh TREE`; do not edit both.

### 2. Build the user-space test (optional)

```sh
source darwin/userland/env.sh              # with IOS and DARWIN_SDK set
$DYN -framework IOKit -I drivers/iokit -o mali_uapi_test hakios-klimt/uapi/mali_uapi_test.c
ldid -S mali_uapi_test                     # or tools/adhoc_sign.py IN OUT
```

Put it in the small image's `bin/` and a line `/hakios/bin/mali_uapi_test` in its `etc/rc`, before
`exec /sbin/launchd.darwin`, so its output lands in the kernel log.

### 3. Pack the small image

```sh
python3 tools/apfs/mkapfs.py -z --plain fw -o small.apfs hakios=PATH/TO/TREE   # fw/ uncompressed
```

### 4. Build the boot image

```sh
python3 arch/arm64/boot/mkpayload.py -o build/images/klimt/klimt.payload \
    kernel=../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837 \
    system=flashboot.apfs ramdisk=small.apfs identity=identity.bin
python3 tools/make_klimt_boot.py           # writes and verifies hakios-klimt/boot_test.img
```

`flashboot.apfs` is the small boot root; iOS itself is read from the phone's UFS. The payload must hold the kernel, both images
and the identity. Never use `make image` (a
different, UEFI payload).

### 5. Flash and boot

```sh
adb reboot bootloader
fastboot flash boot_a hakios-klimt/boot_test.img
fastboot reboot
```

After 180 s (`loader_return_after=180`) the phone restarts by itself. Hold Volume Down for fastboot, flash your stock `boot_a`
and reboot into Android.

### 6. Read the result

```sh
adb shell "su -c 'cat /sys/fs/pstore/console-ramoops-0'" > run.log
grep -a "ok=" run.log
```

Worth a look:

- `hakios: SpringBoard: activation answered here`: SpringBoard's hooks are loaded. Without it the lock screen is dead.
- `mali: c4 ok=1` to `c6 ok=1`: the GPU's own tests.
- `MiniIOMobileFramebuffer: … frames in …` and `HakiosMali: stat`: the frame rate and the GPU's time, every 5 s.

Read verdicts from the whole log, never from a fragment.

### If it hangs

Wait the three minutes for the restart first: the log survives that, and usually not a forced power-off. If nothing happens, hold
Power 10–15 s, then Power + Volume Down for fastboot, and flash the stock `boot_a` back. Flashing writes `boot_a` only; a run
writes the shader cache to the free space behind the system image.

## Files

| Path | What |
| --- | --- |
| `drivers/board/mali.c` | GPU driver: power-up, firmware, MCU, self tests, kernel API |
| `drivers/iokit/BoardMali.cpp` | `HakiosMali` service (panthor UAPI) |
| `drivers/board/goodix_mtk.c`, `thp_position.h` | Touch: raw frames, and where the finger is |
| `components/metal/` | The Metal plug-in |
| `userland/userland/src/inject_sb.c` | SpringBoard's hooks: activation, lock screen, the pill |
| `arch/arm64/kernel/a64emu*` | The emulated instructions |
| `drivers/iokit/HakiosMaliUAPI.h` | How a program talks to it |
| `hakios-klimt/uapi/` | User-space test |
| `hakios-klimt/klimt_*` | Boot shim (display, UFS, XNU handoff) |
| `hakios-klimt/dumps/gpu/csprobe/` | On-phone probes of the stock driver's encodings |
| `tools/make_klimt_boot.py` | Boot image builder |
| `hakios-klimt/reports/` | Notes on the GPU, Metal, USB and Wi-Fi (in Russian) |

## Credits

Built on [HakiOS](README.hakios.md). References: Linux panthor, Mesa panfrost/genxml, Arm kbase. Our work is MIT;
what extends Apple's kernel or came from HakiOS is APSL 2.0 ([NOTICE.md](NOTICE.md)).
