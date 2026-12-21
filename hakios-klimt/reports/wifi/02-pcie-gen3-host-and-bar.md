# 02. Хост-контроллер PCIe Gen3 (`0x16910000`), PHY (`0x16900000`), MSI и трансляция BAR0/BAR2

## 1. Аппаратная топология по `phone.dts` и `/proc/iomem`

На `MT6991` Wi-Fi чип `MT6653` подключён к порту **`pcie0@16910000`** (в стоковом драйвере `pcie-mediatek-gen3.ko`, извлечённом из `vr.lz4`).

### 1.1. Адресные пространства SoC (из `phone.dts:13820-13955`, `5585-5597`, `17059-17072` и `live/proc_iomem.txt`)

| Блок | Базовый адрес | Размер | Назначение |
|---|---|---|---|
| `pcie0` (MAC/RC) | `0x16910000` | `0x4000` (16 KiB) | Регистры MediaTek Gen3 PCIe Root Complex (`reg-names = "pcie-mac"`) |
| `pciephy0` (PHY SIF) | `0x16900000` | `0x10000` (64 KiB) | PCIe SerDes PHY SIF/PMA регистры |
| `pciephy0` (вспом.) | `0x16920000` | `0x10000` (64 KiB) | Дополнительный банк PHY |
| `pextp0cfg_ao` | `0x169b0000` | `0x1000` (4 KiB) | Always-On конфигурация PEXTP0 (LP / wake / vote / L1.2 / MAC clock gating) |
| `srclken_rc` | `0x1c011000` | `0x1000` | Контроллер запросов 26M тактирования (`MT6685` / XO) |
| Outbound PCIe Window | `0x50000000` | `0x10000000` (256 MiB window, реально занято `0x50000000..0x50307fff`) | Память конфигурационного и MMIO доступа к `00:00.0` и `01:00.0` |

Фактическое распределение из `/proc/iomem` (`dumps/wifi/live/proc_iomem.txt`):
```
50000000-502fffff : PCI Bus 0000:01
  50000000-501fffff : 0000:01:00.0   (MT6653 BAR0, 2 MiB, non-prefetchable 32/64-bit)
  50200000-50207fff : 0000:01:00.0   (MT6653 BAR2, 32 KiB)
50300000-50307fff : 0000:00:00.0     (Root Port config/resource)
```

---

## 2. Инициализация PCIe контроллера и PHY (`pcie-mediatek-gen3.ko` + `phy-mtk-pcie.ko`)

Из дизассемблинга `pcie_gen3_dis.txt` и `phy_pcie_dis.txt`:

### 2.1. `mtk_pcie_power_up` (`pcie-mediatek-gen3.ko:0x1be4`)
1. При наличии `port_idx` вызывает **ARM SMC** в TF-A: `fid = 0xc200052f` (`MTK_SIP_KERNEL_PCIE_CONTROL` / power/devapc setup, `x1 = port_id`).
2. `reset_control_deassert(mac_reset)` (`[x19+56]`).
3. `pm_runtime_enable` + `__pm_runtime_resume`.
4. `clk_bulk_prepare` + `clk_bulk_enable` (все PCIe/PEXTP тактовые сигналы из DT).
5. `reset_control_deassert(phy_reset)` (`[x19+64]`).
6. `phy_init` + `phy_power_on` -> **`mtk_pcie_phy_init_6991`** (`phy_pcie_dis.txt:205`):
   - Настраивает регистры PHY `0x16900000` с оффсетами `+0x20`, `+0x28`, `+0x30`, `+0x38`, `+0x50`, `+0xf4`, `+0x9010`, `+0x902c` (`bfxil 0xf1`), и per-lane регистры `+0x1078`, `+0x30e8`, `+0x50f0`, `+0x6004`, `+0xa034`, `+0xa06c`, `+0xb004..0xb018`.
   - Примечание: в `mtk_pcie_phy_init_6991` также считывается eFuse калибровка (для точной подстройки TX/RX импеданса SerDes на 8 GT/s / 5 GT/s).

### 2.2. `mtk_pcie_pre_init_6991` (`0x2cac`) и `mtk_pcie_startup_port` (`0x1e0c`)

Последовательность программирования **`MAC = 0x16910000`** и **`PEXTP0CFG_AO = 0x169b0000`**:

1. **`mtk_pcie_pre_init_6991`** (вызывается до снятия PERST#):
   - `MAC + 0xd2c |= 0x400`, затем младший байт `= 0x0a` (`bfxil w0, #0xa, 0, 8`)
   - `MAC + 0x1a8 |= 0x1000` (и для port 0 дополнительно `|= 0x10000000`)
   - `MAC + 0x340 = 0x4`
   - `PEXTP + 0x20 &= ~0x1` (для port 0/1) или `&= ~0x8` (для port 2)
   - `PEXTP + 0x7c |= 0x10`

2. **`mtk_pcie_startup_port`** (`0x1e0c`):
   - **Включение RC режима:** `MAC + 0x80 |= 0x1` (`PCIE_SETTING_REG`: Root Complex enable).
   - **Class Code Host Bridge:** `MAC + 0x9c` старшие 24 бита `= 0x060400` (`PCI_CLASS_BRIDGE_PCI << 8`, сохраняя младшие 8 бит Revision ID).
   - **Снятие MAC L1/power gating:** `MAC + 0x180 &= 0xf0ffffff`.
   - **L2 / idle settings:** `MAC + 0x348` (`&= ~2; |= 0x1000` при отсутствии external refclk или `|= 2`).
   - **Скорость линка:** `MAC + 0x14` (маска скорости в битах `[15:8]` согласно `max-link-speed`).
   - **Сброс шины через PERST# (`MAC + 0x148`, `PCIE_RST_CTRL_REG`):**
     1. `val = readl(MAC + 0x148); writel(val | 0xf, MAC + 0x148);` (установить `MAC_RSTB | PHY_RSTB | BRG_RSTB | PERST_B` в reset)
     2. `msleep(50)`
     3. `writel((val | 0xf) & ~0x7, MAC + 0x148);` (снять внутренние reset'ы, оставив PERST#)
     4. `msleep(50)`
     5. `writel(val & ~0xf, MAC + 0x148);` (де-ассертировать `PERST#`!)
   - **Ожидание Link Up:** опрос `MAC + 0x154` (`PCIE_LINK_STATUS_REG`), ожидание **`bit 8` (`(val & 0x100) != 0`)** с таймаутом `100 ms` (`0x5f5e100` ns = 100 000 000 ns).
   - **Настройка Outbound ATU окон (`MAC + 0xc00 .. 0xc7c` + `0xc80 ..`):**
     В цикле с шагом `0x10` заполняет `MAC + 0xc00 + i*0x10` (и `MAC + 0xc80 + i*4`) параметрами трансляции CPU `0x50000000` <-> PCIe Bus address.
   - **Разрешение прерываний:**
     - `MAC + 0x190 |= 0xff` (`MSI_SET_ENABLE` / группы 0..7)
     - `MAC + 0x180 |= 0xff00` (`INT_ENABLE` для MSI групп `bit 8..15`)

3. **`mtk_pcie_post_init_6991`** (`0x2de0`, для port 1, и `mtk_pcie_adjust_cplto_scale` / `MAC + 0xa6`):
   - Устанавливает Completion Timeout scale и бит `0x800` в `MAC + 0xa6`.

### 2.3. Конфигурационное пространство (`mtk_pcie_config_read`/`write`, `0x47ac`)
Доступ к PCI Config Space выполняется не напрямую через классический ECAM, а через два шага:
1. Запись TLP-адреса (BDF + byte enable + TLP type) в **`MAC + 0x140`** (`PCIE_CFGNUM_REG`):
   - `w0 = ((bus & 0xff) << 8) | (devfn & 0xff) | (byte_enable << 16) | 0x100000` (Force BE + Function/Bus/Dev).
2. Чтение/запись 32-bit слова через окно **`MAC + 0x1000 + offset`** (`mtk_pcie_map_bus` возвращает `MAC + 0x1000 + where`).

> Это критически важно для HakiOS: `pcie0` на MT6991 **не использует стандартный плоский ECAM** — драйвер Root Complex обязан программировать `MAC + 0x140` перед обращением к `MAC + 0x1000 + reg`.

### 2.4. L1.2 Substates & ASPM (`mtk_pcie_suspend_l12_6991` / `resume_l12_6991`)
- При переходе в L1.2 используется `clkbuf_xo_ctrl("PCIE", 1, 0x281/0x280)` (управление 26 MHz буфером `MT6685`), `PEXTP + 0x7c |= 0x10`, `MAC + 0x348 |= 0x80`, поллинг `MAC + 0xd28` до значения `0xef`, и запись `PEXTP + 0x20 |= 1` (или `&= ~1` при resume).
- Также в `wlan_drv_gen4m_6991_6653.ko` (`mt6653InitPcieInt`, `wlan_mt6653_dis.txt:150-350`) есть **прямая запись в MAC PCIe**:
  ```c
  // ioremap_prot(0x16910000, 0x2000) -> pcie_vir_addr
  if (!kalIsSupportPcieL2())
      cr_write(0x74030d14, 1); // отключить L2 на чипе, если не поддерживается
  writel(0x08021000, pcie_vir_addr + 0x74); // 0x16910074 = 0x08021000
  ```

---

## 3. Живое PCIe-устройство (`0000:00:00.0` и `0000:01:00.0`)

По данным `/sys/bus/pci/devices/` (`dumps/wifi/live/pci_sysfs.txt`):

### 3.1. Root Port `0000:00:00.0` (`14c3:68a0`, Class `0x060400`)
- `irq = 676` (MSI vector 0)
- `current_link_speed = 5.0 GT/s PCIe`, `max_link_speed = 16.0 GT/s PCIe`, `width = 1`
- `resource`: `0x50300000..0x50307fff` (`0x40200`)
- Bridge memory window: `0x50000000..0x502fffff`
- `config[0x00..0x3f]`: `c3 14 a0 68 06 05 10 00 01 00 04 06 ... 00 00 50 50 00 00 00 00`

### 3.2. Wi-Fi Endpoint `0000:01:00.0` (`14c3:6653`, Class `0x028000`)
- `vendor = 0x14c3` (MediaTek), `device = 0x6653`, `subsystem = 0x14c3:6653`
- `current_link_speed = 5.0 GT/s PCIe` (Gen2 x1 — ограничено/согласовано с MT6653!), `max_link_speed = 8.0 GT/s PCIe`
- `dma_mask_bits = 36`
- `BAR0` (`resource0`): `0x50000000 .. 0x501fffff` (**2 MiB**, `0x40200`)
- `BAR2` (`resource2`): `0x50200000 .. 0x50207fff` (**32 KiB**, `0x40200`)
- `config[0x00..0x0f]`: `c3 14 53 66 06 04 10 00 00 00 80 02 00 00 00 00` (Command=`0x0406`: Mem Space + Bus Master + INTx disable; Status=`0x0010`: Cap List)
- `config[0x10..0x27]`: BAR0 = `0x50000004` (64-bit), BAR2 = `0x50200004` (64-bit)
- В `msi_irqs`: выделено **32 MSI вектора** (`irq 677..708`), GIC/MSI hwirq `524288..524318`.

---

## 4. Механизм MSI и 32 вектора MT6653

### 4.1. Аппаратный MSI контроллер в `pcie0@16910000`
Из `mtk_pcie_irq_handler` (`0x3e80`), `mtk_compose_msi_msg` (`0x4704`) и `mtk_msi_bottom_irq_*`:
- Имеется 8 MSI-наборов (sets), смещение базы набора в `pcie_port` задаётся с шагом `0x20` (`[x26 + 168 + set*32]`), у каждого набора:
  - `+0x00`: MSI capture address low (программируется из `msi_msg`)
  - `+0x04`: MSI Status (`W1C` — сброс бита `1 << (vec & 0x1f)` в `mtk_msi_bottom_irq_ack`)
  - `+0x08`: MSI Enable Mask (`mtk_msi_bottom_irq_mask`/`unmask` модифицирует бит под spinlock)
- Верхнеуровневый регистр `MAC + 0x180` (Enable) / `MAC + 0x184` (Status W1C): биты `8..15` соответствуют MSI наборам `0..7`, биты `24..27` — INTx A..D.
- **Важно для DMA/MSI target address:** `mtk_compose_msi_msg` записывает в Endpoint MSI capability адрес захвата из `set->base` и `data = vec & 0x1f`. Когда MT6653 пишет `data` в этот PCIe адрес, `MAC + 0x184` взводит бит `8 + set`, а в статусе набора `+0x04` взводится бит `vec & 0x1f`.

### 4.2. Полная таблица 32 векторов `mt6653_pcie_msi_layout` (`.data+0x1cd78`)

Извлечено из `.data` и `.rela.data` `wlan_drv_gen4m_6991_6653.ko` (`steps/235/output.txt`):

| Vector | Имя в драйвере | Top ISR | Thread ISR | Назначение / Флаги |
|---|---|---|---|---|
| `0` | `conn_hif_host_int` | `mtk_pci_isr` | `mtk_pci_isr_thread` | Главный MSI WFDMA для AP (TX-done / RX / CMD / EVT). `flag=0x0` |
| `1..7` | `conn_hif_host_int` | `-` | `-` | Дополнительные host MSI каналы WFDMA (в `klimt` активен только vec `0` + общий пул в `/proc/interrupts`) |
| `8..15` | `conn_hif_md_int` | `mtk_md_dummy_pci_interrupt` | `-` | Модемные MSI (MDDP). `flag=0x2` |
| `16` | `wm_conn2ap_wdt_irq` | `-` | `-` | Watchdog WM CPU (`flag=0x6`) |
| `17` | `wf_mcu_jtag_det_eint` | `-` | `-` | JTAG detect (`flag=0x6`) |
| `18` | `pmic_eint` | `-` | `-` | PMIC event от чипа (`flag=0x6`) |
| `19` | `ccif_bgf2ap_sw_irq` | `mtk_md_dummy_pci_interrupt` | `-` | CCIF BGF->AP (`flag=0x3`) |
| `20` | `ccif_wf2ap_sw_irq` | `pcie_sw_int_top_handler` | `pcie_sw_int_thread_handler` | Программный CCIF от Wi-Fi MCU (`flag=0x1`) |
| `21..22` | `ccif_bgf2ap_irq_0..1` | `mtk_md_dummy_pci_interrupt` | `-` | BGF->AP (`flag=0x3`) |
| `23..25` | `reserved` | `-` | `-` | Зарезервировано |
| `26` | `gen_switch_irq1` | `pcie_gen_switch_end_top_handler` | `pcie_gen_switch_end_thread_handler` | Окончание переключения PCIe Gen speed (`flag=0x5`) |
| `27` | `drv_own_host_timeout_irq` | `pcie_drv_own_top_handler` | `pcie_drv_own_thread_handler` | Таймаут владения шиной AP/DRV own (`flag=0x4`) |
| `28` | `drv_own_md_timeout_irq` | `mtk_md_dummy_pci_interrupt` | `-` | Таймаут MD own (`flag=0x2`) |
| `29` | `fw_log_irq` | `pcie_fw_log_top_handler` | `pcie_fw_log_thread_handler` | Логи прошивки в EMI (`flag=0x1`) |
| `30` | `gen_switch_irq` | `pcie_gen_switch_top_handler` | `pcie_gen_switch_thread_handler` | Запрос переключения скорости PCIe Gen2<->Gen3 (`flag=0x5`) |
| `31` | `reserved` | `-` | `-` | Зарезервировано (`flag=0x6`) |

Живой `/proc/interrupts` на телефоне показывает активные MSI: `677` (`conn_hif_host_int`, ~889K прерываний), `697` (`ccif_wf2ap_sw_irq`), `703` (`gen_switch_irq1`), `704` (`drv_own_host_timeout_irq`), `706` (`fw_log_irq`), `707` (`gen_switch_irq`).

---

## 5. Трансляция адресов чипа `MT6653` через BAR0

Все регистры `MT6653` имеют 32-битные адреса в адресном пространстве самого чипа (`0x20xxxxxx`, `0x54xxxxxx`, `0x70xxxxxx`, `0x74xxxxxx`, `0x7cxxxxxx`, `0x80xxxxxx`..`0x88xxxxxx`). BAR0 имеет размер всего **2 MiB (`0x200000`)**, поэтому `kalDevRegRead`/`kalDevRegWrite` (`wlan_pci_hif_dis.txt`) реализует **3 уровня трансляции**:

### 5.1. Статический маппинг: `mt6653_bus2chip_cr_mapping` (`.data+0x1c3d8`, 79 записей)

Если адрес `chip_addr` попадает в любой из 79 диапазонов `[chip, chip + size)`, обращение идёт **напрямую без переключения remap-регистров** по адресу `BAR0 + bus_offset + (chip_addr - chip)`:

Ключевые окна из 79 записей (`steps/235/output.txt`):

| Chip Addr | BAR0 Offset | Size | Подсистема |
|---|---|---|---|
| `0x830c0000` | `0x000000` | `0x1000` | WF AP2WF remap / HIF helper (`0x830c0120`) |
| `0x54000000..0x59000000` | `0x002000..0x007000` | по `0x1000` | `WF_WFDMA_MCU_DMA0` и др. WM WFDMA банки |
| `0x820c0000` / `c8000` / `cc000` | `0x008000..0x00e000` | `0x4000/0x2000` | WF LMAC / PLE / PSE |
| `0x820e0000..0x820ca000` | `0x020000..0x026000` | `0x200..0x2000` | WF Band 0 MAC/PHY |
| `0x820d0000` | `0x030000` | `0x10000` | WF MAC/PP |
| `0x830a0000`, `0x83080000`, `0x83090000` | `0x040000`, `0x050000`, `0x060000` | `0x10000` | **Внимание:** `0x83090000` / `0x7c500000` -> `BAR0+0x60000`! |
| `0x7c500000` | **`0x060000`** | **`0x200000`?** (overlap в таблице, фактически окно L1/L2) | Динамическое окно PCIE2AP remap (`bar_off=0x60000`) |
| `0x20020000` | **`0x0d0000`** | `0x10000` | **Host WFDMA0** (`0x20024000..0x20027fff`!) |
| `0x20060000` | **`0x0e0000`** | `0x10000` | **HOST CSR / LP-OWN / EMI base** (`0x20060010`, `0x20060d1c`) |
| `0x7c000000`, `0x7c010000` | `0x0f0000`, `0x100000` | `0x10000` | CONNSYS / TOP |
| `0x20090000` | **`0x150000`** | `0x10000` | **PCIE2AP remap CR (`0x2009500c`)** |
| `0x20030000` | `0x160000` | `0x10000` | WFDMA1 / Ext |
| `0x7c040000`, `0x7c070000`, `0x7c080000`, `0x7c050000` | `0x170000..0x1a0000` | `0x10000` | **`0x7c050000` (`0x7c05b160` chip ID, `0x7c05b2e0` EMI size)!** |
| `0x70010000` | **`0x1c0000`** | `0x10000` | CBTOP / окно для `pcie2ap_remap_cbtop` |
| `0x74030000` | **`0x1d0000`** | `0x10000` | PCIe PHY / L2 ctrl (`0x74030d14`) |
| `0x70000000` | **`0x1e0000`** | `0x10000` | CBTOP misc (`0x70000244`, `0x70003304`) |
| `0x70020000` | **`0x1f0000`** | `0x10000` | CBTOP remap/reset (`0x70025214`, `0x70026554`) |

### 5.2. L1 Remap (одношаговый) и L2 Remap (двухшаговый)

Если `halChipToStaticMapBusAddr` не нашёл адрес в статической таблице:

1. **Конвертация адресов `0x7cxxxxxx`:**
   Перед записью в PCIE2AP remap, если `(addr >> 24) == 0x7c`, драйвер прибавляет `0x9c000000` (т.е. `0x7cxxxxxx -> 0x18xxxxxx` в шинном представлении A-die).
2. **CBTOP ranges** (`mt6653_cbtop_remap_ranges` в `.data+0x1c7bc`):
   `[0x70000000..0x70ffffff]`, `[0x74000000..0x74ffffff]`, `[0x75010000..0x7501ffff]` используют `mt6653_pcie2ap_remap_cbtop`:
   - Записать `(addr >> 16) & 0xffff` в CR **`0x70026554`** (`BAR0 + 0x1f6554`).
   - Читать/писать **`BAR0 + 0x1c0000 + (addr & 0xffff)`**.
3. **Обычный L1 Remap** (`mt6653_pcie2ap_remap` в `.data+0x1c78c`):
   - Записать `(remap_addr >> 16) & 0xffff` в CR **`0x2009500c`** (`BAR0 + 0x15500c`).
   - Читать/писать **`BAR0 + 0x060000 + (addr & 0xffff)`**.
4. **Двухшаговый L2 Remap** (`kalDevRegL2Write` / `mt6653_ap2wf_remap` `.data+0x1c7ac`):
   Для адресов внутри Wi-Fi домена (`0x8xxxxxxx` / `0x18xxxxxx` вне статической таблицы и вне `0x7c`):
   - Шаг 1: направить `0x2009500c` на `((0x7c500000 + 0x9c000000) >> 16) = 0x1850` (через `wf_base = 0x7c500000`).
   - Шаг 2: записать целевой 32-bit адрес `addr` (или выровненную базу) в **`0x830c0120`** (`BAR0 + 0x000120`).
   - Шаг 3: читать/писать через окно **`BAR0 + 0x060000 + (addr & 0xffff)`**!
5. **Динамическое окно 512 KiB** (`halGetDynamicMapReg` / `halSetDynamicMapReg`):
   Используется для больших окон памяти/дампов (например, `0x80000504`): база `addr & 0xfff80000` пишется в `0x80000504`, доступ через `BAR0 + 0x80000 + (addr & 0x7ffff)`.

Для базового HakiOS-драйвера таблицы статического маппинга из 79 записей + L1/L2 remap по 3 простым формулам (`0x2009500c`, `0x70026554`, `0x830c0120`) достаточно, чтобы получить доступ абсолютно ко всем регистрам чипа MT6653.
