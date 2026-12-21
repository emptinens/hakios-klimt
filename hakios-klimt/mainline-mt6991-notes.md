# mainline-mt6991 research notes

Source: https://github.com/liudaoziwa/mainline-mt6991 (shallow clone, HEAD `15f020092`).
Local clone: `/tmp/claude-1000/-home-sad--zeron-worktrees-hakios-warm-delta/876ed1e0-9359-4126-8c81-8b0012c90f99/scratchpad/mainline-mt6991`.
Nothing built or run. `build.sh`, `pack_boot.sh`, `gen_resmem.py`, `verify_dtb.py` not executed.
Paths are relative to the clone root.

## 0. Mismatches with our assumptions

- Target is **realme GT7 (RMX6688)**, not Xiaomi 15T Pro. `arch/arm64/boot/dts/mediatek/mt6991-realme-rmx6688.dts:23-26`; README line 1.
- Touch is **Synaptics TCM** (`synaptics,tcm-spi-hbp`, reset GPIO3, irq GPIO7, `:1465-1475`), not Goodix GT9916.
- Fuel gauge is **TI bq27541 @0x55 on i2c0**, 100 kHz (`:1073-1090`), not bq28z610. bq28z610 exists only in generic `drivers/power/supply/bq27xxx_battery_i2c.c:256,293`.
- Panel is `oplus,panel-ae031-p-3-a0026-dsi-vdo` (`:1510-1511`), driver `drivers/gpu/drm/panel/panel-ae031-dsi-vdo.c`. Name says video mode. Not confirmed cmd vs video.
- Display pipeline is not driven. Board header (`:5-11`): LK lights panel, kernel borrows framebuffer via simplefb, "no OVL/DSI/mmsys nodes". `&dsi0 { status = "okay" }` at `:1507-1508` only enables the node.
- I2C base `0x13190000` does not appear. I2C bases: i2c0 `0x13130000` (`mt6991.dtsi:412`), i2c1 `0x13930000` (`:427`), i2c5 `0x120a0000` (`:446`), i2c6 `0x13170000` (`:469`), scp_i2c1 `0x1cc40000` (`:506`).

## 1. Repo status

- Mainline fork: `Makefile:2-4` VERSION 7, PATCHLEVEL 3, SUBLEVEL 5 (v7.3.5 base plus local patches).
- Single board target. SoC base `mt6991.dtsi`; board files `mt6991-realme-*.dtsi`.
- README status table (`README.md`):
  - Speaker out: TFA9873 x2 on i2c6 (`0x34/0x35`), `SLAVE_ADDR1=0x94` fix (line 19). ADSP-INFRA power-off `-110` and TFA calibration still open (lines 19, 163).
  - WiFi MT6653 (connv3, PCIe HIF): scan, assoc, WPA2 work (line 23). Out-of-tree `drivers/misc/mediatek/connectivity/`.
  - SCP RV33 running, `freq=190`, IPI works (line 31).
  - Haptics AW86927 works (line 57). Fingerprint REE SPI transport up, userspace not done (line 56). Camera/ToF not ported (line 55).
  - USB host only, gadget off (line 64). DP alt mode not ported (line 63).
  - GPU panthor probe, render, DVFS 338-1612 MHz (line 18). GPU PD forced ALWAYS_ON (line 128).

## 2. GPU (Mali-G925 / panthor / GPUEB)

DT:
- `mt6991.dtsi:1016-1040` gpu@48000000, `reg = <0x0 0x48000000 0x0 0x480000>`, compatible `mediatek,mt6991-mali`, `arm,mali-valhall-csf`. Clocks `<&mfg_pd 0>, <&mfg_pd 1>`, `power-domains = <&mfg_pd>`.
- `mfg_pd` at `0x4b09fd00` (`mediatek,mt6991-gpufreq`). GPUEB mbox `0x4b09fd80` (`:964`). MFG PLLs `0x4b810000` (`:940`), `0x4b810400` (`:947`), `0x4b810800` (`:953`).
- `mt6991.dtsi:70`: dummy `vdd_gpu` regulator, real rails via GPUEB SPMI. Board `mali-supply` at `:822`.

Power domain driver `drivers/pmdomain/mediatek/mtk-mfg-pmdomain.c`:
- MT6991 variant `:805`, compatible `:1272`. Shares config with MT8196.
- `:1195` `GENPD_FLAG_OPP_TABLE_FW`. `:1198` `GENPD_FLAG_ALWAYS_ON` forced. README line 128 says this is protection, not finished low-power work: power-control waits on a mailbox IRQ that is unreliable in noirq.

panthor quirks:
- `drivers/gpu/drm/panthor/panthor_drv.c:1884-1888` `soc_data_mediatek_mt6991`: `asn_hash_enable = true`, `devfreq_uses_stack = true`, `asn_hash = {0xb, 0xe, 0x0}`. Match `:1891`.
- `panthor_gpu.c:82` writes `GPU_ASN_HASH(i)`. `:85` sets `GPU_L2_CONFIG_ASN_HASH_ENABLE` (BIT(24), `panthor_gpu_regs.h:61`). ASN hash refused for arch < 11 (`:76-77`).
- `panthor_gpu_coherency_set()` is generic, no MT6991 branch.

CSG / EP_REQ (your 2-slot problem):
- `panthor_fw.c:207` `#define MIN_CSGS 3`. Probe check `:1039-1041` ("Invalid number of control groups") fails if `group_num < 3` or `> MAX_CSGS` (31, `panthor_fw.h:12`).
- Slot count `panthor_sched.c:4127`: `num_groups = min_t(u32, MAX_CSGS, glb_iface->control->group_num)`. Stored `:4151`.
- EP_REQ write: `panthor_sched.c:~1435` `panthor_fw_csg_endpoint_req_set()`. Read `:1256-1262`. Bit fields `panthor_fw.h:167-172` (TILER bits 19:16, priority bits 31:28). Accessors `:487-495`.
- No MT6991-specific CSG, EP_REQ, GLB or suspend-buffer code in the tree. Suspend buffer alloc `panthor_fw.c:523` is generic.
- Unclear: whether MT6991 GLB setup differs from upstream. Check what `group_num` the FW reports.

## 3. I2C (mt65xx)

Driver `drivers/i2c/busses/i2c-mt65xx.c`.
- `mt6991_compat` `:587-599`: `.regs = mt_i2c_regs_v2`, `.slave_addr_ver = 1` ("MT6991 uses SLAVE_ADDR1 (0x94)"), `.max_dma_support = 36`, `.auto_restart = 1`, `.ltiming_adjust = 1`, `.apdma_sync = 1`, `.speed_ver = 1`.
- Match `:615`. Board overrides compatible on i2c0/1/5/6 (`mt6991-realme-rmx6688.dts:1073-1078`, `:950-953`, `:967-970`).
- v2 offsets `:236-265`: DATA_PORT `0x00`, SLAVE_ADDR `0x04`, **SLAVE_ADDR1 `0x94`** (`:239`), INTR_MASK `0x08`, INTR_STAT `0x0c`, **CONTROL `0x10`**, TRANSFER_LEN `0x14`, TIMING `0x20`, START `0x24`, IO_CONFIG `0x34`, **FIFO_ADDR_CLR `0x38`**, CLOCK_DIV `0x48`, SOFTRESET `0x50`, DEBUGSTAT `0xe4`, FIFO_STAT `0xf4`, DCM_EN `0xf88`.
- Address goes to 0x94 when `slave_addr_ver == 1` (`i2c-mt65xx.c:1437-1439`). Writing 0x04 makes i2c6 devices NAK (comment `:40-41`, README line 19).
- Your "CONTROL=0x38" is FIFO_ADDR_CLR. CONTROL is 0x10. Check the offset you read.
- Fuel gauge: board comment `:1081-1085` says bq27541 needs 100 kHz (times out at 400 kHz). No MT6991-specific fuel-gauge fix here. The 0xab garbage is not explained by this tree.

## 4. PMIF / SPMI / MT6379 / MT63xx

PMIF:
- `mt6991.dtsi:329` `spmi@1c018000`, compatible `mediatek,mt6991-spmi`, `mediatek,mt8196-spmi`. Clocks `pmif_sys`, `pmif_tmr`, `spmi_mst`.
- Driver `drivers/spmi/spmi-mtk-pmif.c`: `mt6991_pmif_arb` near `:667`, comment `:662` says same two-bus layout as before. RCS IRQ helpers `:530-560`. Regs `mt8195_regs[]` `:177` (`PMIF_SPI_MODE_CTRL = 0x0408`). Command types `PMIF_CMD_REG=1` `:26`, `PMIF_CMD_EXT_REG_LONG=3` `:28`.
- README line 54: mainline PMIF EXT_REG_LONG (16-bit address) times out for MT6373/MT6363, so the full regulator driver is off. Touch AVDD is raised by `mt6991-pmic-early` (`:387-391`, `:1490-1500`). Comment there: "failed to wait for SWINF_WFVLDCLR" on USID 5.

MT6379 charger `drivers/power/supply/mt6379_charger.c`:
- Regmap `:631-635`: `reg_bits = 16`, `val_bits = 8`, `max_register = 0x1ffff`. Init `:648` via `devm_regmap_init_spmi_ext`.
- Map from header `:14-30`: `0x70 CHG_STAT0` bit0 PWR_RDY; `0x121 CHG_STAT` bits[3:0]; `0x109 IBUS_AICR` = 100000 + val*25000 uA; `0x10f ICHG` = 300000 + val*50000 uA; `0x114 CHG_WDT` bit5 BUCK_EN, bit4 CHG_EN, bit3 WDT_EN; `0x108 CHG_TOP2` bit0 OTG boost; `0x135 HD_PP7` bit5 (released via test passcode `0x07`); `0x11c/0x11d` OTG voltage, `0x11e` OTG current.
- SPMI SID for MT6379 is not in the tree I checked. Unclear whether it is 0xe.
- Torch: `drivers/leds/leds-mt6379-torch.c`, README says works (line ~77 tool reference).
- eUSB2 repeater node `mt6991-realme-rmx6688.dts:884`.

## 5. UFS

- `mt6991.dtsi:573` `reg = <0 0x16810000 0 0x2a00>` (matches). IRQs SPI 320 (`:574`), SPI 329 (`:575`). Reset `MT8196_UFSAO_RST1_UFS_UNIPRO` (`:597`).
- Driver `drivers/ufs/host/ufs-mediatek.c`, header `ufs-mediatek.h`.
- Regs `:36-38`: `REG_UFS_EXTREG 0x2100`, `REG_UFS_MPHYCTRL 0x2200`, `REG_UFS_MTK_IP_VER 0x2240`.
- IP versions `ufs-mediatek.h:219-220`: `IP_VER_MT6991_A0 = 0x10460000`, `IP_VER_MT6991_B0 = 0x10470000`.
- Branch `ufs-mediatek.c:291` `if (host->ip_ver >= IP_VER_MT6991_A0)`.
- Clock scaling off: board comment says upstream lacks `ufs_sel_*` muxes and `dvfsrc-vcore`. Bootloader leaves HCI working.
- Unclear: MPHY init, link-up sequence. Not read in depth.

## 6. Display

DSI `drivers/gpu/drm/mediatek/mtk_dsi.c`:
- SoC node `mt6991.dtsi:800-812` dsi0 `0x32490000`, IRQ SPI 450, default disabled. Board `&dsi0` at `mt6991-realme-rmx6688.dts:1507`.
- `mt6991_dsi_driver_data` `:1557-1572`: `reg_cmdq_off = 0x400`, `reg_cmdq_con_off = 0x44`, `reg_vm_cmd_off = 0x110`, `reg_phy_base = 0x600`, `dsi_hstx_ckl_wc = 0x100`, `dsi_size_con = 0x2c`, `phy_timing_rate = 1168`, `has_shadow_ctl = false`, `has_size_ctl = true`, `cmdq_long_packet_ctl = true`, `support_per_frame_lp = true`, `poll_for_idle = true`.
- Bootloader match `:981-991`: `writel(0x00010000, DSI_HSTX_CKL_WC)` and `writel(0x91, dsi->regs + 0x104)`. Called at `:929-930` after enable.
- `mtk_dsi.c:1001` forces `DSI_START` bit16 (VM_CMD_START), which bootloader leaves set.

Panel:
- Node `mt6991-realme-rmx6688.dts:1510-1525`: `reset-gpios = <&pio 90>` (`:1513`), `vddio/vddr/vci` supplies.
- Driver `panel-ae031-dsi-vdo.c`: init/power-up `:678`, per-refresh tables `:49-55`, LPM `:619,654`, sleep `:658`.
- TE GPIO 89: not in the tree. Unclear.

OVL:
- `mt6991.dtsi:820-830`: no classic OVL. Canvas fetched by `OVL_EXDMA3` at `0x32860000`, feeding BLENDER1..6 / OUTPROC0, initialized by bootloader.
- `mtk_disp_ovl.c:52` `DISP_REG_OVL_ADDR_MT8173 0x0f40`. So 0x32860000 + 0xf40 = 0x32860f40 (matches your scanout reg).
- `mtk_drm_drv.c:354` `mt6991_mtk_ddp_main_routes` exists, but the board does not enable the DRM pipeline.

## 7. SPI6 and touch

- `mt6991.dtsi:918-932` spi6 `0x161d0000` (matches), `0x16640000` second bank, IRQ SPI 309, compatible `mediatek,mt8196-spi`, `mediatek,mt6991-spi`.
- Board `&spi6 { status="okay" }` at `mt6991-realme-rmx6688.dts:1460-1464`. `&spi3` at `:1427`. Pinmux `pinctrl_spi6` `:1227` GPIO81-84.
- Touch `touchscreen@0` `:1465`: `synaptics,tcm-spi-hbp`, `spi-max-frequency = <19000000>`. Coords `:1486-1499`.
- SPI3 fingerprint `pinctrl_spi3` `:1238`, `pinctrl_spi3_cs` `:1257`, used at `:1442-1443`.

## 8. Other

- Thermal LVTS `drivers/thermal/mediatek/soc_temp_lvts.c`: MT6991 enums `:6634-6678`, ID convert `:266`.
- cpufreq: no MT6991 string in `drivers/cpufreq/`. Unclear how CPU DVFS is wired.
- Clocks `drivers/clk/mediatek/mt6991/` (`clk-mt6991.c`, `clk-pll.c`, fmeter). MFG clocks `clk-mt8196-mfg.c`.
- Audio: AFE uses mt8196 driver (`mt6991.dtsi` audio comment).
- Vibrator: `awinic,aw8697_haptic` @ i2c5 0x5a, chip id 0x9270 = AW86927 (`dts:950-962`).
- Modem waits on SCP ready (README line 31).

## 9. Unclear / not verified

- Why EP_REQ echo is 0 on a 2nd CSG: no MT6991 logic here; depends on FW `group_num`.
- GPUEB IPI/mailbox message format: only the node is described.
- I2C at 0x13190000: not in tree.
- MT6379 SPMI SID: not confirmed.
- TE GPIO 89 and cmd vs video mode for panel ae031: not confirmed.
- Xiaomi 15T Pro touch and fuel gauge: this repo is RMX6688 only.
- UFS MPHY/link sequence details: not read.
