# 05. Протокол Low-Power Own, `UniCmd`/`UniEvent`, TXD v3 и Data Path

## 1. Протокол владения питанием шины (FW Own / DRV Own)

На `MT6653` перед любыми операциями с WFDMA, прошивкой или регистрами Wi-Fi домена драйвер обязан захватить логическое владение (**DRV OWN**), а в простое может отдавать его прошивке (**FW OWN**).

Из дизассемблинга `mt6653LowPowerOwnInit`, `mt6653LowPowerOwnSet`, `mt6653LowPowerOwnClear`, `mt6653LowPowerOwnRead` (`wlan_mt6653_dis.txt`) и `asicConnac3xLowPowerOwn*` (`wlan_connac3x_dis.txt`):

| Операция | Действие с регистрами / PCIe Config Space |
|---|---|
| **Init** | `cr_write(0x20060018, 1)` (включение LP interrupt / host own ctrl) |
| **Set (отдать FW OWN)** | `cr_write(0x20060010, 0x1)` (и `0x7c060010 = 1` в connac3x) |
| **Clear (взять DRV OWN)** | `cr_write(0x20060010, 0x2)` (и `0x7c060010 = 2` в connac3x) |
| **Read (проверка владения)** | 1) Чтение PCIe Config Space endpoint `0000:01:00.0`, смещение **`0x48c`**; если **bit 14 == 0**, то **DRV OWN захвачен**!<br>2) Иначе поллинг CR **`0x7c060010`** до условия `(val & 0x4) == 0` (либо timeout MSI vector `27`: `drv_own_host_timeout_irq`). |

> Запись `0x2` в `0x20060010` (`BAR0 + 0x0e0010`) и проверка бита 14 в PCIe cfg `0x48c` (или `0x7c060010 & 4 == 0`) — первая обязательная проверка после PCIe enumeration!

---

## 2. Формат `UniCmdTxd` (`48` байт = `0x30`) и таблицы команд/событий

После запуска RAM-прошивки (`WIFI_START` + `QUERY_STATUS`) всё управление идёт через кольцо **`T15` (`P0T15:AP CMD`, `0x200243f0`)** в новом формате CONNAC3 **Unified Command (`UniCmd`)**.

### 2.1. Заголовок `UniCmdTxd` (`asicConnac3xFillUniCmdTxd`, `wlan_connac3x_dis.txt`)

```c
struct connac3_uni_cmd_txd {
    // DWord 0..7 (32B MAC TXD / HIF header)
    uint32_t dw0;          // +0x00: total_len (48 + payload_len) | 0x01000000
    uint32_t dw1;          // +0x04: BIT(14) (0x4000)
    uint32_t dw2_to_dw7[6];// +0x08..0x1f: 0

    // DWord 8..11 (16B UniCmd header, начиная с +0x20)
    uint16_t len;          // +0x20 (+32): total_len - 0x20 (16 + payload_len)
    uint16_t cid;          // +0x22 (+34): u2CmdID (см. таблицу arUniCmdTable)
    uint8_t  rsv0;         // +0x24 (+36): 0
    uint8_t  pkt_type_id;  // +0x25 (+37): 0xa0 (UNI_CMD_PKT_TYPE_ID)
    uint8_t  frag_num;     // +0x26 (+38): 0
    uint8_t  seq_num;      // +0x27 (+39): ucSeqNum
    uint16_t checksum;     // +0x28 (+40): 0 (если не используется)
    uint8_t  s2d_index;    // +0x2a (+42): ucS2DIndex (0 = H2N/WM, 1 = H2C/WA, 2 = H2CN)
    uint8_t  option;       // +0x2b (+43): ucOpt (BIT(0)=CID_NEED_RSP, BIT(2)=UNSOLICITED/SET, etc.)
    uint32_t rsv1;         // +0x2c (+44): 0
    // +0x30 (+48): начало payload (обычно фиксированный mini-header + TLV теги)!
} __attribute__((packed));
```

### 2.2. Ключевые команды из `arUniCmdTable[0..254]` (для STA bring-up)

Из релокаций `.data`/`.rodata` (`wlan_drv_gen4m_6991_6653.ko`) и `unicmd_builders_dis.txt`:

| `u2CmdID` | Handler в драйвере | Назначение |
|---|---|---|
| `0x02` | `nicUniCmdWsysFwBasicConfig` | Базовая настройка FW (MAC / RX/TX capabilities / 6B параметров: u16, u16, u8 после 4B tag/hdr `0x000c0003`) |
| `0x03` | `nicUniCmdScanReqV2` | Запуск активного/пассивного сканирования (`arSetScanReqTable`, 7 тегов) |
| `0x04` | `nicUniCmdPowerCtrl` | Управление питанием RF/band |
| `0x05` | `nicUniCmdPowerSaveMode` | Режимы энергосбережения (Active / FastPSP / Legacy PSP) |
| `0x07` | `nicUniCmdInstallKey` | Установка PTK/GTK/IGTK ключей (`cnmMemAllocX(..., 0x84)`, при BIP `nicUniCmdBcnProt`) |
| `0x08` | `nicUniCmdInstallDefaultKey` | Индекс ключа по умолчанию (WEP / default key idx) |
| `0x0a` | `nicUniCmdSetRxFilter` | Маска RX-фильтра (Beacons, ProbeResp, Data, Promisc, Mgmt) |
| `0x0f` | `nicUniCmdSetDomain` | Regulatory domain / страна |
| `0x11` | `nicUniCmdBssActivateCtrl` | Активация/деактивация BSS (`bss_idx`, `active`, sub-cmd 1 `0x000c0000` + sub-cmd 2 `0x00200000` dev/bss activate!) |
| `0x12` | `nicUniCmdSetBssInfo` | Настройка параметров BSS (`arSetBssInfoTable`, 15 тегов: Basic, RLM, Rate, Sec, QBSS, HE, EHT, MLD...) |
| `0x13` | `nicUniCmdUpdateStaRec` | Добавление/обновление `STA_REC` (`wlan_idx` для AP/peer, `arUpdateStaRecTable`, 15 тегов) |
| `0x14` | `nicUniCmdRemoveStaRec` | Удаление `STA_REC` при отключении |
| `0x19` | `nicUniCmdSetBssRlm` | Канал, ширина полосы (BW20/40/80/160/320), primary/central freq |
| `0x1b` | `nicUniCmdScanCancel` | Отмена активного сканирования |
| `0x1d` | `nicUniCmdUpdateEdcaSet` | Параметры WMM / EDCA очередей |
| `0x1f`, `0x20` | `nicUniCmdSetTxAmpdu`, `nicUniCmdSetRxAmpdu` | Аппаратная агрегация A-MPDU TX/RX |
| `0xc0` | `nicUniCmdAccessReg` | Чтение/запись CR через MCU |
| `0xc5` | `nicUniCmdWsysFwLog2Host` | Маршрутизация логов прошивки |
| `0xf6` | `nicUniCmdHifCtrl` | HIF control |

### 2.3. Структура TLV в ключевых UniCmd (`unicmd_builders_dis.txt` + `steps/235/output.txt`)

Каждый тег имеет стандартный заголовок TLV `{ uint16_t u2Tag; uint16_t u2Length; uint8_t data[]; }` (длина включает 4 байта самого TLV-заголовка).

1. **`0x03` `nicUniCmdScanReqV2`** (`arSetScanReqTable`, 7 тегов):
   - Фиксированный префикс `4` байта (`+56`: `seq_num`, `+57`: `bss_idx`), далее последовательно вызываются 7 тег-билдеров:
     - Tag 0 (`20` B): `nicUniCmdScanTagReq` (тип скана, dwell time, `scan_func`)
     - Tag 1 (`368` B): `nicUniCmdScanTagSsid` (список SSID до N штук)
     - Tag 2 (`152` B): `nicUniCmdScanTagShortSsid`
     - Tag 3 (`64` B): `nicUniCmdScanTagBssid` (целевой BSSID или wildcard `ff:ff:ff:ff:ff:ff`)
     - Tag 4 (`136` B): `nicUniCmdScanTagChnlInfo` (массив каналов 2.4/5/6 GHz)
     - Tag 5 (`608` B): `nicUniCmdScanTagIe` (дополнительные IE для Probe Request)
     - Tag 6 (`16` B): `nicUniCmdScanTagMisc`

2. **`0x11` `nicUniCmdBssActivateCtrl`** (генерирует два sub-командных сообщения с `ucCmd = 0x11`? Внутри очереди `pCmdQue` создаются 2 элемента: `16` B с `tag=1` / `0x000c0000` для OM/own-MAC activate и `56` B с `tag=2` / `0x00200000` для BSS activate с полями BSSID, `bmc_wlan_idx`, `conn_type`, `bss_idx`, `ucNetTypeIndex`, `omac_idx` и флагами `bssInfoConnType`).

3. **`0x12` `nicUniCmdSetBssInfo`** (`arSetBssInfoTable`, 15 тегов):
   - Префикс `4` B (`+56`: `bss_idx`), далее 15 тегов:
     - `0` Basic (`32` B), `1` RLM (`44` B), `2` Rate (`16` B), `3` Sec (`8` B), `4` Qbss (`8` B), `5` Sap (`40` B), `6` P2p (`8` B), `7` He (`16` B), `8` BssColor (`8` B), `9` Eht (`16` B), `10` MBSSID (`8` B), `11` Wapi (`8` B), `12` StaIot (`16` B), `13` Mld (`20` B), `14` MaxIdlePeriod (`8` B).

4. **`0x13` `nicUniCmdUpdateStaRec`** (`arUpdateStaRecTable`, 15 тегов):
   - Префикс `8` B (`+56`: `bss_idx`, `+57`: `wlan_idx`, `+62`: `0`), далее 15 тегов:
     - `0` Basic (`20` B), `1` HtInfo (`8` B), `2` VhtInfo (`16` B), `3` HeBasic (`28` B), `4` He6gCap (`8` B), `5` State (`16` B: `STATE_1` Unauth -> `STATE_2` Auth -> `STATE_3` Assoc/PortAuthorized), `6` PhyInfo (`12` B), `7` RA (`16` B), `8` BAOffload (`16` B), `9` Uapsd (`8` B), `10` Bfee (`8` B), `11` EhtInfo (`40` B), `12` EhtMld (`16` B), `13` MldSetup (`32` B), `14` MlrInfo (`8` B).

5. **`0x07` `nicUniCmdInstallKey`**:
   - Аллокация `0x84` (132) байта (`payload = 0x4c` = 76 байт):
     - `+64`: `0x00440027` (Tag/Len), `+68..71`: `add/remove`, `tx/rx`, `key_idx`, `cipher`, `+72`: `wlan_idx` (u32/u16) и `bss_idx`, `+78..83`: peer MAC address (6 байт), `+84..131`: 48 байт key material (`key[32]` + MIC/PN/len).

### 2.4. Таблицы событий: `arUniEventTable` и `arEventTable`

Приходящие в кольцо `R7` (`P0R7:AP EVT/TDONE`) пакеты разбираются в `nicRxProcessEventPacket` (`wlan_core_paths_dis.txt`):
- **`arUniEventTable`** (`ucEID == 0xe0` / UniEvent):
  - `0x0e`: `ScanDone` (завершение сканирования; сами Probe Response / Beacon приходят как RX management-кадры по `R4`/`R5`)
  - `0x0f`: `StaRec` (`nicUniCmdStaRecHandleEventPkt`)
  - `0x12`: `AddKeyDone` (`nicUniCmdEventInstallKey`)
  - `0x27`: `ChEvent` (переключение канала)
  - `0x2d`: `StatusToHost` (ответ статуса UniCmd с `seq_num` и `status`)
- **`arEventTable`**: legacy события (включая `INIT_EVENT_ID_*` при загрузке прошивки: `0x01`, `0x03`, `0x04`).

---

## 3. Data Path: TX (`TXD v3` + MSDU Token) и RX (`R4/R5` + `R7` MSDU Report)

### 3.1. Выбор TX кольца и отправка (`halWpdmaWriteMsdu` & `halWpdmaWriteData`)

Из `steps/212/output.txt` (`wlan_wpdma_dis.txt`):
- `halWpdmaWriteMsdu` распределяет исходящие пакеты по кольцам (переменная `w28`):
  - Если high-prio EAPOL/DHCP (`nicTxIsPrioPackets`) -> кольцо **`4`** (`P0T3:AP DATA4`, `0x20024340`).
  - Если BMC (broadcast/multicast) -> кольцо **`5`** (`P0T3:AP DATA5`, `0x20024350`).
  - Обычный трафик -> кольца **`0..3`** (`P0T0..P0T3`, `0x20024300..330`).
- Перед отправкой `halWpdmaWriteData` выделяет/заполняет **TXD v3** через `nic_txd_v3_compose` (`0xa6984`, `steps/247/output.txt`), куда прописываются:
  - длина кадра (`TX_BYTE_COUNT`), `wlan_idx` (`nicTxGetWlanIdx`), `omac_idx` (из `BSS_INFO+104`, биты `[30:25]` в `DW1`), формат заголовка 802.3 (`EtherType` / HW Ethernet->802.11 offload!) или 802.11 (для Mgmt/EAPOL), тип шифрования, TID/WMM очередь и **MSDU Token ID (`u2MsduToken`)**.
- В TX-кольцо кладётся DMAD (`16` B) с физическим адресом буфера `[TXD_V3 + payload]` (либо `sdp0 = TXD`, `sdp1 = payload`), а драйвер запоминает `token_id -> skb/mbuf` в таблице токенов (макс. ID до `0x150`+ в зависимости от пула).

### 3.2. Освобождение TX-буферов: `halRxProcessMsduReport` (`0x15d994`)

- Когда `MT6653` передал кадры в эфир, он возвращает **MSDU Report** пакет в кольцо **`R7` (`AP EVT/TDONE`, `0x20024570`)**.
- Из `steps/247/output.txt:100-156`:
  - `halRxProcessMsduReport` читает формат версии (`[buf+6] & 0x7`): для v3 (`== 3`) число записей `cnt = [buf+2] & 0x3ff` (до `0x150` = 336 токенов в одном отчёте).
  - Проходит по 32-битным словам с `+8`: извлекает `token_id = word >> 16` (и статистику air/mac delay `word & 0x1fff`, `(word >> 13) & 3` для v3 без флага `bit 31`), вызывает `halProcessToken(glInfo, token_id)`, освобождая соответствующий TX DMA буфер и уведомляя стек (`kalSetTxEvent2Hif`).

### 3.3. Приём данных и Beacon/Mgmt кадров: `halRxReceiveRFBs` (`0x15df88`)

- Из `halWpdmaAllocRing`:
  - `R4` (`P0R4:AP DATA0`, индекс `0`): буферы размером **`2352` (`0x930`) байт** — сюда поступают 802.11/802.3 data-пакеты и перехваченные management-кадры (Beacon, Probe Response, Auth, AssocResp, Deauth, EAPOL).
  - `R5` (`P0R5:AP DATA1`, индекс `2`): дополнительные 2352-байтные RX буферы (второй band / поток).
  - `R7` (`P0R7:AP EVT/TDONE`, индекс `1`): буферы **`3840` (`0xf00`) байт** — сюда приходят `UniEvent` и `MSDU Report`.
- Каждое RX-сообщение начинается с **RXD** (MediaTek CONNAC3 RX Descriptor) с указанием `RX_BYTE_COUNT`, `PKT_TYPE` (`0` = TXS/TDONE, `1` = RXV/EVT, `2` = RXD Data/Mgmt, `7` = SW_MSG/ICS и т.п.), `wlan_idx`, `rssi`, и смещения до начала 802.11 / 802.3 payload.
