# 03. WFDMA кольца, формат DMAD, прерывания и раскладка памяти EMI/CMA

## 1. Регистры WFDMA (`mt6653_bus_info` + `mt6653WpdmaConfig`)

По данным `mt6653_structs.txt` (`.data+0x1d478`) и дизассемблинга `mt6653WpdmaConfig` (`wlan_mt6653_dis.txt`):

### 1.1. Карта основных регистров Host WFDMA0 (база `0x20024000`, статический `BAR0 + 0xd0000`)

| Адрес чипа | BAR0 Offset | Назначение | Значение при иниц. / Примечание |
|---|---|---|---|
| `0x20024000` | `0x0d4000` | `WPDMA0_BASE` (`mt6653_bus_info+0x60`) | База блока WFDMA0 |
| `0x20024200` | `0x0d4200` | `WPDMA_INT_STA` (`+0x70`) | Статус прерываний (W1C). `mt6653ReadIntStatusByEmi` пишет `0x30000000` для ack |
| `0x20024204` | `0x0d4204` | `WPDMA_INT_MASK` | Маска прерываний (`mt6653_bus_info+0x70` + `mt6653ConfigEmiIntMask`) |
| `0x20024208` | `0x0d4208` | **`WPDMA_GLO_CFG`** | Настраивается в `mt6653WpdmaConfig`: `0x5030b850` (TX/RX idle cfg) -> **`0x5030b855`** (вкл. TX/RX DMA: bits 0, 2 + burst/prefetch) |
| `0x200242b4` | `0x0d42b4` | `WPDMA_EXT_CFG` / burst | `0x9c800404` |
| `0x200242b8` | `0x0d42b8` | `WPDMA_EXT_CFG2` | `0x00001404` |
| `0x200242ec..f4` | `0x0d42ec..f4` | `DLY_INT_CFG` | Конфигурация interrupt coalescing (`mt6653WpdmaConfig`) |
| `0x20024300..400` | `0x0d4300..400` | **Host TX Ring bases** | По `0x10` (16 байт) на кольцо (см. таблицу ниже) |
| `0x20024540..5d0` | `0x0d4540..5d0` | **Host RX Ring bases** | По `0x10` (16 байт) на кольцо (см. таблицу ниже) |
| `0x20024600`, `0x20024680` | `0x0d4600`, `0x0d4680` | `TX_RING_EXT_CTRL` / `RX_RING_EXT_CTRL` | Расширенные биты / prefetch depth для TX/RX колец |
| `0x20027030`, `0x200270ac`, `0x200270e8..fc` | `0x0d7030..` | `WFDMA_TOP` / MSI mapping / Int routing | `0x20027030 = 0`, `0x200270ac = 0x0f00087f` |

Каждый 16-байтовый блок регистра кольца (TX или RX) имеет стандартную раскладку CONNAC3:
- `+0x00`: `RING_BASE_PTR` (младшие 32 бита физического адреса массива DMAD)
- `+0x04`: `RING_MAX_CNT` (глубина кольца в дескрипторах + старшие 4 бита `[35:32]` адреса кольца при 36-bit DMA, либо через `EXT_CTRL`)
- `+0x08`: **`CPU_IDX`** (`CIDX` — индекс, обновляемый хостом)
- `+0x0c`: **`DMA_IDX`** (`DIDX` — индекс, обновляемый железом)

---

## 2. Таблица всех колец WFDMA на MT6653

Извлечено из `.data` (`mt6653_wfmda_host_tx_group`, `mt6653_wfmda_host_rx_group`, `mt6653_wfmda_wm_*_group`, `steps/235/output.txt`) и `halWpdmaAllocRing` (`wlan_wpdma_dis.txt`):

### 2.1. Host TX кольца (`mt6653_wfmda_host_tx_group`, 14 записей)

| Индекс в группе | Имя в таблице | Базовый CR | Размер кольца (в драйвере) | Назначение |
|---|---|---|---|---|
| `0` | `P0T0:AP DATA0` | `0x20024300` | `3072` (`0xc00`) | Трафик данных AP (Band 0 / AC0..AC3 / MLD) |
| `1` | `P0T1:AP DATA1` | `0x20024310` | `3072` (`0xc00`) | Трафик данных AP (Band 1 / prio) |
| `2` | `P0T2:AP DATA2` | `0x20024320` | `3072` (`0xc00`) | Трафик данных AP |
| `3` | `P0T3:AP DATA3` | `0x20024330` | `3072` (`0xc00`) | Трафик данных AP |
| `4` | `P0T3:AP DATA4` | `0x20024340` | `3072` (`0xc00`) | High-priority / ALTX (`halWpdmaWriteMsdu` w28=4) |
| `5` | `P0T3:AP DATA5` | `0x20024350` | `3072` (`0xc00`) | BMC / special (`halWpdmaWriteMsdu` w28=5) |
| **`6`** | **`P0T15:AP CMD`** | **`0x200243f0`** | **`512` (`0x200`)** | **MCU команды (`UniCmdTxd` 48B / legacy Cmd)** (`u24=0x1` — флаг активного) |
| **`7`** | **`P0T16:FWDL`** | **`0x20024400`** | **`512` (`0x200`)** | **Загрузка прошивки (`InitCmdTxd` 64B)** |
| `8..12` | `P0T8..12:MD DATA0..4` | `0x20024380..c0` | (модем) | Модемный offloaded путь (MDDP), AP не использует |
| `13` | `P0T14:MD CMD` | `0x200243e0` | (модем) | Команды модема, AP не использует |

### 2.2. Host RX кольца (`mt6653_wfmda_host_rx_group`, 10 записей)

| Индекс в группе | Имя в таблице | Базовый CR | Размер буфера / глубина | Назначение |
|---|---|---|---|---|
| **`0`** | **`P0R4:AP DATA0`** | **`0x20024540`** | `2352` (`0x930`) B/слот | **Приём 802.11/802.3 данных от AP** |
| **`1`** | **`P0R7:AP EVT/TDONE`** | **`0x20024570`** | `3840` (`0xf00`) B/слот | **MCU UniEvents + TX-done MSDU Token Reports!** (`u24=0x1`) |
| **`2`** | **`P0R5:AP DATA1`** | **`0x20024550`** | `2352` (`0x930`) B/слот | **Приём данных AP (Band 1 / второй RX поток)** |
| `3` | `P0R8:AP ICS` | `0x20024580` | — | ICS (Internal Capture / Debug) |
| `4` | `P0R6:AP DATA2` | `0x20024560` | — | Дополнительное кольцо данных RX |
| `5..9` | `P0R9..13:MD *` | `0x20024590..d0` | (модем) | Модемные RX кольца (MDDP) |

> **Заметка о WM-кольцах:** `mt6653_wfmda_wm_tx_group` (`P0T6:LMAC TXD` `0x54000360`) и `mt6653_wfmda_wm_rx_group` (`P0R0:FWDL` `0x54000500`, `P0R2:TXD0` `0x54000520`, `P0R3:TXD1` `0x54000530`) — это внутренние кольца MCU (WM) на стороне чипа; при сбросе/перезапуске их регистры останавливает `asicConnac3xWfdmaStop`.

---

## 3. Формат 16-байтового DMAD дескриптора (TX и RX)

Из `halWpdmaAllocRing` (`mov w3, #0x10`), `halWpdmaAllocRxRing` (`wlan_wpdma_dis.txt` / `steps/212/output.txt`) и `halWpdmaWriteData`:

Каждый дескриптор в кольце имеет размер **16 байт** и выровненную структуру:

```c
struct connac3_dmad {
    uint32_t sdp0_low;   // +0x00: PA[31:0] буфера данных/команды
    uint32_t ctrl;       // +0x04:
                         //   bit 31: DDONE (1 = DMA завершён / дескриптор принадлежит CPU на TX, или заполнен на RX)
                         //   bit 30: LS0   (Last Segment 0: 1 для одиночного/последнего сегмента)
                         //   bit 29..16: SDL0 (Segment Data Length 0: длина буфера/пакета в байтах, 14 бит)
                         //   bit 15..14: BURST / LS1
                         //   bit 13..0:  SDL1 (обычно 0)
    uint32_t sdp1_low;   // +0x08: второй сегмент PA[31:0] (в MT6653 ставится 0 для TXD+payload или используется для gather)
    uint32_t info;       // +0x0c:
                         //   bits 3:0: SDP0_HIGH = PA[35:32] (для 36-bit DMA, dma_mask_bits = 36!)
                         //   bits 7:4: SDP1_HIGH (0)
                         //   доп. флаги TX_CMD / ring info в старших битах при необходимости
} __attribute__((packed));
```

- **Инициализация RX-дескриптора** (`halWpdmaAllocRxRing`):
  `sdp0_low = pa & 0xffffffff`, `ctrl = ((buf_size & 0x3fff) << 16) | (1 << 30)` (`LS0=1`, `DDONE=0` — передан железу), `sdp1_low = 0`, `info = (pa >> 32) & 0xf`. Затем `CPU_IDX` ставится в `(cnt - 1)`.
- **Приём RX-пакета**: железо записывает данные, выставляет `DDONE=1` (bit 31 в `ctrl`), обновляет `SDL0` фактической длиной пакета и сдвигает `DMA_IDX`. Драйвер читает пакеты до `DMA_IDX` (или пока `DDONE == 1`), переинициализирует буфер (`DDONE=0, LS0=1, SDL0=buf_size`) и продвигает `CPU_IDX`.
- **Отправка TX-команды / пакета**: драйвер заполняет `sdp0_low/info` (`36-bit PA`), ставит `ctrl = (len << 16) | (1 << 30)` (`LS0=1, DDONE=0`), делает `dmb ishst` (`dsb st`), и записывает новый `CPU_IDX` в `+0x08` регистра соответствующего TX-кольца.

---

## 4. Обработка прерываний через EMI (`mt6653ReadIntStatusByEmi`)

В отличие от старых чипов, где статус каждого прерывания читался по PCIe MMIO, `MT6653` записывает битовую маску причин прерывания WFDMA непосредственно в **EMI-память хоста**:

Из дизассемблинга `mt6653ReadIntStatusByEmi` (`wlan_mt6653_dis.txt`):
1. Драйвер читает 32-битный статус из области EMI `[glInfo + 0x541398]` (DMA-отображённая память в `0xe5000000+...`) и записывает `0xf800` / очищает биты по протоколу с прошивкой.
2. Записывает **`0x30000000`** в регистр `0x20024200` (`WPDMA_INT_STA` clear/ack).
3. Если EMI status не используется на раннем этапе (например, при FWDL), статус читается напрямую из `0x20024200` (`WPDMA_INT_STA`) или путём проверки бита `DDONE` в `R7` (`EVT/TDONE` ring) и `T16` (`FWDL` ring).

---

## 5. Карта EMI и зарезервированной памяти (`phone.dts` + `mt6653SetupMcuEmiAddr`)

### 5.1. Выделенные регионы памяти из `phone.dts` (`wifi@40000000` и `reserved-memory`)

| Назначение | Физический адрес | Размер | Источник |
|---|---|---|---|
| **Conninfra / Wi-Fi Main EMI** | **`0xe5000000`** | **`0x00c00000` (12 MiB)** | `wifi@40000000`: `conninfra-emi-addr`, `conninfra-emi-size` (`phone.dts:19065-19068`), `emi_mem_init` type `2` |
| **Wi-Fi EMI CMA** | **`0xe5c00000`** | `0x00400000` (4 MiB) | `wifi_emi_cma` (`consys@40000000` / `reserved-memory`) |
| **Wi-Fi TX CMA / Cache** | **`0xe7fa0000`** | — | `emi_tx_cma` (из `phone.dts` / `wifi-research.md`) |

### 5.2. Программирование адресов EMI в чип (`mt6653SetupMcuEmiAddr`, `wlan_probe_emi_dis.txt`)

При инициализации чипа (после взятия `DRV_OWN` и до/во время FWDL) драйвер записывает адреса EMI прямо в CSR чипа `MT6653`:
- **Основной EMI (`12 MiB`, `0xe5000000`):**
  - CR `0x20060d1c` (`BAR0 + 0x0e0d1c`) `= emi_base >> 16` (`0xe500`)
  - CR `0x7c05b2e0` (`BAR0 + 0x1ab2e0`) `= emi_size` (`0x00c00000`)
- **Вторичный EMI2 (при наличии):**
  - CR `0x7c05b2ec` (`BAR0 + 0x1ab2ec`) `= emi2_base >> 16`
  - CR `0x7c05b2e4` (`BAR0 + 0x1ab2e4`) `= emi2_size`

### 5.3. Слоты внутри EMI: `mt6653_wifi_misc_rsv_mem_info` (`.data+0x1f670`, 9 записей)

Таблица зарезервированных под-областей внутри EMI (параметры `(slot_id, size)` из `mt6653_structs.txt:108-118`):

| Slot ID | Размер | Предполагаемое назначение (по CONNAC3) |
|---|---|---|
| `0` | `0x0800` (2 KiB) | EMI interrupt status / HIF shared flags |
| `1` | `0x5000` (20 KiB) | EMI FW Log / MBU buffer |
| `2` | `0x0010` (16 B) | Sync flag / state |
| `3` | `0x0010` (16 B) | Sync flag / state |
| `4` | `0x0010` (16 B) | Sync flag / state |
| `5` | `0x5000` (20 KiB) | Дополнительный debug/trace буфер |
| `6` | `0x0010` (16 B) | Sync flag / state |
| `7` | `0x57c0` (~22 KiB) | Калибровка / NVRAM / thermal shared struct |
| `8` | `0x90000` (576 KiB) | Крупная область для FW / MBU / EMI download / coredump |
