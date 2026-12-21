# 06. Интеграция в HakiOS и поэтапный план реализации `drivers/board/mt6653.c`

## 1. Архитектура существующего Wi-Fi стека в HakiOS

В репозитории `` уже реализована чёткая абстракция между платоспецифичным драйвером Wi-Fi, IOKit `IO80211Interface` и сетевым слоем XNU:

### 1.1. Ключевые точки сопряжения (проверено в коде)

| Файл | Символы / Интерфейс | Роль в HakiOS |
|---|---|---|
| `drivers/iokit/BoardWLAN.cpp` | `void HakiosWLANStart(const char *interface, const uint8_t *address);` | Создаёт и регистрирует IOKit контроллер `BoardWLAN` (`IO80211Controller` / `IO80211Interface`) с 6-байтовым MAC-адресом |
| `include/board/sta.h` + `drivers/board/sta.c` | `struct hakios_sta_ops`, `hakios_sta_attach(ops)`, `hakios_sta_lost(error)` | Высокоуровневая STA state-machine (`power`, `scan`, `heard`, `join`, `leave`, `state`, `channels`, `address[6]`) + кэш найденных BSSID |
| `drivers/board/apple80211.c` | `SIOCGA80211` / `SIOCSA80211` | Транслирует iOS/macOS Apple80211 ioctl (`airportd` / `WiFiManager`) в вызовы `hakios_sta_ops` и WPA/supplicant |
| `drivers/board/drivers.c:144-146` | `if (CONFIG_WIFI_WCN6750) hakios_wifi_init();` (boot-arg `wifi=1`) | Инициализирует Wi-Fi драйвер на этапе старта board-драйверов |
| `drivers/board/Kconfig` | `CONFIG_WIFI_WCN6750` | Место для добавления `CONFIG_WIFI_MT6653` |
| `drivers/board/lx.c` & `include/board/lx.h` | `lx_os_*`, `hakios_lx_start/stop/prepare/transmit` | Совместимый слой для Linux-порт драйверов (slab, `sk_buff`, `napi`, `workqueue`, `irq`) — полезен как шпаргалка/опция, но для `MT6653` **проще и надёжнее писать прямой чистый драйвер поверх `hakios_sta_ops` + XNU DMA/net**, без эмуляции полного `ath11k`/`gen4m` |

### 1.2. Требуемый контракт `struct hakios_sta_ops` (`include/board/sta.h`)

Новый драйвер `drivers/board/mt6653.c` должен реализовать 6 callback-функций и MAC-адрес:
1. `int power(int on)` — поднять питание/PCIe/FWDL при `on=1` (или перевести в standby/LP при `on=0`), выставить MAC-адрес `ops.address[6]`.
2. `int scan(const char *ssid, size_t ssid_len)` — отправить `UniCmd 0x03 (ScanReqV2)` на все каналы `channels[]` и вызывать `hakios_sta_heard(...)` по мере прихода Beacon / Probe Response в кольце `R4`/`R5`, а также обработать `UniEvent 0x0e (ScanDone)`.
3. `int join(const struct hakios_sta_join *req)` — `BssActivateCtrl` (`0x11`) -> `SetBssInfo` (`0x12`) -> Auth / Assoc (802.11 mgmt frames через TX/RX или `UpdateStaRec` `0x13`) -> 4-way handshake (EAPOL через сетевой стек или supplicant в `sta.c`) -> `InstallKey` (`0x07`) PTK/GTK.
4. `int leave(void)` — отправка Deauth + `RemoveStaRec` (`0x14`) + деактивация BSS (`0x11`).
5. `int state(void)` — текущее состояние подключения (IDLE / SCANNING / AUTH / ASSOC / RUN).
6. `int channels(uint32_t *out, size_t max)` — список разрешённых каналов (2.4 GHz `1..13`, 5 GHz `36..165`).

---

## 2. Поэтапный план bring-up `drivers/board/mt6653.c` (`S1`..`S6`)

Чтобы не утонуть в сложности CONNAC3 (15 тегов `SetBssInfo`, 15 тегов `UpdateStaRec`, EHT/MLO), рекомендуется строгая поэтапная разработка с жёсткими Gate-проверками на каждом шаге:

### Этап S1: Питание `connv3` и GPIO (без PCIe)
- **Реализация:** функция `mt6653_power_gpio_on()` над `GPIO@1002d000`:
  - `GPIO 137` (`POR_RST`) -> low/PD, конфигурация `GPIO 128`, `130`, `131`.
  - Пауза ~50–100 ms, `GPIO 201` (`PMIC_EN`) -> `1`, пауза ~100 ms.
  - Проверка уровня `GPIO 202` (`FAULTB == 1`).
- **Gate check:** `FAULTB` стабильно `1`, отсутствует падение напряжения / просадка по PMIC.

### Этап S2: Хост-контроллер PCIe Gen3 (`0x16910000`) и MSI
- **Реализация:** минимальный RC-драйвер `mtk_pcie_gen3.c` (или модуль внутри `mt6653.c`):
  - ARM SMC `0xc200052f` (проверить доступность или работу при включённом из bootloader домене).
  - Инициализация PHY `0x16900000` (необходимый минимум из `mtk_pcie_phy_init_6991`).
  - Последовательность `mtk_pcie_pre_init_6991` (`MAC+0xd2c`, `+0x1a8`, `+0x340`, `PEXTP@0x169b0000+0x20/+0x7c`).
  - `mtk_pcie_startup_port`: `MAC+0x80 |= 1`, `MAC+0x9c = 0x06040000`, `PERST#` (`MAC+0x148` `|= 0xf` -> 50ms -> `&= ~7` -> 50ms -> `&= ~0xf`).
  - Поллинг Link Up (`MAC+0x154 & 0x100`).
  - Config access через `MAC+0x140` / `MAC+0x1000`: найти `00:01:00` (`14c3:6653`), прописать `BAR0 = 0x50000000`, `BAR2 = 0x50200000`, `Command |= Mem | BusMaster | INTx_Disable` (`0x0406`), настроить outbound ATU (`MAC+0xc00..0xc80`), принудительно отключить L1.2/ASPM для надёжности первого запуска.
  - Настроить MSI (минимум vector `0`: `conn_hif_host_int` + маппинг на GIC SPI через XNU `PE_install_interrupt_handler`).
- **Gate check:** PCI Vendor/Device читается как `0x665314c3`, `BAR0` замаплен, чтение `BAR0 + 0x0e00f0` (CR `0x200600f0`) возвращает **`0x6653`**.

### Этап S3: Регистры чипа, DRV_OWN, EMI и WFDMA кольца
- **Реализация:**
  - Хелпер `mt6653_cr_read/write(addr)`: таблица из 79 статических диапазонов + L1 (`0x2009500c` / `0x70026554`) + L2 (`0x830c0120`) remap.
  - `mt6653_drv_own_clear()`: `0x20060018 = 1`, `0x20060010 = 2`, ожидание `(pci_cfg_read32(0x48c) & (1<<14)) == 0`.
  - Поллинг `0x7c05b160` == `0x1d1e` + CBTOP клок (`0x70003304`, `0x70000244`).
  - Выделение `12 MiB` некэшируемого физического буфера (или из области `0xe5000000` из `reserved-memory`, строго выровненного и 36-bit DMA accessible), запись `0x20060d1c = base >> 16`, `0x7c05b2e0 = size`.
  - Аллокация 16-байтовых DMAD-колец в uncached DMA-памяти (< 64 GiB / 36-bit PA): минимальный набор — `T16 (FWDL)`, `T15 (AP CMD)`, `T0 (AP DATA0)`, `R4 (AP DATA0)`, `R7 (AP EVT/TDONE)`.
  - Инициализация `WPDMA_GLO_CFG` (`0x20024208 = 0x5030b855`) и `mt6653InitPcieInt` (`0x74030d14 = 1`, `0x16910074 = 0x08021000`).
- **Gate check:** `WPDMA_GLO_CFG` активен, `T16`/`T15`/`R7` счётчики `DMA_IDX` живы, прерывания приходят (или работают в режиме поллинга).

### Этап S4: Загрузка прошивки (FWDL)
- **Реализация:** встроить/подгружать из initramfs или диска 3 бинарника:
  - `WIFI_MT6653_PATCH_MCU_2g2a_1_hdr.bin` (`382 816` B)
  - `WIFI_MT6653_PHY_RAM_CODE_2g2a_1.bin` (`144 828` B)
  - `WIFI_RAM_CODE_MT6653_2g2a_1.bin` (`1 705 292` B)
- Парсеры Patch V2 (секции с `0x60`) и CONNAC3 Tailer (`____000000`) + отправка `InitCmdTxd` (64B) в `T16`:
  `0x10` (sema) -> `0x05` (patch start) -> `0x00` (chunks 2048B) -> `0x07` (patch finish) -> PHY & RAM sections (`0x01` + `0x00`) -> `0x02` (`WIFI_START`) -> поллинг `0x04` (`QUERY_STATUS`).
- **Gate check:** FW отвечает `evt 0x03` READY; `UniCmd 0x02 (WsysFwBasicConfig)` возвращает `StatusToHost` успех; `MAC` адрес чипа прочитан/установлен, `HakiosWLANStart("en0", mac)` создаёт `en0`.

### Этап S5: Пассивное/активное сканирование (`ScanReqV2`)
- **Реализация:**
  - `UniCmd 0x0a` (`SetRxFilter`: разрешить Beacons & ProbeResp), `UniCmd 0x11` (`BssActivateCtrl` sub-cmd 1+2 для STA BSS 0), `UniCmd 0x03` (`ScanReqV2`: минимум теги `Req`, `Bssid=ff:ff:ff:ff:ff:ff`, `ChnlInfo` для 2.4/5 GHz).
  - В обработчике RX кольца `R4`: парсинг RXD заголовка -> выделение 802.11 Beacon/ProbeResp -> вызов `hakios_sta_heard(...)` с SSID, BSSID, channel, RSSI, security RSN/WPA IE.
  - По приходу `UniEvent 0x0e (ScanDone)` в `R7` — завершить скан.
- **Gate check:** `airport` / `apple80211` в HakiOS видит реальные соседние точки доступа с корректными RSSI и каналами.

### Этап S6: Подключение (WPA2/Open) и Data Path (`TXD v3`)
- **Реализация:**
  - Для быстрого прототипирования начинать с **Open** / **WPA2-PSK** (отложив 802.11be EHT/MLO теги `SetBssInfo`/`UpdateStaRec`, так как `wifi.cfg` показывает, что AP/P2P режимы могут работать без EHT):
    1. `SetBssInfo` (`0x12`) + `SetBssRlm` (`0x19`) на канал выбранной AP.
    2. `UpdateStaRec` (`0x13` с `STATE_1`) -> 802.11 Auth + AssocReq (через `T0` с 802.11 mgmt TXD v3) -> приём Auth/AssocResp в `R4`.
    3. `UpdateStaRec` (`STATE_2` + HT/VHT/HE capabilities, AID).
    4. Для WPA2: 4-way handshake EAPOL поверх `T0`/`R4` -> `InstallKey` (`0x07`) PTK и GTK -> `UpdateStaRec` (`STATE_3` authorized).
  - TX данных: преобразование исходящего Ethernet-кадра (`mbuf`/packet) в `TXD v3` (`802.3` HW header translation mode) + привязка к `token_id`, отправка в `T0`.
  - TX completion: разбор `MSDU Report` из `R7` -> освобождение буфера `token_id`.
  - RX данных: разбор RXD из `R4` (режим `802.3` de-encapsulation или `802.11->802.3`) -> передача в сетевой интерфейс HakiOS (`en0`).
- **Gate check:** успешный DHCP lease и `ping` шлюза через `MT6653` в HakiOS.

---

## 3. Ключевые риски и меры предосторожности

1. **Кэш-когерентность (ARM64):** PCIe DMA на `MT6991` может требовать явного `dc civac` / `dmb ishst` или использования Device/Normal-NC памяти (`dma-coherent` в `phone.dts` у `pcie0` следует проверить; при отсутствии — обязательны cache clean перед TX и cache invalidate перед чтением RX буферов и EMI status).
2. **36-битные адреса DMA:** `MT6653` ограничен `dma_mask_bits = 36` (`0..64 GiB`), но вся RAM `klimt` физически ниже `64 GiB`, поэтому `(pa >> 32) & 0xf` в `DMAD.info[3:0]` достаточно (однако при аллокации нужно проверять, что физический адрес `< 0x10_0000_0000`).
3. **Отсутствие `co_clock` / 32K без `MT6685`:** если к моменту запуска Wi-Fi драйвер `MT6685` / `srclken_rc@1c011000` не переведён в нужный режим или ASPM L1.2 срабатывает агрессивно, чип может зависнуть на этапе `0x7c05b160` или `DRV_OWN`. На этапах S2–S5 **ASPM L1/L1.2 и FW OWN лучше полностью отключить**.
4. **SMC `0xc200052f`:** в `mtk_pcie_power_up` вызывается ARM SMC `0xc200052f` с `port_id = 0`. Если загрузчик (LK / UEFI / BootROM) уже не оставил порт включённым, этот SMC-вызов необходимо повторить в HakiOS в самом начале этапа S2.
