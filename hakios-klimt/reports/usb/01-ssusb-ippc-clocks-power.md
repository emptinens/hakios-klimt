# SSUSB Wrapper, IPPC, тактирование и домены питания (MT6991 / `klimt`)

Источники доказательств: `dumps/phone.dts` (L770–830, L1022–1343, L10920–11224), `dumps/usb/disasm_mtu3_core.txt`, `dumps/usb/disasm_mtu3_probe_modes.txt`, `dumps/usb/disasm_mtu3_aux.txt`, `dumps/usb/disasm_mtk_scpsys.txt`, `clk-mt6991.ko`, `mtk-scpsys-mt6991-spm.ko`.

---

## 1. Домены питания SPM (`scpsys@1c004000`, `scpsys_bus@1c00d000`)

В `phone.dts` для `ssusb: usb0@16701000` заданы два домена питания:
```dts
power-domains = <0x25 0x02 0x25 0x03>;
power-domain-names = "u2", "u3";
```
где `0x25` = `/syscon@1c004000` (`scpsys`). Из декодированной таблицы `scp_domain_mt6991_spm_data` в `mtk-scpsys-mt6991-spm.ko` (размер записи `0x2d8` = 728 байт) и кода `scpsys_power_on` (`mtk-scpsys.ko`):

| Domain ID | Имя в `.rodata` | `ctl_offs` (от `0x1c004000`) | Физ. адрес `PWR_CON` | `sram_pdn_bits` | `sram_pdn_ack` | `caps` (`+0xb8`) | Bus Protect (`scpsys_bus@1c00d000`) |
|---:|---|---:|---:|---:|---:|---:|---|
| **2 (`"u2"`)** | `ssusb-p0` | `0x0e1c` | **`0x1c004e1c`** | `0x100` (bit 8) | `0x1000` (bit 12) | `0x1100` | Нет в таблице SPM (см. `mtu3` ниже) |
| **3 (`"u3"`)** | `ssusb-dp-phy-p0` | `0x0e18` | **`0x1c004e18`** | `0` | `0` | `0x1100` | `set=0xdc, clr=0xe0, en=0xd8, sta=0x208, mask=0x40` |

### Последовательность включения SPM-домена (`scpsys_power_on` в `mtk-scpsys.ko`)
Поскольку `caps` (`+0xb8`) равно `0x1100` (бит 0 байта `+0xb9` = 1, т.е. `MTK_SCPD_ACTIVE_WAKEUP` / внутренний ack на том же `PWR_CON`), при включении домена выполняются шаги:
1. Установить `PWR_ON` (`bit 2 = 0x4`) в `PWR_CON`, дождаться `bit 30` (`PWR_ON_ACK == 1`) в том же `PWR_CON`.
2. Выдержать ~50 мкс (`__const_udelay(0x346de)`), установить `PWR_ON_2ND` (`bit 3 = 0x8`, итог `| 0xc`), дождаться `bit 31` (`PWR_ON_2ND_ACK == 1`) в том же `PWR_CON`.
3. Сбросить `PWR_CLK_DIS` (`bit 4 = 0x10`, маска `~0x10`).
4. Сбросить `PWR_ISO` (`bit 1 = 0x2`, маска `~0x12`).
5. Выставить `PWR_RST_B` (`bit 0 = 0x1`, т.е. снять сброс!).
6. Для домена 2 (`ssusb-p0`): сбросить `SRAM_PDN` (`bit 8 = 0x100`) и дождаться `SRAM_PDN_ACK` (`bit 12 = 0x1000 == 0`).
7. Для домена 3 (`ssusb-dp-phy-p0`): снять bus protection в `scpsys_bus@1c00d000`: записать `0x40` в `+0xe0` (`clr`).

Кроме SPM bus-protect, у самого контроллера `ssusb` есть свой `mediatek,usb-bus-protect = <0x3d 0xdc 0xe0 0xd8 0x208 0x80>`:
- `switch_port_to_on` (`mtu3.ko`): пишет `0x80` в `0x1c00d0e0` (снятие bus protect, маска `0x80`).
- `switch_port_to_off` (`mtu3.ko`): пишет `0x80` в `0x1c00d0dc` (установка bus protect) и опрашивает `(readl(0x1c00d208) & 0x80) == 0x80`.

---

## 2. Тактирование (`vlp_cksys@1c016000` и `cksys@10000000`)

В `phone.dts` для `usb0@16701000`:
```dts
clocks = <0x2f 0x22 0x2f 0x23 0x31 0x24>;
clock-names = "sys_ck", "host_ck", "frmcnt_ck";
```
Из таблиц `vlp_ck_muxes` и `ck_muxes` в `clk-mt6991.ko` (размер `struct mtk_mux` = `0x70` = 112 байт):

| Имя в `mtu3` | Провайдер | ID | Mux в `clk-mt6991` | `mux_ofs` / `set` / `clr` | `upd_ofs` (`bit`) | `fenc_sta` (`bit`) | `mux_shift` | `gate_shift` (bit CG) |
|---|---|---:|---|---|---|---|---:|---:|
| **`sys_ck`** | `vlp_cksys@1c016000` (`0x2f`) | `0x22` | `vlp_usb_sel` | `0x90` / `0x94` / `0x98` | `0x254` (`bit 2`) | `0x3a0` (`bit 11`) | `8` (w=1) | **bit 15** (`0x8000`) |
| **`host_ck`** | `vlp_cksys@1c016000` (`0x2f`) | `0x23` | `vlp_usb_xhci_sel` | `0x90` / `0x94` / `0x98` | `0x254` (`bit 3`) | `0x3a0` (`bit 10`) | `16` (w=1) | **bit 23** (`0x800000`) |
| **`frmcnt_ck`** | `cksys@10000000` (`0x31`) | `0x24` | `ck_usb_fmcnt_p1_sel` | `0xb0` / `0xb4` / `0xb8` | `0x1cc` (`bit 12`) | `0x274` (`bit 19`) | `24` (w=1) | **bit 31** (`0x80000000`) |

Также в `cksys@10000000` присутствуют ID `0x22` (`ck_usb_1p_sel`, `gate_shift=15`) и ID `0x23` (`ck_usb_xhci_1p_sel`, `gate_shift=23`) на регистрах `0xb0/0xb4/0xb8` — на случай использования TOP clock tree, хотя `usb0` берёт `sys_ck`/`host_ck` именно из `vlp_cksys@1c016000`.

Примечание по питанию аналога PHY:
- `vusb33-supply = <0x13d>` -> `mt6373_vusb`, который в `phone.dts` помечен как `regulator-always-on`.
- `u2phy0` / `u3phy0` получают `ref` clock от `<0x12b>` (`clk26m` — постоянный 26 МГц кварц).

---

## 3. Аппаратный handshake сброса/сна (`hwrscs_vers=2`, `usb_mbist`, `clkgate`)

На MT6991 в `phone.dts` для `usb0@16701000` заданы:
- `mediatek,hwrscs-vers = <2>;`
- `mediatek,clkgate = <0x140 0x13>;` -> `usbcfg_ao_clk@16790000`, маска `0x13` по смещению `0x0`.
- `mediatek,usb-mbist = <0x141>;` -> `usbcfg_ao_mbist_clk@16781000`.
- `mediatek,syscon-wakeup = <0x13f 0x200 0x69>;` -> `usbwkcfg_ao_clk@167a0000`, `reg=0x200`, версия `0x69` (105).

### 3.1. `ssusb_set_power_state` (`mtu3.ko` +0x4, ветка `ssusb_hwrscs_req_v2_v3`)
При `hwrscs_vers == 2`:
- При переходе в активное состояние (`state` != sleep) / при инициализации драйвер последовательно обновляет регистры в `usbcfg_ao_clk@16790000` (значения `0xf`, маска `0xf`):
  - `0x16790070`, `0x16790074`, `0x16790078`, `0x1679007c`, `0x16790080`, `0x16790084`, `0x16790088`, `0x1679008c` (разрешение/запрос ресурсов через hardware resource control).
- Для версии `v2/v3` статус и управление также дублируются через `IPPC + 0xe0` (`HWRSCS_CTRL`) и `IPPC + 0xe8` (`HWRSCS_STS`) (в отличие от v1, где использовались `0x40`/`0x44`).

### 3.2. `ssusb_reset` (`mtu3.ko`)
Перед программным сбросом IPPC выполняется аппаратный импульс через `usbcfg_ao_clk@16790000`:
1. `regmap_update_bits(usbcfg_ao_clk, 0x0, 0x13, 0x13)` — установить биты `[4, 1, 0]` (`0x13`) в `0x16790000`.
2. Пауза ~1 мс (`__const_udelay(0x418958)`).
3. `regmap_update_bits(usbcfg_ao_clk, 0x0, 0x13, 0x00)` — снять сброс/gate.

### 3.3. `ssusb_wait_power_state` (`mtu3.ko`)
При проверке idle шины USB перед выключением/переключением (для `compatible = "mediatek,mt6991-mtu3"`):
- Читает `usbcfg_ao_mbist_clk@16781000 + 0x34` и проверяет `bit 0 == 1` (USB bus idle). Если `bit 0 == 0` по таймауту, выводит предупреждение `[WARNING] USB bus not idle, usb-mbist: %x\n`.

---

## 4. Карта регистров IPPC (`0x16703e00..0x16703eff`)

Из дизассемблирования `mtu3.ko` и `xhci-mtk-hcd-v2.ko` извлечены все смещения блока IPPC (`base = 0x16703e00`):

| Смещение | Физ. адрес | Имя регистра | Биты / Назначение |
|---:|---:|---|---|
| `+0x00` | `0x16703e00` | `SSUSB_IP_PW_CTRL0` | `bit 0` (`0x1`): `IP_SW_RST` (установить, затем очистить в `ssusb_ip_sw_reset`) |
| `+0x04` | `0x16703e04` | `SSUSB_IP_PW_CTRL1` | `bit 0` (`0x1`): `IP_HOST_PDN` (1 = host power-down, 0 = host active) |
| `+0x08` | `0x16703e08` | `SSUSB_IP_PW_CTRL2` | `bit 0` (`0x1`): `IP_DEV_PDN` (1 = device power-down, 0 = device active) |
| `+0x0c` | `0x16703e0c` | `SSUSB_IP_PW_CTRL3` | Дополнительное управление питанием/сбросом |
| `+0x10` | `0x16703e10` | `SSUSB_IP_PW_STS1` | Статус стабильности тактов и сна. `ssusb_check_clocks` ждёт `(val & (mask \| 0x501)) == (mask \| 0x501)`, где `bit 0` = `SYSPLL_STABLE`, `bit 8` = `REF_RST_B`, `bit 10` = `XHCI_RST_B` / MAC clks; `bit 30` (`0x40000000`) = `IP_SLEEP_STS` |
| `+0x14` | `0x16703e14` | `SSUSB_IP_PW_STS2` | `bit 0` (`0x1`): `U2_MAC_SYS_RST_B_STS` (стабильность U2 MAC sys clk) |
| `+0x24` | `0x16703e24` | `SSUSB_IP_U3_CTRL_CAP` | `[7:0]` = `u3p_num` (число U3 портов), `[15:8]` = `u2p_num` (число U2 портов) |
| `+0x28` | `0x16703e28` | `SSUSB_IP_DEV_CAP` | `[7:0] != 0` означает наличие USB3 device IP |
| `+0x30 + 8*p` | `0x16703e30` | `SSUSB_U3_CTRL(p)` | `bit 0` = `PORT_PDN`, `bit 1` = `PORT_HOST_PDN/SLEEP`, `bit 2` = `PORT_HOST_EN` (включить порт для host/dev, очищая `[2:0]`, для host ставя `bit 2`), `bit 7` = `AUTO_SEL` |
| `+0x50 + 8*p` | `0x16703e50` | `SSUSB_U2_CTRL(p)` | `bit 0` = `PORT_PDN`, `bit 1` = `PORT_HOST_PDN/SLEEP`, `bit 2` = `PORT_HOST_EN`, `bit 7` (`0x80`) = `OTG_MAC_AUTO_SEL` (сбрасывается при `force_vbus`), `bit 9` (`0x200`) = `U2_PORT_HOST_EN`, `bits [12:11]` (`0x1800`) = `FORCE_MODE` (`0x800`=host, `0x1800`=device, `0`=auto) |
| `+0x9c` | `0x16703e9c` | `SSUSB_SYS_CK_CTRL` | `bit 3` (`0x8`), `bit 4` (`0x10`): настраивается в `ssusb_clks_enable` при `utmi-width == 16` и `u2p_num == 2` |
| `+0xe0` | `0x16703ee0` | `SSUSB_HWRSCS_CTRL` | Управление HWRSCS для `hwrscs_vers == 2/3` |
| `+0xe8` | `0x16703ee8` | `SSUSB_HWRSCS_STS` | Статус HWRSCS для `hwrscs_vers == 2/3` |

### Критические нюансы инициализации IPPC из `mtu3.ko`:
1. **`ssusb_ip_sw_reset`**: пишет `IP_SW_RST` (`1`) в `IPPC + 0x00`, затем записывает `0` (или очищает бит 0), затем проверяет стабильность тактов через `ssusb_check_clocks`.
2. **`ssusb_set_force_mode`**: в `U2_CTRL(0)` (`0x16703e50`) биты `[12:11]` (`0x1800`):
   - `mode = HOST`: выставляет `0x800` (бит 11 = 1, бит 12 = 0).
   - `mode = DEVICE`: выставляет `0x1800` (биты 11 и 12 = 1).
   - `mode = NONE/AUTO`: очищает `0x1800`.
3. **`ssusb_set_force_vbus`**: так как в `phone.dts` задан `mediatek,force-vbus`, драйвер сбрасывает `bit 7` (`0x80`, `OTG_MAC_AUTO_SEL`) в `U2_CTRL(0)` (`0x16703e50`) и управляет состоянием VBUS программно через `MAC + 0xc84` (`MISC_CTRL`, биты `[1:0]`).
4. **Маски отключённых портов (`u2p-dis-msk`, `u3p-dis-msk`)**: у `usb0` в `phone.dts` нужно учитывать возможное отключение лишних портов (при активном `p0` биты 0 портов U2/U3 должны оставаться доступными).

---

## 5. Механизм пробуждения (`usbwkcfg_ao_clk@167a0000`)

Из `ssusb_wakeup_of_property_parse` и `ssusb_wakeup_set` (`mtu3.ko` +0x52cc):
- `mediatek,syscon-wakeup = <0x13f 0x200 0x69>` означает:
  - база regmap: `0x167a0000` (`usbwkcfg_ao_clk`)
  - базовое смещение `wk_reg = 0x200` (итоговый физ. адрес `0x167a0200`)
  - версия механизма: `0x69` (`105`, в jump-table `.rodata+0x34d` это ветка IP_SLEEP/SPM wakeup для новых SoC MT6989/MT6991).
- При обычном запуске (без ухода в глубокий sleep/suspend) система wakeup не обязательна для работы USB2/USB3, достаточно не активировать `IP_SLEEP` (`CTRL1`/`CTRL2` bit 0 = 0).
