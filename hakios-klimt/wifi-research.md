# Klimt (Xiaomi 15T Pro, MT6991) Wi-Fi bring-up: research and staged plan

Scope: read-only. Phone queried via `adb shell su -c` (reads of /proc, /sys, dmesg, /vendor). Dumps: `hakios-klimt/dumps/phone.dts`, `/home/sad/Desktop/adnroidd/` (dlkm.tar, logs/dmesg.txt, firmware), extracted .ko files in the scratchpad (`dlkm/vendor_dlkm/lib/modules/`). No writes, no WiFi toggling.
Tags: [E] = evidence seen on phone/dumps/repo (path or command given). [M] = from memory, not verified here.

## 0. Summary

- Radio is **MediaTek MT6653** (connac3 family, PCI vendor 0x14c3, device 0x6653), on **PCIe**, not on a Wi-Fi DSP. Stock driver is `wlan_drv_gen4m_6991_6653.ko` (MediaTek gen4m) with `conninfra.ko`, `connfem.ko`, `connscp.ko`, `connadp.ko`, `wmt_chrdev_wifi_connac3.ko`, `pcie_mediatek_gen3` (bound to root port). [E]
- **The repo's `drivers/board/wifi.c` is a Qualcomm WCN6750 (WPSS/SMEM/GLINK/QRTR/ath11k) stack. None of its chip code applies to MT6653.** Only the iOS-facing side is reusable: `drivers/iokit/BoardWLAN.cpp`, `drivers/board/sta.c` / `sys/board/sta.h`, `drivers/board/apple80211.c`, `drivers/board/lx.c` (link glue), `kernel/lx/src/lx_80211.c`, `kernel/lx/src/lx_wpa.c`. [E]
- Recommended path: write a **MediaTek MT6653 PCIe HIF + conninfra power-on** in a new `drivers/board/mt6653.c` (chip-specific), feed it into the existing `lx_*` / `sta` / `HakiosWLAN` glue. Do not reuse `wifi.c` / `wlfw.c` / ath11k. [E: header comments of wifi.c, wlfw.c, lx.c]
- Stock bring-up is ~8 s after boot (dmesg timestamps) and the sequence is fully logged in dmesg: a good oracle for each stage. [E]

## 1. Hardware

### 1.1 Chip identity [E]
- dmesg: `wlanSetChipEcoInfo: Chip ID[6653] Version[E1] HW[0x03040001] SW[0x00008a00]`.
- dmesg: `get chipid 0x1357:0x8a00:0xca01:0x1` (conninfra, early boot, t=0.35 s).
- dmesg: `connv3_clk_init_mt6991`, `connv3_plt_pmic_initial_setting_mt6991`, `connsys_scp_plt_data_init`, `conninfra_core_subsys_ops_reg`: conninfra is "connv3" (connectivity gen 3) for MT6991.
- A-die: `conninfra_spi_read_adie ... chip_ver = 0x66868a00` (GDL, GPS side) and clock PMIC `mt6685` (`mt6685-consys`, `mt6685-tb-clkbuf`, `mt6685-335clk`). [E]
- WiFi/BT share one conninfra. BT is over UART (`btmtk_uart_unify`, `btmtk_load_rom_patch_connac3`, `BT_RAM_CODE_MT6653_2g2a_1_hdr.bin`), WiFi over PCIe. Coex/GPS (`gps_drv_dl_v062`, `connscp`) also on conninfra. [E]

### 1.2 Device tree (phone.dts) [E]
- `consys: consys@40000000` (`phone.dts:12011`): `compatible = "mediatek,mt6991-consys"`, `emi-size = <0x2fa0000>`, `emi-addr = <0x0 0xe5c00000>`, `radio-support = "gps","mawd"`, `interrupts = <0x0 0x326 0x4 0x0>` (SPI 806, line 12017). Its `reg` list (bus-addressed, all 0x4000xxxx unless noted):
  - 0x40000000 (0x480), 0x40001000 (0x658), 0x40003000 (0x204), 0x4000e000 (0x124), 0x40011000 (0x138), 0x40012000 (0xbc), 0x40023000 (0x1000), 0x40041000 (0x128), 0x40042000 (0x324), 0x4004b000 (0x414), 0x4004d000 (0x41c), 0x40050000 (0x2000), 0x40060000 (0xbf8), 0x40070000 (0x7004)
  - 0x1002c000 (0xb04), 0x1c004000 (0x1000, the SPM power-controller), 0x1c011000 (0x918).
- `wifi: wifi@40000000` (`phone.dts:19039`): `compatible = "mediatek,wifi"`, `reg = <0x0 0x40000000 0x0 0x700000>` (7 MiB window on consys), `interrupts = <0x0 0x269 0x4 0x0>` (SPI 617; not seen in /proc, likely unused on PCIe [M]), `conninfra-emi-addr = <0x0 0xe5000000>`.
- `wifi_tx_cma`, `wifi_misc` nodes after it (line 19065, 19071).
- `pcie0: pcie@16910000` (`phone.dts:13820`), `pcie1` at 0x16940000 (13870). Root port 0000:00:00.0 is 14c3:68a0; device 0000:01:00.0 is 14c3:6653, class 0x028000. [E: /sys/bus/pci]
- `connv3: connv3 {` (`phone.dts:5660`).
- Rail/clock names: the DT does not name the MT6685 LDO for the radio; the stock driver gets it via conninfra's PMIC code (`connv3_plt_pmic_initial_setting_mt6991`, `POR_RST PD`). [E]

### 1.3 Register and memory map (live /proc/iomem) [E]
- `50000000-57ffffff : pcie@16910000` (the PCIe window; device BAR0 at 0x50000000, 2 MiB; BAR2 at 0x50200000, 32 KiB) [E: /sys/bus/pci/devices/0000:01:00.0/resource].
- `e5000000-e7f9ffff : reserved` (the consys EMI span, 0x2FA0000 = 47.6 MiB, equal to `consys emi-size`) [E].
- dmesg `OF: reserved mem`: `mblock-46-consys_wifi_emi` 0xe5000000 size 0xc00000 (12 MiB) and `mblock-47-consys_emi` 0xe5c00000 size 0xa00000 (10 MiB), `mblock-48` wifi-misc 0xe6600000 size 0xa0000. [E: phone.dts:2021-2030 and dmesg]
  - Anomaly: the mblock-47 size (10 MiB) is smaller than the consys node's emi-size (47.6 MiB) but the span matches the iomem range. Treat e5000000..e7f9ffff as the usable region; check with the driver before using the tail. [E]
- `1c004000-1c004fff : power-controller` (SPM), `1002c000` and `1c011000` as listed above. [E]
- `1c800000-1cb5ffff : scp_sram_base` (SCP, not consys). [E]

### 1.4 Interrupts [E]
- `/proc/interrupts`: `CONN_INFRA_BUS_TIMEOUT_IRQ` at Linux irq 838 (GICv3 Level). Matches DT SPI 806 (838 = 806 + 32 [M on the offset convention]).
- `wlan_drv_gen4m_6991_6653`: MSI, 32 vectors (`mtk_pcie_setup_msi: ret=32, u4MsiNum=32`); irq 677 used for the main ISR (`kalSetISRMask: irq 677`), 685-687 requested. Count 583 at boot. [E]
- PCIe PME/AER: irq 676 (`pcieport 0000:00:00.0: PME: Signaling with IRQ 676`). [E]
- conninfra's own IRQ: `irqNum of CONNSYS = 299` (dmesg, connv3_plt_pmic_initial_setting). [E]
- `mtk-pcie 16910000.pcie: group=1, hwirq=19, SET num=1`. [E]

### 1.5 Power and clock sequence (what the stock stack does) [E: dmesg order]
1. `mt6685-*` clock/PMIC drivers probe (t~0.98 s) before consys.
2. `mt635x-efuse pmic-ecid: failed to get efuse regmap` (t 2.7 s): consys reads efuse through the PMIC; this is a fail-soft message in stock.
3. `[mtk_conninfra_probe] init done` (t 3.44 s), `connv3_clk_init_mt6991`, `POR_RST PD`, `pinctrl dfd pin not init, skip`.
4. `clock_mng_register_device mt6685 ok`.
5. Wi-Fi probe (t 3.46 s): `emi_mem_init: type 4, emi pa=0xe5000000 size=0xc00000`, `halAllocHifMem WIFI_RSV_MEM_WFDMA`; first probe fails (`wifiTxCmaNonCacheSetup: dma_coherent 0`, ret -19). The real probe is at t 7.00 s.
6. `mtk_pci_probe: ioremap for device 0000:01:00.0[0], region 0x200000 @ 0x50000000`, `mt6653InitPcieInt: write 0x74=0x08021000` (t 7.05 s).
7. Power-off, then power-on (`connsys_power_event_notification: driver is not ready`, `wlanCheckWifiFunc: Wi-Fi power off done`) inside the probe.
- PCIe link: root port 5.0 GT/s current (16 GT/s max); device 5.0 GT/s at rest; ltssm reg 0x13026058 (`pcie link sta: 0x507`) [E: dmesg, /sys].
- Not verified: where the stock driver writes the MT6685 rail enables (ask the driver source [M]).

## 2. Stock driver stack on the phone

### 2.1 Modules [E]
Loaded (`lsmod`): `conninfra` (835584 B, used by gps_drv_dl_v062, btmtk_uart_unify, wlan_drv_gen4m_6991_6653), `connfem` (102400 B), `connscp` (81920 B), `connadp` (57344 B), `wlan_drv_gen4m_6991_6653` (10858496 B, 0 refs), `wmt_chrdev_wifi_connac3` (40960 B), `mddp` (depended by wlan), `pcie_mediatek_gen3` (depended by wlan), `mtk_pcie_smt`, `mtk-dvfsrc`, `aee_aed`, `cfg80211`, `mtk_disp_notify`, `pmic_lbat_service`, `mtk_mbraink_bridge`, `ccci_md_all`, `device-apc-mt6765`.
Files: `/vendor_dlkm/lib/modules/*.ko` (`/vendor/lib/modules` is a symlink to it).

### 2.2 Symbols that name the design [E: dmesg function names, strings in the .ko]
- HIF: `mt6653InitPcieInt`, `mtk_pci_probe`, `mtk_pcie_setup_msi`, `glBusSetMsiIrq`, `kalSetISRMask`, `mt6653ConfigWfdmaRxRingThreshold` (WFDMA rings), `halAllocHifMem`, `emi_mem_init`, `halGetRsvMemSizeRsvedByKernel`, `wifiTxCmaNonCacheSetup`.
- Firmware: `kalRequestFirmware`, `kalFirmwareOpen`, `wlanGetPatchInfoAndDownloadV2`, `wlanDownloadPatch`, `wlanDownloadDspFw`, `fwDlGetReleaseManifest`, `wlanPrintVersion`, `wlanRcvPhyActionRsp`, `wlanAccessCalibrationEMI`.
- MCU/EMI: `mt6653SetupMcuEmiAddr`, `nicCmdEventHostStatusEmiOffset`, `nicCmdEventLinkStatsEmiOffset`, `nicCfgChipCapStatsRegMontrEmiOffset`, `nicCfgGetSwSyncEMIOffset`, `fw_log_emi_refresh_common_header`, `fw_log_emi_sub_ctrl_init`.
- Power/SER: `connsys_power_event_notification`, `glReseProbeRemoveDone`, `wlanCheckWifiFunc` (SER = subsystem error recovery).
- conninfra: `connv3_*_mt6991`, `conninfra_core_subsys_ops_reg`, `connsys_coredump_init`, `connsys_scp_plt_data_init`, `conninfra_core_init`, `mtk_conninfra_probe`, `connsys_get_d_die_efuse_mt6991_gen`, `connsys_d_die_cfg_mt6991(_gen)`, `consys_hw_spi_read`.
- Ring/cmd: `wlanCfgSet`, `wlanCfgParse`, `rlmDomainSendPwrLimitCmd`, `wlanAdapterStart`.

### 2.3 Source public? [M]
gen4m is MediaTek's Linux Wi-Fi driver (`wlan_driver_gen4m`), GPL-compatible, in MediaTek/Android kernel mirrors and in the OEM kernel trees. Not fetched here (read-only, no network task). Exact file names below are from memory and need checking against a tree before use.

## 3. Firmware

### 3.1 Files the stock driver loads [E: dmesg lines with sizes from `ls -l /vendor/firmware`]
| File (on phone, /vendor/firmware) | Size | Loaded to | dmesg evidence |
|---|---|---|---|
| `wifi.cfg` | 3825 | host (config) | `kalRequestFirmware(): wifi.cfg OK` |
| `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin` | 382816 | chip addr 0x900000 (sec 0, 0x10740 B) and 0xe0010000 (sec 1, 0x4cf40 B) | `Patch download end[0]`, `FormatV2 num_of_regoin[2]` |
| `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` | 144828 | DSP (PHY) | `wlanDownloadDspFw: DSP download end[0]` |
| `WIFI_RAM_CODE_MT6653_2g2a_1.bin` | 1705292 | MCU RAM (not logged in detail) | `kalFirmwareOpen: ... done` |
| `txpowerctrl.cfg` | 21277 | host | `kalRequestFirmware(): txpowerctrl.cfg OK` |
| `conninfra.cfg` (17 B), `connfem.cfg` (0 B), `BT_FW.cfg` | | host | |
| `BT_RAM_CODE_MT6653_2g2a_1_hdr.bin` | 678001 | BT (UART) | `btmtk_load_rom_patch_connac3` |
Also present: `*_TESTMODE_*` variants (not used), `WIFI_RAM_CODE_MT6653_TESTMODE_2g2a_1.bin` (1423692).
Path: `/vendor/firmware` (dir `drwxr-xr-x root shell`), `firmware_class.path=/vendor/firmware,/odm/firmware` from the kernel command line [E].
Release manifest: `t-neptune-sp-mt6653-2510-tc8sp-MT6653_E1_ASIC_ROM_RAM_MOBILE_2G2A-20251223181044`; N9 FW version string printed empty; Tailer `20251223181707`, info `25:E1`. [E]

### 3.2 Where things land [E]
- The patch and RAM images are written through the PCIe BAR (host writes into chip address space, `wlanGetPatchInfoAndDownloadV2`), not into the EMI region. Verify with a read of the BAR later [M on the exact mapping].
- EMI (`0xe5000000`, 12 MiB) is shared control memory: `mt6653SetupMcuEmiAddr: base 0xe5000000, size 0xc00000`, `emi2 base 0xe6600000 size 0xa0000`. The firmware's own structures are put there: `fw log` at `[0 WF_MCU] base 0x1b4000`, `[1 WF_WM] base 0x1a8040`; `EMI offset=0xf81c8400`; calibration EMI at `0xf9610000` len `0x6c1dc`. [E]
- Calibration: `wlanAccessCalibrationEMI: No EMI restore data` -> `Calibration disabled.` (stock boots without cal data). [E]
- So: patch + DSP/PHY + RAM go over PCIe; EMI carries the MCU/host shared structures and logs; calibration EMI is a separate blob the firmware produces. [E inferred from ordering]

### 3.3 Fail/watch points [E]
- Non-fatal in stock: `halGetRsvMemSizeRsvedByKernel: get rsrv mem size failed(-22)` (x4, before PCIe), `wifiTxCmaNonCacheSetup: dma_coherent 0`, `efuse regmap` missing, `wlanCfgSet: WIFI CFG has no empty entry`.

## 4. Existing HakiOS code

### 4.1 drivers/board/wifi.c (4218 lines) [E]
- Header (lines 1-60): WCN6750 on Qualcomm WPSS (Hexagon DSP), SMEM, SMP2P, IPCC, RPMh/AOP mailbox, GLINK, QRTR, `qcom,wcn6750` DT node. Steps 1-16 (`wifi_step=N`), `wlfw.c` (WLFW QMI stand-in), `lx.c` (ath11k as the driver). None of this is MediaTek.
- Reusable only as pattern: step-by-step logging with `wifi_step` boot-args; "reads before writes" discipline; the `say`/`kept` log buffer (lines 183-330).
- Verdict: **do not port**. Replace with `drivers/board/mt6653.c` (new). The file's comment "The radio is a WCN6750" would be wrong for this phone.

### 4.2 drivers/board/wlfw.c (646 lines) and drivers/board/lx.c (665 lines), kernel/lx/ (~4.9k lines in src) [E]
- `lx.c` header: the stock Linux driver "ath11k compiled unmodified outside this tree on a layer that gives it the kernel interfaces it expects". `kernel/lx/src/lx_base.c` (1345), `lx_bus.c` (1020), `lx_80211.c` (2402), `lx_wpa.c` (642; WPA2 PBKDF2/HMAC/4-way handshake, verified against standards and an access point played with Python, per its header).
- For MediaTek: `lx_80211.c` (mac80211/cfg80211 surface, scan, join, station) and `lx_wpa.c` (host WPA2 crypto) are **reusable if the MT6653 driver is written against the `sys/board/lx.h` calls**. `lx_bus.c` is ath11k's bus (copy engines); not reusable. `wlfw.c` is ath11k-specific: drop.
- Caveat: `lx.c` says it links the driver object "when xnu-build.sh finds it". The MT6653 driver would be a second driver behind the same `lx_start()` path, or its own; decide first (see S3).

### 4.3 drivers/iokit/BoardWLAN.cpp (188 lines) [E]
- Registers the Darwin-facing objects only: `IO80211Controller` (named "HakiosWLANController") under the device tree `wlan` node (or platform), `IONetworkInterface` (HakiosWLAN) with `IO80211InterfaceRole = "Infrastructure"`, `IOInterfaceName` = BSD name (en0), `IOInterfaceType = 6` (IFT_ETHER), local MAC from `local-mac-address` on the `wlan` node (MobileGestalt). Entry point: `HakiosWLANStart(const char *interface, const uint8_t *address)`.
- The interface is made by `bsd/dev/board/net.c` via the BSD interface KPI; no user client (ioctl path).
- **Fully reusable unchanged**. Only needs the MAC (from MT6653 efuse / a board file) and the interface name.

### 4.4 Other iOS-facing pieces [E]
- `drivers/board/apple80211.c` (851 lines): answers SIOCGA80211 / SIOCSA80211 (wifid, Settings) in the kernel. Reusable.
- `drivers/board/sta.c` (491) + `include/board/sta.h`: the station boundary (scan, join asynchronous, events). Reusable; the chip side plugs in behind it.
- `drivers/board/bt_host.c` (720): Bluetooth host side; references the MediaTek BT port (`HakiOS's MediaTek port`, `Documentation/drivers.md:144`). BT is not in scope but shares conninfra.
- `include/board/qrtr.h`, `drivers/board/qrtr_frame.h`: QRTR (Qualcomm IPC). Not reusable for MT6653.
- `Documentation/drivers.md:174` already calls `wifi.c` a WCN6750 driver; keep consistent.

### 4.5 Userland [E]
- `userland/userland/src/wifipw_test.c`: wifid password flow test (made-up SSID `hakios-wifipw-test`). `net_test.m`. `userland/userland/launchd/wifi.plist`, `rc.jobs.wifipw`. All are iOS-side, reusable.
- Supplicant: no wpa_supplicant. wifid is the Darwin side; the supplicant role is `lx_wpa.c` (in-kernel) plus whatever the firmware does. There is no host daemon to port. [E: absence in tree]

### 4.6 Reusable vs chip-specific (summary)
- Reuse unchanged: `BoardWLAN.cpp`, `apple80211.c`, `sta.c`/`sta.h`, `net.c` glue, `lx_80211.c` (if the MT6653 driver follows the lx API), `lx_wpa.c`, userland tests.
- Reuse with edits: `lx.c` (its link to the driver object), `lx_base.c` (locks, sleep, memory, firmware file access: needs a MediaTek firmware-file backend).
- Chip-specific, new: all of `wifi.c`, `wlfw.c`, `lx_bus.c` (replace with a PCIe/WFDMA HIF), conninfra power-on and EMI, MCU command/event protocol, firmware download.

## 5. Staged plan (one boot per stage, each with a log verdict)

Each stage: a boot-arg `mt6653_step=N` (same pattern as wifi.c), stops after N, log line `MT6653 STEPn: <verdict>`. Reads before writes, as wifi.c does.

### S1: conninfra power-on, chip ID (reads first)
- Do: map consys regions (0x40000000 block, 0x1c004000 SPM, 0x1002c000, 0x1c011000) read-only; read chip ID register(s) via the consys path; check the stock order "reads before writes". Power-on requires the MT6685 rails and the SPM domain: write only after a read confirms the state. (Register offsets: from `connsys_d_die_cfg_mt6991` and the stock `connv3_*` code [M], need the .ko disassembly or the public gen4m/conninfra source.)
- Verdict: `S1 OK chip_id=0x6653 ver=E1 hw=0x03040001 sw=0x8a00` (exact values from the dmesg line in 1.1 to compare).
- Lines: ~400-600 (new `drivers/board/mt6653.c`, reuse `spmi.h`, `mmio.h`).
- Risks: a bus read to a powered-off consys hangs or raises `CONN_INFRA_BUS_TIMEOUT_IRQ` (irq 838). Reads before power-on can wedge; keep reads to the power-on/ready state. Clock PMIC (mt6685) not yet in HakiOS: check `drivers/board/` (grep showed no mt6685 or 0x1c004000 references). Second risk: the phone must not be left with a half-powered radio after an HakiOS panic; the stock boot resets on the next cold start, so test with `wifi_dirty`-style cleanup.

### S2: PCIe link + firmware into the chip, MCU start, read FW version
- Do: PCIe root port `pcie0@16910000` setup for device 0000:01:00.0 (BAR0 0x50000000 2 MiB, BAR2 0x50200000 32 KiB), MSI (32 vectors, PME 676 / main 677), then the patch (`WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin`: sections at 0x900000 and 0xe0010000), DSP/PHY (`WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin`), RAM (`WIFI_RAM_CODE_MT6653_2g2a_1.bin`), mapping EMI base `0xe5000000` to the MCU (`mt6653SetupMcuEmiAddr`), and read the patch-finish event.
- Verdict: `S2 OK patch_ver=<0x11223344 expected> manifest=<...> patch_finish=0`.
- The firmware files: read from /vendor/firmware via the HakiOS image loader (`drivers/board/image.c`, "a file of one of the RAM disks by path") [E]; the four files total ~2.2 MB (sizes in 3.1). Stage them in the RAM disk or the data partition.
- Lines: ~800-1000 (PCIe bring-up on the MediaTek gen3 controller is the hardest part: `pcie-mediatek-gen3` in the Linux tree [M]).
- Risks: PCIe needs the root port power and clocks (`pcie0_calibration`, `pcie_eint`, the ltssm link); the link is in a power-gated state until conninfra is on (S1). A wrong BAR window locks the bus. MSI mapping through the GIC/ITS on this SoC is unknown [M].

### S3: WFDMA rings, MCU command/event (get firmware capabilities)
- Do: WFDMA TX/RX rings in host memory (`halAllocHifMem`, `WIFI_RSV_MEM_WFDMA`, the `wifiTxCmaNonCacheSetup` path needs a coherent DMA region: `wifi_misc` 0xe6600000 0xa0000 and the TX CMA 0x2000000 offset) and the connac3 command protocol to the MCU (`nicCmdEventHostStatus`, `nicCmdEventLinkStats` EMI offsets). Ask the MCU for its capabilities (`feature set: 0x8489341a` in stock probe) and read the FW log stream (`fw_log_emi_*`).
- Verdict: `S3 OK feature_set=0x<..> fwlog=<n lines>` and the first command event with status 0.
- Lines: 1500-2500. This is the biggest stage: WFDMA queue layout, the 32-byte/64-byte command header, event IDs. Stock gen4m source is the reference [M].
- Risks: DMA address map (the SMMU for the PCIe device: the stock uses the 0xe5000000 EMI as PCI address? unknown [M]); cache coherency with a non-coherent device; the per-chip register map (MT6653 WFDMA offsets, from gen4m `chips/` [M]).

### S4: scan (print SSIDs)
- Do: MCU scan command over the S3 command path; the scan result events come back in the event rings; print SSIDs/BSSIDs/RSSI to the log (same policy as wifi.c's `wifi_scan=1`: other people's networks not kept in logs). Feed the results through `sta.c` (`sys/board/sta.h`) and `lx_80211.c` scan (already implemented for ath11k's API).
- Verdict: `S4 OK scan n_bss=<N>` plus up to 10 SSIDs.
- Lines: ~600 (MT6653 scan cmd/event structs; `lx_80211.c` does the 802.11 side).
- Risks: regulatory domain must be set before scanning (`rlmDomainSendPwrLimitCmd`, `txpowerctrl.cfg`); without `txpowerctrl.cfg` some channels are refused.

### S5: connect, open then WPA2
- Do: open auth+assoc first (MCU join/connect command), then WPA2: host supplicant with `lx_wpa.c` (PBKDF2, 4-way handshake; header says it is verified against the standards), install PTK/GTK via the MCU key command. Check for firmware offload of 4-way (connac3 firmware can offload; verify against gen4m's `wlanSendSetKey`-type commands [M]).
- Verdict: `S5 OK open: assoc status 0, dhcp-ready` (open); `S5 OK wpa2: 4way done, key installed`.
- Lines: ~500-800 (join command, key install, 802.11 management frames) + the `lx_wpa` glue (existing).
- Risks: key installation layout (MT6653 key-entry table); 4-way retransmit timing vs the MCU; `wifi_join` behaviour lives in `wifi.c` today and the join path (`hakios_wifi_network()`, `fw/network` file) is ath11k-based and must be redone.

### S6: data path to the iOS stack
- Do: TX/RX frames through WFDMA data rings, frame conversion 802.11 <-> Ethernet (`lx_station_send` and receive path exist in `lx.c` / `lx_80211.c`), into `HakiosWLAN` (BoardWLAN.cpp: `IONetworkInterface`) and `net.c` (en0). Block-ack and wide channel (stock: `wifi_ba`, `wifi_wide` in wifi.c's options; for MT6653 these are MCU/firmware features [M]).
- Verdict: `S6 OK en0 link up, ping gateway rtt=<ms>` (from userland `net_test`).
- Lines: ~800-1200 (rings to frames, RX interrupts via MSI 677, and lifecycle with `sta`).
- Risks: throughput (without block ack the link is ~1/5 of the rate, as wifi.c's comment says for the ath11k path); interrupt storms on MSI; suspend/resume.

### Totals and timing (estimate, my judgement)
- Lines of new code: roughly 4000-6000 (mt6653.c HIF + firmware + command layer), plus ~500 edits in `lx.c` and BoardWLAN (MAC), and ~300 lines of log/boot-arg plumbing. This is not a days-only task unless S3 lands fast.
- Time: S1-S2 in days each (one boot per try, 8-second stock timing is the reference). S3 is the long pole. S4-S6 after S3 in days each.

## 6. Open items to check next (read-only)
1. Whether the stock driver drives the MT6685 rail enables in `connv3_*_mt6991` (needs the gen4m/conninfra source or a .ko disassembly of `conninfra.ko`).
2. Exact MT6653 WFDMA register offsets (gen4m `chips/` or a `strings`/disassembly of `wlan_drv_gen4m_6991_6653.ko`; `mt6653InitPcieInt` writes 0x74 = 0x08021000).
3. Whether the BAR0 window (0x50000000) is the whole chip view or a remapped window (the patch is written to 0x900000 and 0xe0010000 [E]).
4. Whether `WIFI_RAM_CODE` lands in EMI or in chip memory (the stock log only says "DSP download end" for PHY_RAM, and "done" for RAM_CODE; a read of the BAR after load would settle it).
5. The wifi MAC address source on the phone (efuse vs `/mnt/vendor/nvdata`): `wifi.cfg` and `local-mac-address` on the stock `wlan` node: not checked.
6. Whether the phone's `wlan0` netdev is present now (`/sys/class/net` returned nothing in my read); stock state at this moment is not logged.

## 7. Sources used
- Phone (read-only): `/proc/iomem`, `/proc/interrupts`, `lsmod`, `/sys/bus/pci/devices/*`, `/sys/bus/pci/devices/0000:00:00.0/current_link_speed`, `dmesg` (copied to /data/local/tmp and removed), `ls -l /vendor/firmware`, `/vendor_dlkm/lib/modules`.
- Dumps: `hakios-klimt/dumps/phone.dts` (lines 2005-2034, 5660, 12011-12017, 13820, 19039-19071), `hakios-klimt/dumps/firmware_list.txt`, `/home/sad/Desktop/adnroidd/kernel/dlkm.tar` (extracted to scratchpad), `/home/sad/Desktop/adnroidd/logs/dmesg.txt` (grep only).
- Repo: `drivers/board/wifi.c` (1-182 header), `drivers/board/wlfw.c` (1-25), `drivers/board/lx.c` (1-30), `kernel/lx/src/lx_wpa.c`, `kernel/lx/src/lx_80211.c`, `kernel/lx/src/lx_base.c` (headers), `drivers/iokit/BoardWLAN.cpp` (whole), `drivers/board/sta.c`, `drivers/board/apple80211.c`, `drivers/board/bt_host.c` (headers), `Documentation/drivers.md`.
- Not read: the rest of wifi.c (3700 lines), lx_bus.c, lx_80211.c body, gen4m source (not available offline).
