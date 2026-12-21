# USB-подсистема Xiaomi 15T Pro (`klimt`, MT6991 / Dimensity 9400+): Индекс и архитектура

Дата анализа: 2026-12-10  
Источник данных: live read-only ADB с устройства `SERIAL`, `dumps/phone.dts`, `dumps/iomem.txt`, `dumps/spmi/vr.lz4`, модули ядра в `dumps/usb/modules/`.

---

## 1. Краткое резюме (Executive Summary)

На платформе **MediaTek MT6991 (`klimt`)** активен только один контроллер USB — **SSUSB0** (`usb0@16701000`, Dual-Role DRD OTG), тогда как `ssusb1@16711000` и `ssusb2@16721000` отключены (`status = "disabled"` в `dumps/phone.dts`).

Ключевые архитектурные особенности `klimt`, критичные для портирования в HakiOS (XNU):

1. **eUSB2 вместо классического 3.3V USB2 PHY**: SoC-контроллер USB2 PHY (`u2phy0@16730000`) работает в режиме **eUSB2** и физически подключён к внешнему повторителю **MT6379 eUSB2 Repeater** (`SPMI slave 0x0e`, базовый адрес `0xd00`), который преобразует eUSB2 в стандартные сигналы D+/D- на разъёме Type-C. Вторая прописанная в DT ветка (NXP PTN3222 на `i2c6 @ 0x4f`) на этой плате не используется (`lsmod`: `phy_mtk_mt6379_eusb2_repeater` `refcnt=1`, `phy_mtk_nxp_eusb2_repeater` `refcnt=0`).
2. **Единый PMIC/TCPC/Charger/eUSB2-повторитель — MT6379 (`SPMI 0x0e`)**: один и тот же чип MT6379 через `spmi@1c01a000` отвечает за Type-C CC/PD (`0x400..0x5ff`), BC1.2/DPDM и 5V OTG boost (`0x108..0x11f`, `0x600..0x607`), а также за eUSB2 repeater (`0xd00..0xdff`). В HakiOS уже есть `drivers/board/mtk_pmif.c` (пока только чтение `hakios_pmif_read`) и `pmif_spmi_write8` внутри `goodix_mtk.c`.
3. **Разделение MAC-устройства (MTU3) и хоста (xHCI) через IPPC**:
   - **Device Mode**: `mtu3` (`mac = 0x16701000`, `ippc = 0x16703e00`, GICv3 INTID `631`). Использует QMU с 16-байтными дескрипторами GPD в **36-битном DMA-режиме** (`MISC_CTRL` bit 31). В DT для device-режима стоит ограничение `maximum-speed = "high-speed"`.
   - **Host Mode**: `xhci0` (`0x16700000`, GICv3 INTID `632`), управляется через `xhci-mtk-hcd-v2.ko` и зависит от подачи 5V VBUS от `mt6379-usb-otg-vbus` (`0x108` bit 0).
4. **Аппаратный переключатель ориентации и DP Alt-Mode (`usb_dp_selector`)**: регистр `0x1002d600` (`uds-ver = 2`) управляет мультиплексированием линий USB3/DP (`bit 18` = инверсия CC1/CC2, `bit 19` = DP enable), плюс `phy_set_mode_ext` перекалибрует RX/TX `u3phy0` под ориентацию (`submode 7` нормальная / `submode 8` перевёрнутая).
5. **Обязательная связка питания/тактирования перед доступом к MMIO**: без включения SPM power domains `ssusb-p0` (`0x1c004e1c`) и `ssusb-dp-phy-p0` (`0x1c004e18`), снятия bus protection (`scpsys_bus@1c00d000`), включения VLP/CKSYS тактов и разблокировки `hwrscs_vers = 2` (`0x16790000` + `0x70..0x8c`), чтение/запись регистров MAC (`0x16701000`) или xHCI (`0x16700000`) приведёт к зависанию шины (SError). На холодном старте после загрузчика (`lk` / fastboot) часть этих доменов и USB2 в Device Mode уже активна, что существенно упрощает ранний Device Mode bring-up в HakiOS.

---

## 2. Структурная схема связей на плате `klimt`

```text
                      +-----------------------------------+
                      |   MT6991 SoC (AP)                 |
                      |                                   |
  +-------------+     |  +-------------+   +-----------+  |
  | xhci0       |     |  | IPPC        |   | MTU3 MAC  |  |
  | 0x16700000  |<--->|  | 0x16703e00  |<->| 0x16701000|  |
  | GIC 632     |     |  +------+------+   +-----+-----+  |
  +------+------+     |         |                |        |
         |            |         +-------+--------+        |
         |            |                 |                 |
         |            |     +-----------v-----------+     |
         |            |     | XS-PHY (phy-mtk-xsphy)|     |
         |            |     | u2phy0: 0x16730000    |     |
         |            |     | u3phy0: 0x16773000/400|     |
         |            |     +-----+-----------+-----+     |
         |            |           | eUSB2     | USB3 TX/RX|
         |            +-----------+-----------+-----------+
         |                        |           |
  +------v------------------------v-+   +-----v-------------------+
  | SPMI PMIF (0x1c01a000)          |   | usb_dp_selector         |
  | Slave 0x0e: MT6379              |   | 0x1002d600 (uds-ver=2)  |
  |  - 0xd00..0xdff: eUSB2 Repeater |   | bit18: swap, bit19: DP  |
  |  - 0x400..0x5ff: Type-C / TCPC  |   +-----------+-------------+
  |  - 0x108..0x11f: OTG 5V Boost   |               |
  |  - 0x600..0x607: BC1.2 / DPDM   |               |
  +---------------+-----------------+               |
                  | D+/D-, CC1/CC2, VBUS            | SSTX/SSRX
                  v                                 v
             +-------------------------------------------+
             |              USB Type-C Port              |
             +-------------------------------------------+
```

---

## 3. Карта MMIO, SPMI и прерываний

### 3.1. Диапазоны MMIO (`dumps/phone.dts`, `dumps/iomem.txt`)

| Блок | Базовый адрес | Размер | Имя / Назначение | DT-узел / Файл |
|---|---:|---:|---|---|
| **xHCI0** | `0x16700000` | `0x1000` | Хост-контроллер xHCI (`mediatek,mtk-xhci`) | `xhci0@16700000` |
| **MTU3 MAC** | `0x16701000` | `0x2e00` | MAC устройства, EP0/EPn, QMU (`mac`) | `usb0@16701000` (`0x16701000..0x16703dff`) |
| **SSUSB IPPC** | `0x16703e00` | `0x0100` | IP Power/Clock/Port Control (`ippc`) | `usb0@16701000` (`0x16703e00..0x16703eff`) |
| **U2PHY0 (eUSB2)** | `0x16730000` | `0x0400` | USB2 T-PHY порт 0 (`u2port0`) | `u2phy0@16730000` (`0x16730000..0x167303ff`) |
| **U3PHY0 SIF** | `0x16773000` | `0x0200` | USB3 PHY общая часть + `phyd`/аналог | `u3phy0@16773000` (`0x16773000..0x167731ff`) |
| **U3PHY0 Port0** | `0x16773400` | `0x0500` | USB3 P0 регистры (`u3port0`) | `u3phy0@16773000` (`0x16773400..0x167738ff`) |
| **usbcfg_ao_mbist** | `0x16781000` | `0x1000` | `mediatek,usb-mbist` (ожидание idle `+0x34`) | `syscon@16781000` |
| **usbcfg_ao_clk** | `0x16790000` | `0x1000` | `mediatek,clkgate` (`+0x0` сброс, `+0x70..0x8c` HWRSCS) | `syscon@16790000` |
| **usbwkcfg_ao_clk** | `0x167a0000` | `0x1000` | `mediatek,syscon-wakeup` (`reg=0x200`, ver `0x69`) | `syscon@167a0000` |
| **usb_dp_selector** | `0x1002d600` | `0x0004` | Переключатель USB3/DP (`uds-ver=2`) | `usb-dp-selector@1002d600` |
| **cksys** | `0x10000000` | `0x0800` | Top clock muxes (`+0xb0/b4/b8`, `0x1cc`, `0x274`) | `syscon@10000000` (`phandle 0x31`) |
| **vlp_cksys** | `0x1c016000` | `0x1000` | VLP clock muxes (`+0x90/94/98`, `0x254`, `0x3a0`) | `syscon@1c016000` (`phandle 0x2f`) |
| **scpsys (SPM)** | `0x1c004000` | `0x1000` | Power domains (`+0xe18` u3, `+0xe1c` u2) | `syscon@1c004000` (`phandle 0x25`) |
| **scpsys_bus** | `0x1c00d000` | `0x1000` | Bus protection (`+0xd8/dc/e0/208`) | `syscon@1c00d000` (`phandle 0x3d`) |
| **efuse** | `0x13260000` | `0x1000` | Калибровочные ячейки U2/U3 PHY (`0x1c4..0x1d8`) | `efuse@13260000` |
| **SPMI PMIF** | `0x1c01a000` | `0x0900` | Доступ к MT6379 (`slave 0x0e`) | `spmi@1c01a000` |

### 3.2. Таблица прерываний (`phone.dts` + `/proc/interrupts`)

| Устройство | Описание в DT / Шина | GIC SPI / Sub-IRQ | GICv3 INTID | Тип | Счётчик на телефоне (`sysfs_usb.txt`) |
|---|---|---:|---:|---|---:|
| `16701000.usb0` (MTU3) | `interrupts = <0x00 0x257 0x04 0x00>` | SPI `0x257` (599) | **631** | Level High | 18102 (`mtu3`) |
| `16700000.xhci0` | `interrupts = <0x00 0x258 0x04 0x00>` | SPI `0x258` (600) | **632** | Level High | (в host mode) |
| `mt6379_typec` (TCPC) | SPMI `0x0e`, `interrupts = <0x78>` | `0x78` (120) | через SPMI RCS/IRQ | Edge | 16589 (`mt6379-0-0e 120`) |
| `mt6379_eusb2_repeater` | SPMI `0x0e @ 0xd00`, `interrupts = <0x7e>` | `0x7e` (126) | через SPMI RCS/IRQ | Edge | (`mt6379-0-0e 126`) |
| `mt6379_chg` (BC1.2/OTG) | SPMI `0x0e` | sub-IRQs MT6379 | через SPMI RCS/IRQ | Edge | (`fl_bc12_dn`, `fl_otg_*`) |

---

## 4. Состояние работающего телефона (`SERIAL`)

Из read-only дампов `dumps/usb/sysfs_usb.txt` и `dumps/usb/sysfs_usb_extra.txt`:
- **Активная роль и режим**: `/sys/devices/platform/soc/16701000.usb0/`: `mode=1` (device), `role_mode=2`, `saving=0`, `max_speed=high-speed`, `u3_lpm=1`, `host_dev=0`.
- **Gadget (`/config/usb_gadget/g1`)**: `idVendor=0x2717`, `idProduct=0xff08`, `UDC=16701000.usb0`, активная функция `f1 -> ffs.adb` (в доступных функциях также есть `ncm.gs6`, `mtk_rndis.gs4`, `acm.gs0..3`, `mass_storage.usb0`, `hid.gs0`).
- **Модули (активные по `lsmod`)**: `mtu3`, `xhci_mtk_hcd_v2`, `phy_mtk_xsphy`, `phy_mtk_mt6379_eusb2_repeater` (`refcnt=1`), `phy_mtk_nxp_eusb2_repeater` (`refcnt=0`), `tcpc_mt6379`, `tcpc_class`, `extcon_mtk_usb`, `rt_pd_manager`, `usb_dp_selector`, `mux_switch`, `mt6379_chg`, `usb_meta`, `usb_offload`, `usb_boost`.

---

## 5. Навигация по отчётам

1. [01-ssusb-ippc-clocks-power.md](01-ssusb-ippc-clocks-power.md) — SSUSB обёртка, IPPC (`0x16703e00`), `hwrscs_vers=2`, `usb_mbist`, `scpsys_bus`, такты (`vlp_cksys`/`cksys`), SPM power domains (`0x1c004e18/1c`) и wakeup.
2. [02-mtu3-device-qmu.md](02-mtu3-device-qmu.md) — Device-контроллер MTU3 (`0x16701000`), QMU/36-bit GPD DMA, EP0/EPn, ISR, `force_vbus`/`force_mode`.
3. [03-xhci-host.md](03-xhci-host.md) — Host-контроллер xHCI (`0x16700000`), `xhci-mtk-hcd-v2`, quirks (`0x200010`), включение хоста, LPM и suspend/resume.
4. [04-tphy-eusb2-repeater-mux.md](04-tphy-eusb2-repeater-mux.md) — XS-PHY U2/U3 (`0x16730000`, `0x16773000`), eFuse калибровка, MT6379 eUSB2 Repeater (`0xd00`), NXP PTN3222, `usb_dp_selector` (`0x1002d600`) и `mux_switch`.
5. [05-typec-tcpc-pd-vbus.md](05-typec-tcpc-pd-vbus.md) — MT6379 TCPC (`0x400..0x5ff`), CC/polarity/VCONN/VBUS ADC, `extcon-mtk-usb`, `rt_pd_manager`, 5V OTG boost (`0x108/11e/11f`) и DPDM/BC1.2 (`0x600..0x607`).
6. [06-hakios-usb-bringup-plan.md](06-hakios-usb-bringup-plan.md) — Пошаговый инженерный план bring-up USB в HakiOS: Device Mode (`CDC-NCM`/`ECM`/`RNDIS` поверх `en0` / `usbmuxd`) vs Host Mode (`IOUSBHost`), недостающие примитивы (SPMI write), минимальные последовательности и чеклист.
