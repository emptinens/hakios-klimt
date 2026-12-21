# 04. Инициализация MCU, бинарные форматы прошивки и протокол FWDL

## 1. Последовательность `mt6653_mcu_init` (`wlan_mt6653_dis.txt`)

Перед загрузкой прошивки `mt6653_mcu_init` (в сочетании с `mt6653LowPowerOwnClear` / `mt6653SetupMcuEmiAddr`) переводит чип в управляемое хостом состояние:

1. **Сброс флагов / LP регистров:**
   - `cr_write(0x70025214, 0)` (L2/reset scratch в CBTOP)
   - `cr_write(0x20060128, 0)`
2. **Ожидание готовности Chip ID (`0x1d1e`):**
   - Поллинг **`0x7c05b160`** (`BAR0 + 0x1ab160`) (и запасной регистр `0x81021604` через L1/L2 remap) до появления значения **`0x1d1e`** (либо проверка CHIP ID `0x6653` в `0x200600f0` / `0x70010200`).
3. **Включение 32K и тактирования CBTOP:**
   - Вызов `connv3_ext_32k_on()`.
   - `cr_write(0x70003304, 0x06030138)`
   - Последовательность переключения клока/сброса в `0x70000244`:
     `0x000f0000` -> `0x001f0000` -> `0x011f0000`
   - Контрольное чтение `0x70000248` и `0x70025030`.
4. **SKU FEM флаг и прерывание PCIe RC:**
   - Вызов `connfem_sku_flag_u8(0, "fe-bt-wf-usage", ...)`.
   - `ioremap_prot(0x16910000, 0x2000)` -> `pcie_vir_addr`.
   - `mt6653InitPcieInt`: если `!kalIsSupportPcieL2()`, запись `cr_write(0x74030d14, 1)`; запись **`0x08021000`** в `pcie_vir_addr + 0x74` (`0x16910074`).
5. **Запрос владения шиной (DRV OWN):**
   - См. `05-mcu-commands-and-datapath.md` (`0x20060018 = 1`, `0x20060010 = 2`, ожидание бита 14 в PCIe cfg `0x48c` == 0).
6. **Настройка EMI и WFDMA:**
   - `mt6653SetupMcuEmiAddr` (`0x20060d1c`, `0x7c05b2e0`)
   - `halWpdmaAllocRing` -> `mt6653WpdmaConfig` (`0x20024208 = 0x5030b855`).

---

## 2. Бинарные форматы прошивок в `/vendor/firmware/`

Имя flavor для MT6653 (`phone.dts`: `flavor-bin = "2g2a"`): загружаются файлы с суффиксом `_2g2a_1`.

### 2.1. Patch бинарник: `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin` (`382 816` байт)

Используется формат **Patch V2** (`wlanDownloadPatch` / `wlanImageSectionDownloadStatus`):
- **Глобальный заголовок (48 байт = `0x30`):**
  - `+0x00..0x0f`: Build date ASCII: `"20251223181631a\n"`
  - `+0x10..0x13`: Platform ASCII: `"ALPS"`
  - `+0x14..0x17`: `hw_sw_ver` = `0x108a108a` (`ff ff ff ff` в `+0x18`)
  - `+0x20`: `magic / crc` = `0x11223344`
  - `+0x24..0x2f`: версия заголовка / флаги (`0x04000000`, `0x02000000`)
- **Заголовок дескрипторов (`0x30..0x5f`):**
  - `+0x30`: `0xffff0000`, далее резерв и количество секций (`2` секции)
- **Таблица секций (по `64` байта каждая, начиная с `0x60`):**
  - **Секция 0 (`0x60..0x9f`):** `type=0x02000300`, `payload_offset=0xe0`, `target_addr = 0x40070100`, `size = 0x00009000` (36 KiB), `data_mode = 0x00010000` (encryption/key-index/mode bits).
  - **Секция 1 (`0xa0..0xdf`):** `type=0x02000300`, `payload_offset=0x010820`? (или offset/crc в байтах `0xa4..0xaf`), `target_addr = 0x40cf0400`, `size = 0x000001e0`? (по реальному дампу: `0x40cf0400`, `0x1e0`, `data_mode = 0x00010000`), а далее на `+0xe0` начинается зашифрованный/упакованный бинарный payload.
  *(При загрузке драйвер парсит дескриптор секции в `wlanPatchParseHeader` и скармливает чипу `target_addr`, `size`, `data_mode` из самой структуры заголовка, не хардкодя адреса.)*

### 2.2. RAM и PHY бинарники: `WIFI_RAM_CODE_MT6653_2g2a_1.bin` (`1 705 292` B) и `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` (`144 828` B)

Используется формат **CONNAC3 Firmware Tailer** (`wlanConnacFormatDownload`, `wlanGetConnacFwInfo`):
В самом конце файла находится tailer с магической подписью **`____000000`**:

1. **`WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` (`0x235bc` B):**
   - Магия `____000000` на смещении `0x2359f`, далее дата сборки `"20251223181611"` и `4`-байтовая контрольная сумма (`0x991fde6d`).
   - Непосредственно перед магией лежат записи секций (по `48` байт = `0x30` каждая):
     - секции с `addr` / `len` (`0x40000000` / `0x00e35086`?, `0x60000000` / `0x005b1086`, `0x80000000` / `0x00a5d086`, `0xa0000000` / `0x00505086` — обратите внимание на поля `feature_set` / `dl_addr` / `dl_len` и число секций `4` в байтах `0x2359a..9e`).

2. **`WIFI_RAM_CODE_MT6653_2g2a_1.bin` (`0x1a054c` B):**
   - Магия `____000000` на смещении `0x1a052f`, дата `"20251223181707"`, tailer info на `0x1a0528` (`0x19`? eco/region, `0x06` = 6 секций?, формат v`2`, `1`).
   - Присутствуют 6 секций (адреса в памяти WM/WA CPU: `0x00bad000`, `0x0ffbd0e0`, `0x02afd0e0`, `0x00ffd0e0` и др.), одна из которых содержит точку входа **`entry_addr`** для команды `WIFI_START` (`0x02`).

> **Важно:** точное смещение каждого поля структуры `tailer` и `section_info` в `wlan_fw_dl_dis.txt` (`wlanGetConnacFwInfo`, `wlanConnacFormatDownload`) считывается с конца файла (`len - sizeof(tailer_common)`): драйвер читает `u1NumOfRegion` (`0x4` для PHY, `0x6` для RAM), отступает назад `u1NumOfRegion * sizeof(section_info)` (`0x30` байт на секцию) и последовательно загружает все секции с начала файла.

---

## 3. Формат `InitCmdTxd` (`64` байта = `0x40`)

Из дизассемблинга `asicConnac3xFillInitCmdTxd` (`wlan_fw_dl_dis.txt`):

Все команды инициализации и загрузки прошивки отправляются в кольцо **`T16` (`P0T16:FWDL`, `0x20024400`)** с заголовком длиной ровно **`64` байта (`0x40`)**:

```c
struct connac3_init_cmd_txd {
    // DWord 0..7 (32B MAC TXD / HIF header)
    uint32_t dw0;          // +0x00: TX_BYTE_COUNT[15:0] = total_len (64 + payload_len)
                           //        PKT_FT[24:23] / CMD_TYPE: bits [24:23] = 0x2 (0x01000000) или 0x3 (0x01800000)
    uint32_t dw1;          // +0x04: BIT(14) (0x4000) = Header format / Long/CMD indicator
    uint32_t dw2_to_dw7[6];// +0x08..0x1f: нули (зарезервировано TXD)

    // DWord 8..15 (32B InitCmd header, начиная с +0x20)
    uint16_t len;          // +0x20: total_len - 0x20 (32 + payload_len)
    uint16_t pq_id;        // +0x22: 0x0000 (или queue ID)
    uint8_t  pkt_type_id;  // +0x24? Wait: в asicConnac3xFillInitCmdTxd:
                           //        +0x24 (+36): ucCmdID (Init Command ID!)
                           //        +0x25 (+37): ucPktTypeID (0xa0 для TX_CMD)
                           //        +0x26 (+38): ucReserved (0)
                           //        +0x27 (+39): ucSeqNum (инкрементируемый seq_no)
    uint8_t  rsv[24];      // +0x28..0x3f: нули
    // +0x40: начало payload команды!
} __attribute__((packed));
```
*(Точные смещения `+0`, `+4`, `+32`, `+36`, `+37`, `+39`, `+64` подтверждены инструкциями `strh/strb` в `asicConnac3xFillInitCmdTxd`.)*

---

## 4. Таблица команд `INIT_CMD_ID_*` и последовательность `wlanDownloadFW`

Из `wlan_fw_dl_dis.txt` (`wlanDownloadPatch`, `wlanPatchSendComplete`, `wlanConnacFormatDownload`, `wlanDownloadEMISectionViaDma`, `wlanConfigWifiFunc`):

### 4.1. Команды и ожидаемые события (`R7` = `AP EVT/TDONE`)

| `ucCmdID` | Символическое имя | Payload (после +0x40) | Ожидаемый `ucEvtID` | Назначение |
|---|---|---|---|---|
| **`0x10`** | `INIT_CMD_ID_PATCH_SEMA_CTRL` | `4 B`: `{ uint32_t get_sema = 1 }` (или `0` release) | `0x04` | Захват семафора перед загрузкой патча (если статус = already downloaded, патч можно пропустить!) |
| **`0x05`** | `INIT_CMD_ID_PATCH_START` | `12 B`: `{ uint32_t addr, len, data_mode }` | `0x01` | Инициализация загрузки одной секции ROM Patch |
| **`0x00`** | `INIT_CMD_ID_DATA` (Scatter) | до `0x800` (`2048` B) сырых байт секции | — (нет event на каждый чанк, только DMA done!) | Потоковая пересылка кусков Patch / RAM / PHY (чанки по 2048 B) |
| **`0x07`** | `INIT_CMD_ID_PATCH_FINISH` | `4 B`: `{ uint32_t zero = 0 }` | `0x01` | Финализация и активация ROM Patch |
| **`0x01`** | `INIT_CMD_ID_DOWNLOAD_CONFIG` | `12 B`: `{ uint32_t addr, len, data_mode }` | `0x01` | Конфигурация загрузки одной секции RAM / PHY |
| **`0x22`** | `INIT_CMD_ID_EMI_DMA_QUERY` | Query DMA | — | Запрос поддержки DMA загрузки через EMI (`wlanDownloadEMISectionViaDma`) |
| **`0x23`** | `INIT_CMD_ID_EMI_DMA_CONFIG` | Адрес EMI + размер + target addr | — | Копирование секции через EMI DMA |
| **`0x24`** | `INIT_CMD_ID_EMI_DMA_START` | Запуск DMA | — | Старт переноса секции из EMI в память MCU |
| **`0x02`** | `INIT_CMD_ID_WIFI_START` | `8 B`: `{ uint32_t override_flags, entry_addr }` | `0x01` | Запуск загруженной RAM прошивки MCU по `entry_addr`! |
| **`0x04`** | `INIT_CMD_ID_QUERY_STATUS` | `0 B` | `0x03` | Проверка статуса готовности (FW ready loop после `WIFI_START`) |

### 4.2. Полный алгоритм `wlanDownloadFW` (`wlan_fw_dl_dis.txt`)

1. `halEnableFWDownload(1)` — разрешает FWDL путь в WFDMA/TOP.
2. **`mt6653_wlanDownloadPatch()`**:
   - Отправить `0x10` (`PATCH_SEMA_CTRL`, `1`) -> дождаться `evt 0x04`.
   - Если статус говорит "patch not downloaded":
     - Для каждой секции в `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin`:
       - Отправить `0x05` (`PATCH_START` с `addr, len, data_mode`) -> дождаться `evt 0x01`.
       - Отправить данные чанками по `0x800` байт командой `0x00` (`INIT_CMD_ID_DATA`).
     - Отправить `0x07` (`PATCH_FINISH`, `0`) -> дождаться `evt 0x01`.
   - Отправить `0x10` (`PATCH_SEMA_CTRL`, `0`) -> освободить семафор (если требуется) / при необходимости сбросить `0x70025214 = 0x800`.
3. `kalSyncTimeToFW()` — синхронизация wall-clock времени с MCU.
4. **`wlanPhyAction()`** — загрузка `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` через `0x01` + `0x00` (и/или EMI DMA `0x22..0x24`).
5. `wlanDownloadDspFw()` — если присутствует DSP секция.
6. **`wlanConnacFormatDownload()`** — загрузка `WIFI_RAM_CODE_MT6653_2g2a_1.bin` (тип `0` WM RAM, при наличии тип `1` WA RAM) по всем секциям из tailer: для каждой секции `0x01` -> чанки `0x00` по `2048` B (или EMI DMA `0x23/0x24`).
7. **`wlanConfigWifiFunc()`** — отправка `0x02` (`WIFI_START`, `{override, entry_addr}`), ожидание `evt 0x01`.
8. Поллинг **`0x04` (`QUERY_STATUS`)** до получения `evt 0x03` со статусом готовности MCU (FW calibration done / ready for `UniCmd`).
