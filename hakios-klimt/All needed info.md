# Device & Porting Information: Xiaomi 15T Pro (`klimt`)

Reference UniXNU repository: https://github.com/emptinens/UniXNU-klimt

---

## 1. Device Identification
- **Marketing Name**: Xiaomi 15T Pro
- **Model Number**: 2506BPN68G
- **Device Codename**: `klimt`
- **SoC Platform**: MediaTek Dimensity 9400 (`mt6991`)
- **CPU Architecture**: ARM64 (ARMv8.2+ / ARMv9, 8 cores: 1x Cortex-X925, 3x Cortex-X4, 4x Cortex-A720)
- **RAM**: 12 GB LPDDR5X (Base: `0x80000000`, Size: `0x300000000`)
- **Android OS**: Android 15 (Kernel 6.6.118-android15-8, 4K pages)
- **Boot Image Header**: Version 4 (Android GKI boot v4)
- **Active Boot Slot**: `_a` (`/dev/block/sdc37`, 64 MiB)
- **Backup Image**: [boot_a.img](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/backup/boot_a.img)

---

## 2. Display & Screen Specifications (Display Thing)
- **Panel Identifier**: `panel-o12u-42-02-0a-dsc-cmd`
- **Panel Driver**: `o12u_42_02_0a_dsc_cmd,lcm`
- **Display Mode**: Command Mode with DSC (Display Stream Compression)
- **Resolution**: 1280 × 2772
- **Pixel Density**: ~447 DPI
- **Supported Refresh Rates**: 60 Hz, 90 Hz, 120 Hz, 144 Hz (Default active: 120 Hz)
- **Framebuffer Physical Base (`LK_FB_BASE`)**: `0xFC990000`
- **Framebuffer Size (`LK_FB_SIZE`)**: `0x3660000` (57,016,320 bytes / ~54.38 MiB)
- **Color Depth / Stride**: 32 bpp (ARGB/RGBA), Pitch: 5,120 bytes (1280 × 4)
- **DSI Controller**: `dsi0@32490000` (`mediatek,disp1_dsi0`, `mediatek,mt6991-dsi`)
  - Reg: `0x32490000`, size `0x1000`
  - Interrupt: `0x1C2` (GIC SPI)
- **Display Engine / Subsystem**: `dispsys-config@32000000` (`mediatek,mt6991-disp`)

---

## 3. Core Hardware Addresses & Memory Map

| Component | Physical Address Range | Description |
|---|---|---|
| **DRAM** | `0x80000000` – `0x380000000` | 12 GB System RAM |
| **LK Framebuffer** | `0xFC990000` – `0xFFFFFF00` | Reserved framebuffer memory (`mblock-15-framebuffer`) |
| **GICv3 Distributor** | `0x0C400000` (size `0x40000`) | GICv3 Distributor |
| **GICv3 Redistributor** | `0x0C440000` (size `0x200000`) | GICv3 Redistributor |
| **UART0** | `0x16000000` (size `0x1000`) | MT6577 8250 compatible serial port |
| **Watchdog (TOPRGU)** | `0x1C010000` (size `0x1000`) | MediaTek RGU watchdog timer |
| **Ramoops Console** | `0xAEC00000` (size `0x410000`) | PMSG: `0x200000`, Console: `0x200000` |
| **UFS 4.1 Host Controller** | `0x16810000` (size `0x2A00`) | UFSHCI controller (Storage LUN 2 / `sdc`) |

---

## 4. Dumps Saved in `hakios-klimt/dumps/`
- [phone.dts](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/phone.dts): Full decompiled live device tree (792 KB)
- [fdt.dtb](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/fdt.dtb): Raw FDT binary
- [cmdline.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/cmdline.txt): Android kernel bootargs
- [display_sysfs.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/display_sysfs.txt): DRM and SurfaceFlinger display dumps
- [cpuinfo.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/cpuinfo.txt): CPU architecture and clusters
- [iomem.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/iomem.txt): Physical I/O memory map
- [partitions.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/partitions.txt): Storage partitions
- [block_by_name.txt](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/block_by_name.txt): Symlinks in `/dev/block/by-name`
- [backup/boot_a.img](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/backup/boot_a.img): Raw 64 MiB backup of active `boot_a` partition
- [backup/boot_b.img](file:///home/sad/Desktop/hakios/hakios-klimt/dumps/backup/boot_b.img): Raw 64 MiB backup of inactive `boot_b` partition

---

## 5. Test Boot Image (`boot_test.img`)
- **File**: [boot_test.img](file:///home/sad/Desktop/hakios/hakios-klimt/boot_test.img)
- **Size**: 9,236,480 bytes (~8.81 MiB / 64 MiB partition limit)
- **Format**: Android Boot Image Header Version 4 (`header_version = 4`), Page size: 4096 bytes
- **Compression**: Legacy LZ4 (`0x184c2102`) required by MediaTek LK
- **SHA-256**: `0925ce03a1a393c6671ed8c1610612f2afcc9b7bef7049950afde06ce55c8783`
- **Contents**:
  - `klimt_shim` + `klimt_display`: ARM64 entry shim and C display driver with active EXDMA layer detection, cache flushing (`dc civac`), DISP mutex arming (`0x32020000`..`0x32C20000`), and DSI0 start pulsing (`0x32490000`).
  - `klimt.payload`: 17.8 MB XNUP archive containing `loader.efi`, Mach-O XNU kernel (`mach.development.bcm2837`), and boot arguments.
- **Display Test Pattern**:
  - Top 1/3 (rows 0–923): Apple Violet (`0xFF5856D6`)
  - Middle 1/3 (rows 924–1847): Pure White (`0xFFFFFFFF`)
  - Bottom 1/3 (rows 1848–2771): Apple Cyan (`0xFF0A84FF`)

---

## 6. Manual Flashing & Recovery (Slot A)

### Flashing the test kernel:
```bash
adb reboot bootloader
fastboot flash boot_a hakios-klimt/boot_test.img
fastboot reboot
```

### Observation:
- Upon LK decompressing the kernel, the display at `0xFC990000` paints the violet / white / cyan visual test pattern.
- Early boot markers are recorded into the persistent ramoops buffer at `0xAEC0F000`.

### Restoring Android backup:
```bash
# In fastboot mode:
fastboot flash boot_a hakios-klimt/dumps/backup/boot_a.img
fastboot reboot
```

### Reading ramoops log after rebooting to Android:
```bash
adb shell su -c "cat /sys/fs/pstore/console-ramoops-0"
```

