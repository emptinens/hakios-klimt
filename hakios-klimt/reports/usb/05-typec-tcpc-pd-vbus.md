# Type-C, TCPC, USB-PD и OTG VBUS на MT6379 (`SPMI 0x0e`)

Источники доказательств: `dumps/phone.dts` (L3445–3750), `dumps/usb/sysfs_usb.txt`, `dumps/usb/slice_tcpc_mt6379.txt`, `dumps/usb/slice_extcon_mtk_usb.txt`, `dumps/usb/slice_rt_pd_manager.txt`, `dumps/usb/slice_mt6379_chg_otg.txt`, `dumps/usb/disasm_mt6379_chg.txt`.

---

## 1. Архитектура управления Type-C на `klimt`

На Xiaomi 15T Pro вся подсистема Type-C (CC-детект, PD PHY, проверка воды/короткого замыкания, BC1.2 D+/D-, 5V OTG boost) реализована на PMIC **MT6379 (`SPMI slave 0x0e`)** и связана цепочкой драйверов:

```text
MT6379 HW (SPMI 0x0e)
  |-- TCPC/PD (0x400..0x5ff, IRQ 120) ---> tcpc_mt6379.ko + tcpc_class.ko
  |                                              |
  |             +--------------------------------+--------------------------------+
  |             v                                                                 v
  |     rt_pd_manager.ko                                                   extcon-mtk-usb.ko
  |  (Type-C port class, mux/switch,                                    (роль mtu3: device/host,
  |   orientation -> mux_switch -> usb_dp_selector)                      управление 5V OTG VBUS)
  |
  |-- Charger/OTG/BC1.2 (0x108..0x11f, 0x600..0x607) ---> mt6379-chg.ko
```

---

## 2. Карта регистров MT6379 TCPC (`SPMI slave 0x0e`, `0x400..0x5ff`)

Из `tcpc_mt6379.ko` (функции `mt6379_clr_bits`/`set_bits` транслируют «виртуальный» адрес `0x000..0x0ff` в `0x400..0x4ff`, а `0x500..0x5ff` передают напрямую; `0x100..0x1ff` -> `0x000..0x0ff` с обнулением старшего байта):

### 2.1. Ключевые регистры TCPC/Type-C/PD

| Адрес на MT6379 (SPMI `0x0e`) | Имя / Назначение | Детали из дизассемблирования |
|---:|---|---|
| `0x006` | `SYS_CFG` / power | В `mt6379_tcpc_init` обновляется `bit 4` (`0x10`) |
| `0x019` | `POLARITY` / CC swap | `mt6379_set_polarity`: `set_bits`/`clr_bits` **`bit 0` (`0x01`)** (0 = CC1, 1 = CC2) |
| `0x032`, `0x0bf` | Aux / VCONN power | Обновляются в `mt6379_set_vconn` (`0x032` `0x02`, `0x0bf` `0x30`) |
| `0x410..0x411` | `ALERT` (2 байта, W1C) | Статус прерываний TCPCI (`0x410..0x411` чистится bulk-записью) |
| `0x412..0x416` | `ALERT_MASK` (5 байт) | Маска стандартных прерываний (`mt6379_init_mask`) |
| `0x419` | `POWER_CTRL` | В `mt6379_tcpc_init` выставляется `0x40` |
| `0x41a` | **`ROLE_CTRL`** | В `mt6379_get_cc` / `set_cc`: `bits [1:0]` = CC1, `bits [3:2]` = CC2, `bits [5:4]` = RP value, `bit 6` (`0x40`) = DRP toggle |
| `0x41c` | `POWER_CTRL` / `VCONN` | `bit 0` (`0x1`) = **VCONN_EN** (устанавливается/сбрасывается в `mt6379_set_vconn`); `bit 3` (`0x8`) ставится в `tcpc_init` |
| **`0x41d`** | **`CC_STATUS`** | В `mt6379_get_cc`:<br>- `bits [1:0]` = **CC1 state**<br>- `bits [3:2]` = **CC2 state**<br>- `bit 4` (`0x10`) = **ConnectResult** (`0`=Rp/Source attached, `1`=Rd/Sink attached)<br>- `bit 5` (`0x20`) = **Looking4Connection** (1 = идёт поиск/DRP toggle, при этом если `ROLE_CTRL.bit6==0`, драйвер дёргает `0x40` и возвращает `-EAGAIN`) |
| `0x423` | `COMMAND` | `mt6379_set_cc` при disable пишет `0x99` (`Look4Connection` / `Disable` cmd) |
| **`0x470..0x471`** | **`VBUS_VOLTAGE`** (2 байта) | В `mt6379_get_vbus_voltage`: 10-битное значение (`val & 0x3ff`) × **25 мВ** (`mul w8, w9` где `w9 = 0x19 = 25`) |
| `0x480..0x48f` | Конфигурация аналоговых компараторов | `0x480=0x74`, `0x481=0x3a`, `0x482=0x82`, `0x486=0x36`, `0x48c=0x51` (в `set_vconn` `0x48b` `0x8a`, `0x48c` `0x10`), `0x48f` (`0x80`/`0x0f`/`0x20`) |
| `0x491..0x49e` | Vendor-defined ALERT/MASK | `0x491` (7 байт масок), `0x498` (7 байт vendor alert; в `mt6379_alert_vendor_defined_handler` читаются `14` байт с `0x491` и сбрасываются) |
| `0x4a0` | `VCONN_STAT` / fault | Читается в `mt6379_set_vconn` |
| `0x4ac` | Vendor timing | Запись `0x3c` в `tcpc_init` |
| `0x4b0..0x4be` | Reset / Watchdog / Init | `0x4b0=1`, `0x4b1=0x0a`, `0x4b2=0`, `0x4b3..` bulk, `0x4bb=0xd8`, `0x4be |= 0x40` |
| `0x4c8`, `0x4ca` | Calibration / Mode | `0x4c8=0xaa`, `0x4ca |= 0x10` |
| `0x4d2..0x4dc` | Water detection / Hi-det | Настройка защиты от влаги/короткого замыкания CC (`0x4d2/4d4/4da=6`, `0x4db=0x50 | 0xc0`, `0x4dc |= 0x2`, `0x4d9 |= 0x10`) |
| `0x520..0x521` | Extended TCPC / WD | `0x520` bulk-write, `0x521` write |

> **Критично для HakiOS**: для базового чтения того, что именно подключено к порту Type-C (и для определения ориентации USB3 или наличия VBUS), достаточно **одного чтения** `0x41d` (`CC_STATUS`) и `0x470..0x471` (`VBUS_VOLTAGE`) по `hakios_pmif_read(0x0e, ...)`! Переключение полярности (`0x019 bit 0`) понадобится при поддержке USB3 Host/Device в обеих ориентациях разъёма (плюс `usb_dp_selector` `0x1002d600 bit 18`).

---

## 3. Логика `extcon-mtk-usb.ko` и `rt_pd_manager.ko`

1. **`rt_pd_manager_probe`**: открывает TCPC `"type_c_port0"`, регистрирует Linux `typec_port` и получает `typec_switch` + `typec_mux` (через `mux_switch` -> `usb_dp_selector`).
2. **`pd_tcp_notifier_call`** (`rt_pd_manager.ko`): при `TCP_NOTIFY_TYPEC_STATE` / `PD_STATE` / `DR_SWAP` / `PR_SWAP` / `AMA_DP_*`:
   - обновляет data role, power role, vconn role, orientation (`typec_set_orientation` -> дёргает `usb_dp_selector_switch_set`);
   - пробрасывает DP HPD и pin assignment в `usb_dp_selector_mux_set`.
3. **`mtk_extcon_tcpc_notifier`** (`extcon-mtk-usb.ko`):
   - **Plug-in Sink (подключено внешнее устройство, мы Source / Host)**: вызывает `mtk_usb_extcon_set_vbus(true)` (включает 5V boost) и переключает `usb_role_switch` на **HOST (`USB_ROLE_HOST`)**.
   - **Plug-in Source (подключены к ПК/зарядке, мы Sink / Device)**: проверяет `psy` (`usb_type` = SDP/CDP -> поднимает **DEVICE (`USB_ROLE_DEVICE`)**; при DCP/чистой зарядке с `bypss-typec-sink` может оставлять USB отключённым).
   - **Plug-out**: отключает VBUS boost, ставит роль `NONE`.
   - **DR_SWAP**: переключает `mtu3` между HOST и DEVICE без отключения VBUS.

---

## 4. 5V OTG Boost и BC1.2/DPDM на MT6379 (`mt6379-chg.ko`)

В `mt6379-chg.ko` расшифрована таблица `reg_field` (смещение `.rodata+0x150`, шаг `40` байт) и `regulator_desc` (`mt6379-usb-otg-vbus`, `.rodata+0x1750`):

### 4.1. Регулятор OTG 5V VBUS (`mt6379-usb-otg-vbus`)

| Регистр (SPMI `0x0e`) | Поле / Описание | Значения / Биты |
|---:|---|---|
| **`0x108`** | **`OTG_EN`** (`enable_reg`) | **`bit 0` (`0x01`)**: `1` = включить 5V boost на VBUS, `0` = выключить |
| **`0x11f`** | **`OTG_VSEL`** (`vsel_reg`) | `bits [2:0]` (`mask 0x07`): напряжение 4.85V + step 25mV (20 шагов, `min=4850000 uV`) |
| **`0x11e`** | **`F_OTG_CC` / OCP / WLS** | `bits [2:0]` (`mask 0x07`) = OTG current limit; `bit 3` = `F_OTG_WLS`; `bits [5:4]` = `F_OTG_OCP`; `bit 6` = `F_OTG_THERMAL_EN`; `bit 7` = `F_SEAMLESS_OTG` |
| `0x11b` | `F_OTG_LBP` | `bits [2:0]`: low battery protection threshold для OTG |
| `0x114` | `F_HZ` | `bit 6`: High-Z режим чарджера |

> **Защита USB-Killer в `mt6379_otg_regulator_enable`**: перед записью `bit 0` в `0x108` драйвер включает ручной режим на D+/D- (`0x603`, `0x604`, `0x606`), замеряет напряжение D+/D- через IIO ADC и отключает OTG при аномально высоком напряжении (`dp/dm` > порога)! В `extcon-mtk-usb` также при наличии charge-pump/boost GPIO дёргаются `vdd_boost_5v_en_a` / `vdd_boost_5v_en_b` и `charger_dev_enable_cp_usb_gate`.

### 4.2. Регистры BC1.2 и D+/D- (`0x600..0x607` на SPMI `0x0e`)

| Регистр | Поле (`mt6379-chg.ko`) | Биты | Назначение |
|---:|---|---:|---|
| `0x600` | `F_BC12_EN` / `F_BC12_VBUS_EN_OPT` | `[7]`, `[2]` | Включение аппаратного детектора BC1.2 (SDP/CDP/DCP) |
| `0x601` | `CHG_PORT_STAT_REG` | — | Статус порта BC1.2 (уже читается в HakiOS `drivers/board/mt6379_chg.c`!) |
| `0x603` | `F_MANUAL_MODE`, `F_DPDM_SW_VCP_EN`, `F_DP_DET_EN`, `F_DM_DET_EN` | `[7]`, `[5]`, `[1]`, `[0]` | Ручное управление переключателями D+/D- и компараторами |
| `0x604` | `F_DP_LDO_EN`, `F_DP_LDO_VSEL`, `F_DM_LDO_EN`, `F_DM_LDO_VSEL` | `[7]`, `[6:4]`, `[3]`, `[2:0]` | Подача напряжения (0.6V / 3.3V) на D+ / D- (QC/HVDCP/CDP) |
| `0x606` | `F_DP_PULL_REN`, `F_DP_PULL_RSEL`, `F_DP_PULL_IEN`, `F_DP_PULL_ISEL` | `[7]`, `[6:5]`, `[3]`, `[2]` | Подтягивающие резисторы/источники тока на D+ |
| `0x607` | `F_DM_PULL_REN`, `F_DM_PULL_RSEL`, `F_DM_PULL_IEN`, `F_DM_PULL_ISEL` | `[7]`, `[6:5]`, `[3]`, `[2]` | То же для D- |
