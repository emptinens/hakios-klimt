# Контроллер USB-устройства MTU3 (`0x16701000..0x16703dff`) и QMU DMA

Источники доказательств: `dumps/phone.dts` (L10920–11050), `dumps/usb/disasm_mtu3_core.txt`, `dumps/usb/disasm_mtu3_probe_modes.txt`, `dumps/usb/disasm_mtu3_qmu_irq.txt`, `dumps/usb/disasm_mtu3_config_ep.txt`, `dumps/usb/disasm_mtu3_gpd_ring_alloc.txt`, `dumps/usb/disasm_mtu3_ep0_isr_cont.txt`, `mtu3_insert_gpd` (`0xb5fc..0xb820`).

---

## 1. Общие параметры устройства на `klimt`

- **Базовый адрес MAC**: `0x16701000` (размер `0x2e00`, до `0x16703dff`).
- **Прерывание**: SPI `0x257` = **GICv3 INTID 631** (Level High).
- **Максимальная скорость Device Mode в DT**: `maximum-speed = "high-speed"` (при этом железо поддерживает SS/SS+, `IP_DEV_CAP[7:0] != 0`, `gen1-txdeemph`, `ux-exit-lfps = <0x1e>`, `ux-exit-lfps-gen2 = <0x44>`, `polling-scdlfps-time = <0x31>`, но на `klimt` gadget ограничивает себя High-Speed — подтверждено и в `/sys/.../16701000.usb0/max_speed = high-speed`).
- **DMA**: `MAC + 0xc84` (`MISC_CTRL`) `bit 31 == 1` -> включается **36-битный режим DMA** (`dma_set_mask(0xfffffffff)` и флаг `0x200` в структуре `mtu3->flags`, смещение `1436`). Это меняет формат дескрипторов GPD в QMU!
- **Ширина UTMI**: `mediatek,utmi-width = <0x10>` (16 бит).

---

## 2. Карта ключевых регистров MTU3 MAC (`base = 0x16701000`)

Все смещения относительно `0x16701000`:

### 2.1. Конфигурация, версии, прерывания и PHY/VBUS

| Смещение | Имя (по контексту) | Назначение и биты |
|---:|---|---|
| `+0x000` | `LV1ISR` | Верхнеуровневый статус прерываний (разрешение в `+0x004` `LV1IER`, маска `&` в `mtu3_irq`) |
| `+0x004` | `LV1IER` / `LV1IESR` | Включение/маска LV1 (`bit 5 = 0x20` link/common, `bit 4 = 0x10` MAC2, QMU и др.) |
| `+0x008` | `LV1IESR`? / `DEV_CONF` | В `mtu3_start` записывается `0x37` (разрешение групп прерываний устройства) |
| `+0x00c` | `LV1IECR` | Запись для очистки масок/флагов в `mtu3_device_disable` |
| `+0x080` | `EPISR` | Статус прерываний PIO/EP0 (W1C при `bit 0`/`bit 16` = EP0) |
| `+0x084` | `EPIER` | Маска прерываний EP |
| `+0x088` | `EPIESR` | Разрешение прерываний EP (в `mtu3_irq` пишется `0x10001` для EP0 при смене скорости) |
| `+0x098` | `DEV_RST_CTRL` | Программный сброс USB-устройства (в `mtu3_regs_init`) |
| `+0x0a4` | `HW_CAP` / `IP_VERSION` | `[31:16]` = аппаратная версия IP |
| `+0x800` | `DEV_LINK_INTR` | `bits [2:0]` = текущая скорость линка (`1`=FS, `2`=LS, `3`=HS, `4`=SS, `5`=SSP) |
| `+0x828` | `CAP_INTR` / `QMU_INTR_EN`? | В `mtu3_config_ep` выставляется `0x10000 << ep` (TX/RX) или `1 << ep` |
| `+0x850` | `COMMON_USB_INTR` | Статус общих событий USB (Reset/Suspend/Resume/VBUS) |
| `+0x854` | `COMMON_USB_INTR_ENABLE` | Разрешение общих событий USB (`mtu3_irq` читает `+0x850 & +0x854`, W1C в `+0x854`!) |
| `+0x860` | `RX_INTR_EN`? | В `mtu3_config_ep` (для RX) выставляется `0x10000 << ep` |
| `+0xc08` | `TX_FIFO_CAP` | Доступный размер TX FIFO и число TX EP |
| `+0xc0c` | `RX_FIFO_CAP` | Доступный размер RX FIFO и число RX EP |
| `+0xc10` | `EP_CAP` | Аппаратные возможности эндпоинтов |
| `+0xc84` | **`MISC_CTRL`** | `bits [1:0]`: force VBUS (`0x3` = `VBUS_FRC_EN \| VBUS_ON` в `ssusb_set_force_vbus`); `bit 31` (`0x80000000`): **36-bit DMA supported** |

### 2.2. EP0, FIFO и конечные точки (`epnum = 1..15`)

| Смещение | Имя | Назначение |
|---:|---|---|
| `+0x100` | **`EP0CSR`** | `[9:0]` = `EP0_MAXP` (`0x40` для FS/HS, `0x200` для SS), `bit 16` = `EP0_TXPKTRDY`, `bit 17` = `EP0_SETUPPKTRDY` / RXPKTRDY, `bit 20` = `EP0_DATAEND`, `bit 22` = `EP0_SETUPEND` (`0x400000`), `bit 19` (`0x80000`) = `EP0_AUTOCLR`/status |
| `+0x108` | **`EP0_RXCOUNT`** | Количество принятых байт в FIFO EP0 (`8` байт для SETUP-пакета) |
| `+0x300` | **`FIFO(0)`** | 32-битный доступ к FIFO EP0 (чтение SETUP-пакета `readl(MAC + 0x300)` дважды по 4 байта, запись ответов) |
| `+0x100 + 0x10*ep` | **`TXCSR0(ep)`** | `bit 29` (`0x20000000`) = `TX_DMAREQEN` (QMU DMA для TX EP), `[10:0]` = `MaxPacketSize` |
| `+0x104 + 0x10*ep` | **`TXCSR1(ep)`** | Тип EP (`bit 4`/`bit 5`), интервал, burst/mult, ZLP, FIFO segs |
| `+0x108 + 0x10*ep` | **`TXCSR2(ep)`** | `[3:0]`? / `[15:4]` FIFO addr (`addr >> 4`), `[19:16]` FIFO size, `[27:24]` |
| `+0x200 + 0x10*ep` | **`RXCSR0(ep)`** | `bit 29` (`0x20000000`) = `RX_DMAREQEN`, `bit 20` (`0x100000`) = `RX_FLUSHFIFO` |
| `+0x204 + 0x10*ep` | **`RXCSR1(ep)`** | Аналогично `TXCSR1` (тип, интервал, burst) |
| `+0x208 + 0x10*ep` | **`RXCSR2(ep)`** | FIFO addr/size (в 512-байтных юнитах через bitmap-аллокатор) |

### 2.3. Регистры U3/U2 Link & Power (Device Mode)

| Смещение | Назначение |
|---:|---|
| `+0x1410` / `+0x141c` | SSUSB U3 Link control (`bit 0` = soft-connect / U3 enable) |
| `+0x1420` / `+0x1428` | `gen1-txdeemph` (`= 1`) |
| `+0x14a0` | `ux-exit-lfps` (`0x1e`) / gen2 (`0x44`) |
| `+0x14ec` | `polling-scdlfps-time` (`0x31`) |
| `+0x153c`, `+0x1540`, `+0x1570` | Таймеры/параметры LTSSM U3 |
| `+0x1610`, `+0x1680` | `ldm-resp-delay` |
| `+0x2404` | **USB2 `POWER_MANAGEMENT` (`MAC2_POWER`)**: `bit 0` = `SOFT_CONN` (подтяжка D+!), `bit 5` (`0x20`) = `ENABLE_SUSPENDM`, `bit 6` (`0x40`) = `HS_ENABLE`, `bits [14:13]` (`0x6000`) устанавливаются при HS/FS |
| `+0x2414`, `+0x2418`, `+0x241c` | USB2 MAC2 статусы и прерывания (`+0x241c` & `+0x2418`, W1C в `+0x241c`) |
| `+0x2444` | В `mtu3_irq` при FS (`speed=1`) и HS (`speed=3`) записывается `0xa4f0` |

---

## 3. Архитектура QMU (Queue Management Unit) и 36-битный GPD

MTU3 не использует прямой PIO для bulk/intr/iso данных — все передачи идут через **QMU DMA** по кольцевым буферам дескрипторов **GPD (General Purpose Descriptor)**.

### 3.1. Регистры QMU (`base = 0x16701000`, `ep = 1..15`)

| Смещение | Имя | Назначение |
|---:|---|---|
| `+0x404` | `QCR0` (TX) | `bit ep`: ZLP / TX options (`mtu3_qmu_start` ставит `1 << ep`) |
| `+0x40c` | `QCR2` / `RCR` (RX) | `bit ep`: очищается (`bic`), `bit (16+ep)`: устанавливается `0x10000 << ep` |
| `+0x484 + 4*(ep-1)` | `TQCPR` / high-addr | `[3:0]` = **биты `[35:32]` стартового адреса TX GPD-кольца** |
| `+0x4c4 + 4*(ep-1)` | `RQCPR` / high-addr | `[3:0]` = **биты `[35:32]` стартового адреса RX GPD-кольца**; при чтении `[11:8]` = биты `[35:32]` текущего `RQCPR` |
| `+0x500 + 0x10*ep` | **`TQCSR(ep)`** | Управление TX QMU: запись `0x1` = START, `0x2` = RESUME, `0x4` = STOP; `bit 15` (`0x8000`) = `ACTIVE` |
| `+0x504 + 0x10*ep` | **`TQSAR(ep)`** | Биты `[31:0]` стартового DMA-адреса TX GPD-кольца (в `mtu3_qmu_start` адрес `(ep-1)*0x10 + 0x514 = 0x504 + 0x10*ep`) |
| `+0x508 + 0x10*ep` | **`TQCPR(ep)`** | Биты `[31:0]` текущего указателя выполненного TX GPD |
| `+0x600 + 0x10*ep` | **`RQCSR(ep)`** | Управление RX QMU: `0x1`=START, `0x2`=RESUME, `0x4`=STOP; `bit 15` = `ACTIVE` |
| `+0x604 + 0x10*ep` | **`RQSAR(ep)`** | Биты `[31:0]` стартового DMA-адреса RX GPD-кольца (`0x604 + 0x10*ep`) |
| `+0x608 + 0x10*ep` | **`RQCPR(ep)`** | Биты `[31:0]` текущего указателя выполненного RX GPD (`(ep-1)*0x10 + 0x618`) |
| `+0x700` / `+0x704` | `QISAR0` / `QIER0` | Статус/маска завершения TX/RX QMU (`mtu3_qmu_isr` читает `0x700 & 0x704`, W1C в `0x700`; биты `[15:1]` = TX done, `[31:17]` = RX done) |
| `+0x708` | `QIESR0` | Включение QMU-прерываний (`mtu3_config_ep` ставит `1 << ep` для TX, `0x10000 << ep` для RX) |
| `+0x710` / `+0x714` | `QISAR1` / `QIER1` | Ошибки QMU (checksum/length/ZLP) |
| `+0x788` | `QIESR_TX_ERR` | Запись `0x10001 << ep` в `mtu3_qmu_start` (разрешение empty/err IRQ для TX) |
| `+0x7c8` | `QIESR_RX_ERR` | Запись `0x10001 << ep` в `mtu3_qmu_start` |
| `+0x7d8` | `QIESR_RX_ZLP` | Запись `0x10000 << ep` в `mtu3_qmu_start` |

### 3.2. Формат 16-байтного дескриптора GPD (в 36-битном DMA-режиме на MT6991)

`mtu3_qmu_init` создаёт `dma_pool("QMU_GPD", size=0x900, align=16)` (144 дескриптора по 16 байт, последний слот замыкает кольцо на первый, всегда поддерживается 1 терминальный tail-GPD с `HWO = 0`).

Из дизассемблирования `mtu3_insert_gpd` (`0xb5fc..0xb810`, ветка `flags & 0x200`, т.е. `is_36bit == 1`):

| Смещение | Поля (`little-endian u32`) |
|---|---|
| `+0x00` (`dw0`) | `bit 0`: **`HWO`** (`1` = принадлежит QMU, `0` = завершён и принадлежит CPU)<br>`bit 1`: `BDP`<br>`bit 2`: `BPS`<br>`bit 6`: **`ZLP`** (`0x40`, для 36-bit режима в `0xb7f0`)<br>`bit 7`: **`IOC`** (`0x80`, прерывание по завершении; активный GPD получает `\|= 0x81` строго после `dsb sy`)<br>`bits [23:12]` (только RX): длина буфера `len << 12` (макс. до `0xfff` или `20 bit`? На RX `w11 << 12`, но `bits [27:24]` заняты под `buf_dma[35:32]`, значит буферы RX <= 4095 байт при >4GB или до 64KB в пределах 32-bit; для 36-bit драйвер использует `ubfiz w14, buf_hi, #24, #4`)<br>`bits [27:24]`: **`buf_dma[35:32]`**<br>`bits [31:28]`: **`next_gpd_dma[35:32]`** |
| `+0x04` (`dw1`) | **`next_gpd_dma[31:0]`** (DMA-адрес следующего GPD в кольце) |
| `+0x08` (`dw2`) | **`buf_dma[31:0]`** (DMA-адрес буфера данных) |
| `+0x0c` (`dw3`) | **TX**: `bits [19:0]` = длина передачи (`& 0xfffff`); **RX**: аппаратно записывается фактическая длина принятого пакета (`bits [19:0]`, читается в `mtu3_qmu_isr` at `0xbe20..0xbe34`) |

> **Порядок постановки запроса в QMU**:
> 1. Взять текущий `tail`-GPD (у него `HWO == 0`).
> 2. Обнулить `HWO` у *следующего* GPD в кольце (`next->dw0 &= ~1`), чтобы QMU остановился на нём.
> 3. Записать `buf_dma`, `next_gpd_dma`, `len`, `ZLP`.
> 4. Выполнить `dsb sy`.
> 5. Записать `dw0 |= 0x81` (`HWO | IOC`) в текущий GPD.
> 6. Вызвать `mtu3_qmu_resume`: записать `0x2` (`QMU_RESUME`) в `TQCSR(ep)` / `RQCSR(ep)` (если `ACTIVE == 0` при проверке — повторить запись `0x2`).

---

## 4. Последовательность запуска в Device Mode (`mtu3_device_enable` + `mtu3_start`)

1. Включить питание SPM (`ssusb-p0`, при SS и `ssusb-dp-phy-p0`), снять bus-protect (`0x1c00d0e0`), включить `sys_ck`/`frmcnt_ck`, снять `hwrscs_vers=2` (`0x16790070..0x8c`).
2. Инициализировать и включить `u2phy0` (+ `mt6379_eusb2_repeater` на SPMI `0xd00`) и при SS `u3phy0`.
3. В IPPC (`0x16703e00`):
   - `IP_SW_RST` через `usbcfg_ao_clk` (`0x16790000` `0x13` -> wait 1ms -> `0`) и `IPPC + 0x00` (`1 -> 0`).
   - Вывести device из power-down: `IPPC + 0x08` (`IP_PW_CTRL2`) `&= ~0x1`.
   - Сбросить PDN и выставить `force_mode = DEVICE` (`0x1800`) + сбросить `OTG_MAC_AUTO_SEL` (`0x80`) в `U2_CTRL(0)` (`0x16703e50`).
   - Дождаться стабильности тактов в `IPPC + 0x10` (`IP_PW_STS1`) и `IPPC + 0x14` (`IP_PW_STS2` bit 0).
4. Настроить MAC (`0x16701000`):
   - `MAC + 0x098`: device reset.
   - `MAC + 0xc84` (`MISC_CTRL`): выставить `bits [1:0] = 0x3` (`force_vbus`), проверить `bit 31` (36-bit DMA).
   - Программировать EP0 max packet (`64` в `MAC + 0x100`), включить прерывания `LV1` (`MAC + 0x08 = 0x37`), `EP0` (`MAC + 0x88 = 0x10001`), `COMMON_USB_INTR` (`MAC + 0x854`).
   - Поднять **Soft-Connect**: в `MAC + 0x2404` выставить `bit 6` (HS enable) и `bit 0` (`SOFT_CONN`), что также дёрнет `ssusb_phy_dp_pullup` для удержания D+ через eUSB2 repeater.
5. При получении `SETUP` на EP0 (`MAC + 0x100` `bit 17`, `MAC + 0x108 == 8`): прочитать 8 байт двумя `readl(MAC + 0x300)`, обработать стандартные запросы (`GET_DESCRIPTOR`, `SET_ADDRESS`, `SET_CONFIGURATION`, class/vendor CDC/RNDIS) и активировать Bulk IN/OUT эндпоинты через `mtu3_config_ep` + `mtu3_qmu_start`.
