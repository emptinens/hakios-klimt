# Физический уровень: XS-PHY (USB2/USB3), eUSB2-повторитель MT6379 и `usb_dp_selector`

Источники доказательств: `dumps/phone.dts` (L1095–1130, L3750–3905, L11010–11224), `dumps/usb/sysfs_usb.txt`, `dumps/usb/disasm_xsphy.txt`, `dumps/usb/disasm_eusb2_rptr.txt`, `dumps/usb/disasm_nxp_eusb2.txt`, `dumps/usb/disasm_usb_dp_selector.txt`, `dumps/usb/disasm_mux_switch.txt`.

---

## 1. XS-PHY (`phy-mtk-xsphy.ko`)

`mtk_xsphy_probe` парсит два дочерних порта под родительскими узлами `u2phy0@16730000` и `u3phy0@16773000`:
- **`u2phy0` (`0x16730000`, длина `0x400`)**: `phys = <0x146 0x147>` — цепочка PHY-повторителей eUSB2 (`0x146` NXP i2c6, `0x147` MT6379 SPMI). На `klimt` активен именно **`0x147` (`mt6379_eusb2_repeater`)** (`lsmod`: `phy_mtk_mt6379_eusb2_repeater` `refcnt=1`, `phy_mtk_nxp_eusb2_repeater` `refcnt=0`).
- **`u3phy0` (`0x16773000` SIF `0x200` + `0x16773400` Port0 `0x500`)**: `mediatek,src-ref-clk-mhz`, `mediatek,src-coef`, eFuse калибровочные ячейки из `efuse@13260000`.
- Оба PHY используют такт `"ref"` (`clk26m` 26 МГц).

### 1.1. Регистры `u2port0` (`base = 0x16730000`)

| Смещение | Имя (функциональное) | Назначение и операции в `phy-mtk-xsphy.ko` |
|---:|---|---|
| `+0x100`, `+0x10c`, `+0x110` | `USBPHYACR_FM*` | Частотометр (Frequency Meter) для калибровки 48MHz/HS тактирования от 26MHz |
| `+0x300` | `U2PHYACR0` | Включение/PLL/аналоговая часть eUSB2/USB2 |
| `+0x304` | `U2PHYACR1` | `term_cal` / `intr_cal` (калибровка из eFuse `u2_phy_data1@1d4`, `u2_phy_data2@1d8`, смещения `intr-ofs`, `term-ofs`, `host-intr-ofs`, `host-term-ofs`) |
| `+0x310`..`+0x320` | `U2PHYACR4`..`6` | Драйвер D+/D- / eUSB2 Tx swing (`eye-vrt`), `rx-sqth`, `discth`, `hsrx-vref-sel`, `fs-cr`, `tx-chirpk-capable`, `bc11-switch-disable` |
| `+0x330`..`+0x338` | `U2PHYDTM0` / `1` | Force/override состояния линии (включая `dp_pullup`, `IDDIG`, `VBUSVALID`, `SESSEND`, `BC11`) |
| `+0x340`, `+0x344` | `U2PHYDCR0` / `1` | Режим работы UTMI / eUSB2 (Device vs Host, `mtk_phy_set_mode`), UART/JTAG mux (`mediatek,uart-usb-sel`) |
| `+0x364`..`+0x36c` | eUSB2-специфичные | Параметры eUSB2 PHY (`eUSB2` mode / repeater handshake) |

**Порядок работы `u2_phy_instance_init` / `power_on` / `set_mode`**:
1. `mtk_phy_init`: вызывает `phy_init()` у дочернего `repeater` PHY (`mt6379_eusb2_repeater`), затем настраивает `u2_phy_props_set` (параметры Device Mode из DT + eFuse `u2_phy_data1/2`) и частотометр.
2. `mtk_phy_power_on`: включает `ref_clk`, снимает power-down биты в `0x16730300..0x344`, вызывает `phy_power_on()` на eUSB2 repeater.
3. `mtk_phy_set_mode`: при переходе в Host (`PHY_MODE_USB_HOST`) применяет `u2_phy_host_props_set` (`host-rx-sqth`, `host-discth`, `host-intr-ofs`, `host-term-ofs`), отличные от Device Mode, и переключает eUSB2 repeater через `phy_set_mode_ext`.

### 1.2. Регистры `u3phy0` (`sif = 0x16773000`, `port = 0x16773400`)

- **SIF (`0x16773000`)**: `+0x28`, `+0x38`, `+0x100` (глобальная конфигурация PLL/lane USB3).
- **Port0 (`0x16773400`)**: `+0x248`, `+0x270`, `+0x27c`, `+0x300`, `+0x308`, `+0x314`, `+0x320`, `+0x32c`, `+0x334..+0x344`, `+0x404..+0x414`, `+0x430`, `+0x43c`, `+0x458`, `+0x470`, `+0x474`.
- **Калибровка из eFuse (`u3_phy_data1..4` = `0x1c4..0x1d0`)**: в драйвере присутствуют раздельные наборы `_n` (normal, `submode = 7`) и `_f` (flipped, `submode = 8`) для полей:
  - `bias_intr_ctrl_n/f`, `v2v_vtrim_n/f`, `hstx_impn/impp`, `tx_impsel_nmos_f`, `tx_impsel_pmos_n`, `rx_impsel_n/f`, `rx_leq_rl_vga_cal_n/f`, `rx_leq_rl_dfe_cal_n/f`, а также DT-свойства `tx-lctxc0`, `tx-lctxcm1`, `tx-lctxcp1`, `u3gen2-lpm-fix`.
- Когда `usb_dp_selector` фиксирует смену ориентации Type-C, он вызывает `phy_set_mode_ext(u3phy, 6, submode)` (`submode = 7` для CC1/Normal, `submode = 8` для CC2/Reverse), что перепрограммирует активный lane/параметры eFuse в `0x16773400+...`.

---

## 2. Повторитель eUSB2: MT6379 (`SPMI 0x0e @ 0xd00`)

На `klimt` шина USB2 от SoC выходит по интерфейсу **eUSB2 (1.2V)** и преобразуется в классический **USB2 (3.3V D+/D-)** внешним повторителем **MT6379 eUSB2 Repeater**:
- **Шина**: SPMI (`spmi@1c01a000`), `slave_id = 0x0e`, DT-узел `mt6379_eusb2_repeater@d00`, `reg = <0xd00>`.
- **Прерывание**: `interrupts = <0x7e>` (`mt6379-0-0e 126 Edge`).
- **Модуль**: `phy-mtk-mt6379-eusb2-repeater.ko` (`refcnt=1`).

### 2.1. eFuse-калибровка MT6379 eUSB2 Repeater (`eusb2_efuse_prop_set`, +0x1b00)
При инициализации повторитель читает внутренние eFuse-регистры самого MT6379 (не путать с eFuse SoC!) и переносит значения в регистры `base = 0xd00`:

| Регистр eFuse (SPMI `0x0e`) | Целевой регистр (`0xd00 + off`) | Маска / Поле |
|---|---|---|
| `0x381` | `0xd22` (`base+0x22`) | bit 6 -> bit 0 (`ubfx #6, #1`), bits `[5:4]` -> bits `[3:2]` (`>>2 & 0xc`, `0x4`) |
| `0x381` | `0xd13` (`base+0x13`) | bits `[3:0]` -> bits `[6:3]` (`<<3 & 0x78`) |
| `0x382` | `0xd21` (`base+0x21`) | bit 4 -> bit 7 (`<<3 & 0x80`) |
| `0x382` | `0xd22` (`base+0x22`) | bits `[3:0]` -> bits `[7:4]` (`<<4 & 0xf0`) |
| *(безусловно)* | `0xd89` (`base+0x89`) | установить `0x40` (bit 6) |
| `0x323` (`& 0x3f != 0`) | `0xd11` (`base+0x11`) | bits `[5:0]` (`0x3f`) |
| `0x324` (`& 0xf != 0`) | `0xd1a` (`base+0x1a`) | bits `[3:0]` (`0xf`) |
| `0x324` (`& 0xf0 != 0`) | `0xd28` (`base+0x28`) | bits `[7:4]` (`0xf0`) |
| `0x325` (`& 0xf8 != 0`) | `0xd29` (`base+0x29`) | bits `[7:3] >> 3` -> bits `[4:0]` (`0x1f`) |
| `0x326` (`& 0xf8 != 0`) | `0xd2a` (`base+0x2a`) | bits `[7:3] >> 3` -> bits `[4:0]` (`0x1f`) |
| `0x327` / `0x325` / `0x326` | `0xd30` (`base+0x30`), `0xd24` (`base+0x24`) | `0x325[6:0] -> 0xd30[6:0]`, `0x326[2:0] -> 0xd24[2:0]`, `0x327[2:0] -> 0xd24[6:4]` |

### 2.2. Последовательность включения (`eusb2_repeater_power_on`, +0x8dc)
Драйвер читает `0xd00` (`chip_rev`) и выполняет последовательные `regmap_update_bits` относительно `base = 0xd00`:
1. `base + 0x17`: очистить `0x03` (`mask=0x3, val=0`).
2. `base + 0x92`: установить `0x07` (`mask=0x7, val=0x7`).
3. `base + 0x94` (зависит от `chip_rev`): установить `0x02`.
4. `base + 0x8b`: установить `0x20` (bit 5).
5. `base + 0x03`: установить `0x01`, затем сбросить `0x01` (`mask=0x1, val=0`), сбросить `0x02` (`mask=0x2, val=0`).
6. `base + 0x12`: сбросить `0x20`.
7. `base + 0x18`: установить `0x60` по маске `0xf0`.
8. `base + 0x19` (в одной из веток `chip_rev`): сбросить `0x04`.
9. `base + 0xa5`: установить `0x10`.
10. `base + 0x14` / `base + 0x27`: настройка параметров (`mask=0x7` / `mask=0xc0`).
11. `base + 0x20`: установить `0x04`.
12. `base + 0x8a`: установить `0x01`, затем `0x02`, сбросить `0x04`.
13. `base + 0x35`: установить `0x06`.
14. `base + 0x24`: установить `0x10`.
15. Тюнинг-свойства из DT (`vrt-vref`, `rx-sqth`, `discth`, `pre-emphasis`, `equalization`, а также host-версии в `set_mode` и `usb20-fs-sr`, `eusb20-fsrx-hys-sel`) обновляются в регистрах `base + 0x10, 0x11, 0x12, 0x14, 0x16, 0x18, 0x1a, 0x1b, 0x31, 0x34, 0x88, 0x8e, 0x91`.

> **Практический вывод для HakiOS**: так как загрузочный тракт (LK / UEFI / fastboot) уже поднимает eUSB2 Repeater на MT6379 перед передачей управления ядру в Device Mode, эти регистры `0xd00..0xda5` уже сконфигурированы при холодном старте. Но если HakiOS будет сбрасывать PHY или переходить в Host Mode, нужно либо не сбрасывать MT6379 eUSB2 repeater (`0xd03`), либо воспроизвести `eusb2_repeater_power_on` / `set_mode` через SPMI write!

*(Примечание: NXP eUSB2 repeater `phy-mtk-nxp-eusb2-repeater.ko` на `i2c6 @ 0x4f` работает через регистры `0x04` и `0x05` SMBus и на `klimt` не привязан к активной шине, `refcnt=0`.)*

---

## 3. Мультиплексор USB3 / DisplayPort и ориентации (`usb_dp_selector` + `mux_switch`)

- **Драйвер-агрегатор**: `mux_switch.ko` (`compatible = "mediatek,typec_mux_switch"`): регистрирует общий Type-C switch/mux и транслирует вызовы от `rt_pd_manager` ко всем зарегистрированным свитчам (например, `usb_dp_selector`).
- **Аппаратный селектор**: `usb_dp_selector.ko` (`usb-dp-selector@1002d600`):
  - **MMIO**: `0x1002d600`, 1 32-битный регистр (`usb_dp_reg`, длина `4` байта).
  - **Версия на `klimt`**: `mediatek,uds-ver = <0x02>`.
  - **`usb_dp_selector_switch_set(orientation)`** (`+0x280`):
    - `orientation == 1` (`TYPEC_ORIENTATION_NORMAL`, CC1):
      - `phy_set_mode_ext(usb3_phy, 6, 7)` (normal efuse/lane);
      - для `uds-ver == 2`: **сбросить bit 18 (`&= ~0x40000`)** в `0x1002d600`;
      - вызвать `mtk_dp_aux_swap_enable(1)`.
    - `orientation == 2` (`TYPEC_ORIENTATION_REVERSE`, CC2):
      - `phy_set_mode_ext(usb3_phy, 6, 8)` (flipped efuse/lane);
      - для `uds-ver == 2`: **установить bit 18 (`|= 0x40000`)** в `0x1002d600`;
      - вызвать `mtk_dp_aux_swap_enable(0)`.
    - `orientation == 0` (`NONE`, отключение кабеля):
      - сбросить bit 19 (`&= ~0x80000`) в `0x1002d600` (отключить DP-режим, если был активен).
  - **`usb_dp_selector_mux_set`** (`+0x438`):
    - Для `uds-ver == 2` управляет **bit 19 (`0x80000`)** в `0x1002d600`: `1` = переключение линий на DisplayPort Alt-Mode (`pin_assignment`), `0` = USB3-only (`mtk_dp_set_pin_assign`).
