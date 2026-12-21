# Wi-Fi (MT6653), PCIe Gen3 (`0x16910000`) и `connv3` (`conninfra`) на Xiaomi 15T Pro (`klimt`, MT6991)

**Цель исследования:** полный реверс-инжиниринг аппаратно-программного стека Wi-Fi на SoC **MediaTek Dimensity 9400+ (`MT6991`)** с combo-чипом **MediaTek `MT6653` (CONNAC3 / Wi-Fi 7)** для портирования нативного драйвера в **HakiOS (XNU + iOS 16.5)**.

Все выводы в данной серии отчётов основаны исключительно на прямом анализе:
- стоковых модулей ядра (`.ko`), извлечённых read-only с устройства `SERIAL` (`/vendor_dlkm/lib/modules` и initramfs `dumps/spmi/vr.lz4`);
- живых read-only дампов `/sys/bus/pci/devices/0000:00:00.0`, `0000:01:00.0`, `/proc/iomem`, `/proc/interrupts`, `lsmod`, `dmesg`;
- Device Tree (`hakios-klimt/dumps/phone.dts`);
- бинарников прошивок и конфигов `/vendor/firmware/`;
- исходного кода Wi-Fi glue в HakiOS (`drivers/{iokit/BoardWLAN.cpp,board/{sta.c,apple80211.c,lx.c,drivers.c,Kconfig}}`).

---

## Executive Summary (ключевые находки)

1. **Питание и сброс управляются через `conninfra.ko` (`connv3`) и GPIO контроллера PMIC MT6376P:**
   - В отличие от старых SoC, `MT6991` использует архитектуру **connv3** (узел DT `connv3@0`), а не legacy `consys@40000000` (отключён).
   - Аппаратные линии (`connv3_plt_pmic_initial_setting_mt6991`): `mt6376-gpio` (`<&pio 202 0>` = `FAULTB` на IRQ, `<&pio 201 0>` = `PMIC_EN`), pinctrl-состояния `connsys-pin-pmic-en-set`, `connsys-pin-pmic-faultb-default`, `connsys-pin-por-reset-trigger` / `done` (`GPIO 137`), `connsys-combo-gpio-init/pre-on/on`, `connsys-pin-dfd-*` (`GPIO 128`).
   - Тактирование: `co_clock_flag=1` (из `conninfra.cfg` и DT `co-clock = <1>`), плюс `connv3_ext_32k_on()`.

2. **PCIe Gen3 хост-контроллер (`pcie0@16910000`) и PHY (`pciephy0@16900000`) вынесены в `vr.lz4`:**
   - Модули `pcie-mediatek-gen3.ko` и `phy-mtk-pcie.ko` обнаружены и извлечены из `dumps/spmi/vr.lz4` (в `/vendor_dlkm` их нет).
   - Живое устройство на телефоне работает как мост `0000:00:00.0` (`14c3:68a0`, `0x50300000..0x50307fff`, `5.0 GT/s x1`, хотя DTS допускает Gen3 `max-link-speed = 3`) и endpoint **`0000:01:00.0` (`14c3:6653`)**.
   - Выделено **32 вектора MSI** (`irq 677..708`, GIC SPI/MSI `524288..524318`, `0x80000 + vec`), `dma_mask_bits = 36`.
   - `BAR0 = 0x50000000` (2 MiB, используется для CR + WFDMA + remap), `BAR2 = 0x50200000` (32 KiB).

3. **Адресация чипа `MT6653` гибридная (Static `bus2chip` + L1/L2 remap + Dynamic 512K):**
   - `mt6653_bus2chip_cr_mapping` содержит **79 статических записей** (`BAR0+0x000000..0x200000`), покрывающих WFDMA (`0x20024000 -> BAR0+0xd0000`), `CBTOP` (`0x70000000..7002ffff -> BAR0+0x1c0000..1f0000`), `CONN_HOST_CSR_TOP` (`0x7c050000/0x7c060000`), и т.д.
   - При отсутствии в статической таблице `kalDevRegWrite` использует **L1 remap** (`mt6653_pcie2ap_remap` через `0x2009500c` -> `BAR0+0x60000`, или `mt6653_pcie2ap_remap_cbtop` через `0x70026554` -> `BAR0+0x1c0000`, с трансляцией `0x7cxxxxxx -> 0x18xxxxxx`), либо **двухшаговый L2 remap** (`mt6653_ap2wf_remap` `0x830c0120`, `wf_base = 0x7c500000`).

4. **WFDMA и общая память EMI:**
   - Host TX: кольца `T0..T5` (`AP DATA0..5`, `0x20024300..350`), `T15` (`AP CMD`, `0x200243f0`), `T16` (`FWDL`, `0x20024400`), плюс 6 MD-колец (`T8..T12, T14`).
   - Host RX: `R4/R5/R6` (`AP DATA0..2`, `0x20024540..560`), `R7` (`AP EVT/TDONE`, `0x20024570`), `R8` (`AP ICS`, `0x20024580`), плюс 5 MD-колец (`R9..R13`).
   - Размер одного DMAD дескриптора — **16 байт** (поддержка 36-bit физического адреса в `DW3[3:0]`).
   - **EMI буферы**: `conninfra-emi-addr = 0xe5000000` (`12 MiB` = `0xc00000`), программируется в `0x20060d1c` (`base >> 16`) и `0x7c05b2e0` (`size`). Дополнительный `wifi_emi_cma` в `0xe5c00000` (`4 MiB`) и `emi_tx_cma` в `0xe7fa0000`. Статус прерываний может считываться прямо из EMI (`mt6653ReadIntStatusByEmi`).

5. **Прошивка, загрузка (FWDL) и команды управления (UniCmd):**
   - Три основных бинарника в `/vendor/firmware/`: `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin` (`382816` B, V2 patch с 2 секциями), `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` (`144828` B), `WIFI_RAM_CODE_MT6653_2g2a_1.bin` (`1705292` B, CONNAC3 tailer `____000000`).
   - Загрузка идёт через 64-байтовый `InitCmdTxd` в кольцо `T16 (FWDL)` с командами `0x05, 0x01, 0x00, 0x07, 0x10, 0x02, 0x04` (и `0x22..0x24` для DMA через EMI).
   - Рабочие команды управления (scan/BSS/StaRec/key) используют **48-байтовый `UniCmdTxd`** (`ucPktTypeID = 0xa0`) поверх кольца `T15 (AP CMD)` с TLV-форматом (`arSetScanReqTable`, `arSetBssInfoTable`, `arUpdateStaRecTable`).
   - TX-трафик использует **TXD v3** (`nic_txd_v3_compose`) и MSDU-токены (`halRxProcessMsduReport` / `halProcessToken`).

---

## Состав отчёта

| Файл | Содержание |
|---|---|
| [01-conninfra-pmic-gpio.md](../../../hakios-klimt/reports/wifi/01-conninfra-pmic-gpio.md) | `connv3` (`conninfra.ko`), MT6376P PMIC_EN/FAULTB/POR_RST GPIO, pinctrl, 32K clock, `conninfra.cfg`, `connfem` |
| [02-pcie-gen3-host-and-bar.md](../../../hakios-klimt/reports/wifi/02-pcie-gen3-host-and-bar.md) | PCIe Gen3 (`0x16910000`), PHY (`0x16900000`), `pextp0cfg_ao`, config space `00:00.0`/`01:00.0`, MSI 32 вектора, BAR0/BAR2 и L1/L2 remap |
| [03-wfdma-and-emi-memory.md](../../../hakios-klimt/reports/wifi/03-wfdma-and-emi-memory.md) | Регистры `WPDMA`, кольца `T0..T16` и `R4..R13`, 16B DMAD, EMI прерывания и раскладка памяти `0xe5000000..` |
| [04-firmware-download-protocol.md](../../../hakios-klimt/reports/wifi/04-firmware-download-protocol.md) | `mt6653_mcu_init`, форматы Patch V2 и RAM/PHY `____000000`, `InitCmdTxd` и последовательность `wlanDownloadFW` |
| [05-mcu-commands-and-datapath.md](../../../hakios-klimt/reports/wifi/05-mcu-commands-and-datapath.md) | `LowPowerOwn` (FW/DRV own), `UniCmdTxd` (48B) и TLV-таблицы, RX события, `nic_txd_v3_compose` и `halRxProcessMsduReport` |
| [06-hakios-mt6653-bringup-plan.md](../../../hakios-klimt/reports/wifi/06-hakios-mt6653-bringup-plan.md) | Маппинг на `BoardWLAN.cpp`, `sta.c`, `apple80211.c`, `drivers.c`, `lx.c` и поэтапный план `S1..S6` для `drivers/board/mt6653.c` |

---

## Инвентаризация выгруженных артефактов (`dumps/wifi/`)

Базовый каталог: `hakios-klimt/dumps/wifi/`

### Модули ядра (`modules/`)
- `wlan_drv_gen4m_6991_6653.ko` — основной Wi-Fi драйвер CONNAC3 (`gen4m`) для MT6991 + MT6653
- `wmt_chrdev_wifi_connac3.ko` — char-драйвер `/dev/wmtWifi` (управление `WIFI_MODE`, триггер `wlanOn`/`wlanOff`)
- `conninfra.ko` — драйвер питания, сброса, PMIC, pinctrl и тактирования `connv3`
- `connfem.ko` — Front-End Module (FEM/LNA/PA SKU & eLNA параметры из DT)
- `connadp.ko` — адаптерный слой connsys (`coredump`, shared API)
- `connscp.ko` — взаимодействие с SCP (Sensor/Connectivity Co-Processor)
- `mddp.ko` — Modem Direct Data Path (MD rings T8..T12/R9..R13)
- `mtk_pcie_smt.ko`, `spmi-mtk-mpu.ko`
- Извлечённые из `dumps/spmi/vr.lz4` в `modules/vr/`:
  - `pcie-mediatek-gen3.ko` — хост-контроллер `pcie0@16910000`
  - `phy-mtk-pcie.ko` — PHY `pciephy0@16900000`
  - `mt6685-core.ko` — PMIC/clock IC MT6685 (32K / XTAL / XO)

### Прошивки и конфигурации (`firmware/`)
- `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin` (`382 816` B)
- `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` (`144 828` B)
- `WIFI_RAM_CODE_MT6653_2g2a_1.bin` (`1 705 292` B)
- `wifi.cfg` (`3 825` B, `175` строк), `txpowerctrl.cfg` (`~21` KiB), `conninfra.cfg` (`17` B: `co_clock_flag=1`), `connfem.cfg` (`0` B)

### Живые дампы и дизассемблинг (`live/` и `dumps/wifi/*.txt`)
- `live/`: `pci_sysfs.txt`, `proc_iomem.txt`, `proc_interrupts.txt`, `dmesg_wifi.txt`, `lsmod.txt`, `modules_list.txt`, `firmware_dir.txt`, `all_relevant_kos.txt`, `kallsyms_pcie_6685.txt`, `kallsyms_pcie_gen3_6685.txt`
- Дизассемблинг/таблицы: `connv3_mt6991_dis.txt`, `connv3_core_hw_dis.txt`, `pcie_gen3_dis.txt`, `phy_pcie_dis.txt`, `wlan_mt6653_dis.txt`, `wlan_fw_dl_dis.txt`, `wlan_pci_hif_dis.txt`, `wlan_wpdma_dis.txt`, `wlan_connac3x_dis.txt`, `wlan_probe_emi_dis.txt`, `wlan_core_paths_dis.txt`, `wlan_extra_paths_dis.txt`, `unicmd_builders_dis.txt`, `mt6653_structs.txt`, `mt6653_tables.txt`.

---

## Чек-лист минимального bring-up Wi-Fi в HakiOS (`mt6653.c`)

- [ ] **Этап S1 (Power & Clocks):** Настроить GPIO `201` (`PMIC_EN=1`), `137` (`POR_RST` pulse), `128`, `130/131` (UART/combo pins) и включить 26M/32K (`connv3` последовательность).
- [ ] **Этап S2 (PCIe Gen3 Host):** Проинициализировать PHY `0x16900000`, MAC `0x16910000`, `pextp0cfg_ao@169b0000`, снять `PERST#`, дождаться Link Up (`+0x154 & (1<<8)`), настроить ATU окна (`0x50000000`), замапить `BAR0` (2 MiB) и 32 MSI-вектора.
- [ ] **Этап S3 (Chip Probe & EMI):** Взять `DRV_OWN` (`0x20060010 = 2`, проверка PCIe cfg `0x48c[14]`), дождаться `0x1d1e` в `0x7c05b160`, запрограммировать EMI `0xe5000000` (`12 MiB`) в `0x20060d1c`/`0x7c05b2e0`, поднять WFDMA кольца (`T15`, `T16`, `T0..T3`, `R4`, `R5`, `R7`, `R8`) с 36-bit DMA.
- [ ] **Этап S4 (FWDL):** Загрузить Patch (`WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin`) и RAM (`WIFI_RAM_CODE_MT6653_2g2a_1.bin` / `PHY_RAM_CODE`) через `T16` (`InitCmdTxd` 64B), выполнить `WIFI_START` (`0x02`) и дождаться статуса готовности (`0x04`).
- [ ] **Этап S5 (Control Path / STA):** Послать `UniCmd` `0x02` (`WsysFwBasicConfig`), `0x11` (`BssActivateCtrl`), `0x03` (`ScanReqV2`) и принимать события в `R7` (`UniEvent` `0x0e` ScanDone, RX beacon/probe-resp в `R4/R5`) -> пробросить в `hakios_sta_ops`.
- [ ] **Этап S6 (Data Path & Crypto):** Подключить `SetBssInfo` (`0x12`), `UpdateStaRec` (`0x13`), `InstallKey` (`0x07`), TX через `T0` с `TXD v3` и обработкой TX-done токенов из `R7` (`halRxProcessMsduReport`) -> связать с `HakiosWLANStart` / `BoardWLAN.cpp`.
