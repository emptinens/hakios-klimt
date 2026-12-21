# План bring-up USB в HakiOS (XNU + iOS 16.5) на `klimt`

Источники доказательств: `drivers/board/mtk_pmif.c`, `drivers/board/mt6379_chg.c`, `drivers/board/goodix_mtk.c`, `drivers/board/drivers.c`, `drivers/board/net.c`, `include/board/net.h`, `drivers/iokit/MiniIONetworkStack.cpp`, а также отчёты `01`–`05`.

---

## 1. Стратегический выбор: Device Mode vs Host Mode первым

| Критерий | **Вариант A: Device Mode (`mtu3`) + CDC-ECM / RNDIS** | **Вариант B: Host Mode (`xhci0`)** |
|---|---|---|
| **Цель для HakiOS** | Мгновенно дать **Ethernet по USB-кабелю (`en0` или `en1`)** на хост-ПК (`ping`, `ssh`, `nc`, загрузка файлов/символов, отладка сети до Wi-Fi!) + база для будущего `usbmuxd` | Подключение флешек, USB-Ethernet адаптеров (`CDC-ECM`/`NCM`), клавиатур к телефону через OTG |
| **Что уже работает на старте ядра** | Загрузчик (LK/fastboot) при подключении кабеля к ПК **уже оставляет PHY/eUSB2 Repeater/VBUS/SPM/Clocks частично поднятыми**; не нужно генерировать 5V VBUS boost и управлять Type-C CC/VCONN | Нужно поднимать **5V OTG boost** на MT6379 (`0x108`), следить за Type-C (`0x41d`), отключать `mtu3` device, настраивать Host-режим `u2phy0`/`u3phy0`/xHCI и писать полноценный стек `IOUSBHost` + драйверы классов |
| **Сложность драйвера** | **Низкая/средняя (~600–900 строк C)**: EP0 (PIO через `MAC+0x300`) + 2 Bulk EP (TX/RX QMU GPD, 16 байт/дескриптор) + интеграция с уже готовым **`hakios_net_attach()`**! | **Высокая**: полный xHCI ring/context/TRB manager + USB enumeration + Hub + Class drivers |
| **Рекомендация** | **Начинать строго с Device Mode (`CDC-ECM` поверх `mtu3` HS)** | Делать вторым этапом после отладки PMIF write, SPM/Clocks и PHY |

> **Почему CDC-ECM (а не RNDIS или NCM) первым?**
> На стороне Linux-хоста (`cdc_ether.ko` уже стандартный везде в Linux и macOS!) **USB CDC-ECM** не требует ни stateful control-channel протокола (как `mtk_usb_f_rndis.ko` с `RNDIS_MSG_INIT` / OID), ни сложного упаковки/агрегации NTB/NDP заголовков (как `cdc_ncm.ko`). В **CDC-ECM** каждый USB Bulk IN/OUT трансфер — это **один чистый Ethernet-фрейм** (до `1514` байт), который напрямую передаётся в `hakios_net_input()` и берётся из `link->transmit(mbuf, len)` (`include/board/net.h`)!
> *Альтернатива с USB-NCM/usbmux*: после запуска Bulk IN/OUT на QMU добавить `usbmuxd` (ещё два Bulk EP с простыми пакетами без сетевого заголовка) или `RNDIS`/`NCM` — вопрос пары сотен строк поверх того же `mtu3` драйвера.

---

## 2. Что уже есть в HakiOS и чего не хватает

### 2.1. Уже имеется в репозитории HakiOS (проверено)
1. **`drivers/board/mtk_pmif.c`**: `hakios_pmif_init()` уже мапит SPMI PMIF `0x1c01a000` в `hakios_drivers_init()` (`drivers/board/drivers.c:129`) и даёт `hakios_pmif_read(sid, addr, buf, len)`.
2. **`drivers/board/goodix_mtk.c`**: в строках `685–725+` уже реализована локальная функция `pmif_spmi_write8(uint8_t sid, uint16_t addr, uint8_t val)` — её логику нужно вынести в публичный `hakios_pmif_write8()` в `mtk_pmif.c` (если потребуется перенастраивать MT6379 eUSB2 repeater или включать 5V OTG boost).
3. **`drivers/board/mt6379_chg.c`**: уже читает `0x121` (`CHG_IC_STAT_REG`) и `0x601` (`CHG_PORT_STAT_REG`) со slave `0x0e`.
4. **`drivers/board/net.c` + `include/board/net.h`**: готовая сетевая обвязка BSD Ethernet `en0` / `en1` (`HAKIOS_NET_UNITS = 2`).
   - В `net.c` интерфейс создаётся с потоком опроса `net_thread` (опрашивает `link->poll()` каждые 2 мс при трафике и каждые 10 мс в простое!), то есть **на первом этапе даже не требуются IRQ — всё работает в polling mode**!
   - Обратите внимание на `net.h`: `unit = 0` (`en0`) сейчас зарезервирован под Wi-Fi (`wireless=true` или `virtio_net=1`), а `unit = 1` (`en1`) — под модем (`hakios_cell.c`). Пока Wi-Fi/модем не привязаны (или если выделить `unit = 0` при `wireless = false`, или увеличить `HAKIOS_NET_UNITS` до 3 для `en2`), USB-сеть можно цеплять на свободный `enN` через `hakios_net_attach(&usb_ecm_link)`!
5. **`drivers/iokit/MiniIONetworkStack.cpp`**: уже удовлетворяет запросы `configd` / `InterfaceNamer`, чтобы `SCNetworkInterfaceCopyAll()` не ждал 5 минут.

### 2.2. Что необходимо реализовать с нуля
1. **Публичный `hakios_pmif_write(sid, addr, buf, len)`** в `mtk_pmif.c` (для MT6379 `0x0e`).
2. **Платформенная обвязка `ssusb_klimt.c`**: включение/проверка SPM `0x1c004e1c` (`ssusb-p0`), `0x1c00d0e0` (`scpsys_bus`), тактов `0x1c016090..98` / `0x100000b0..b8`, `usbcfg_ao_clk` `0x16790070..8c` (`hwrscs_vers=2`).
3. **Инициализация PHY `u2phy0` (`0x16730000`) и проверка `mt6379_eusb2_repeater` (`0xd00`)** (и опционально `u3phy0` / `usb_dp_selector` `0x1002d600` для Host SS).
4. **Драйвер MTU3 (`0x16701000` + IPPC `0x16703e00`)**:
   - Режим **polling** (`mtu3_poll()` из `net_thread` или отдельного kernel thread) с последующим переходом на GICv3 INTID **631** (Level High).
   - Обработчик EP0 (`SETUP` -> Device/Config/String дескрипторы CDC-ECM с `bMaxPacketSize0 = 64`, `SET_ADDRESS`, `SET_CONFIGURATION`, `SET_INTERFACE` для alt-setting 1 Data Interface!).
   - Кольцо 36-битных GPD (выделенное физически смежной/uncached или DMA-когерентной памятью, например `kmem_alloc_contig` / `IOMemoryDescriptor` ниже 4GB или с учётом `[35:32]` в `dw0` и `TQCPR/RQCPR`!).

---

## 3. Минимальная пошаговая последовательность bring-up (Device Mode HS, `CDC-ECM`)

Этот чеклист спроектирован так, чтобы каждый шаг можно было проверять логами (`hakios_say`) и чтением статусных регистров:

### Шаг 1. Диагностика состояния, унаследованного от загрузчика (Read-Only Sanity Check)
Перед первым сбросом контроллера замапить и распечатать:
- `SPMI 0x0e`: `0x41d` (`CC_STATUS`), `0x470..0x471` (`VBUS_VOLTAGE * 25 mV`), `0xd00` (eUSB2 repeater chip_rev).
- `SPM`: `0x1c004e1c` (`ssusb-p0` — ожидается `bit 30=1`, `bit 31=1`, `bit 0=1`).
- `IPPC`: `0x16703e10` (`IP_PW_STS1`), `0x16703e14` (`IP_PW_STS2`), `0x16703e24` (`U3/U2 CAP`), `0x16703e50` (`U2_CTRL(0)`).
- `MAC`: `0x167010a4` (IP version `[31:16]`), `0x16701c84` (`MISC_CTRL`, проверить `bit 31` = 36-bit DMA), `0x16703404` (`MAC + 0x2404`, статус `SOFT_CONN` от fastboot).

### Шаг 2. Гарантированное включение питания, тактов и `hwrscs_vers=2`
1. **SPM `ssusb-p0` (`0x1c004e1c`)**: если `(val & 0xc0000001) != 0xc0000001`:
   - `|= 0x4`, ждать `bit 30`; delay 50 us; `|= 0xc`, ждать `bit 31`; `&= ~0x10`; `&= ~0x2`; `|= 0x1`; `&= ~0x100`, ждать `(val & 0x1000) == 0`.
2. **Bus protect (`0x1c00d0e0`)**: записать `0x80` (`switch_port_to_on`).
3. **Такты (`vlp_cksys` `0x1c016000`, `cksys` `0x10000000`)**:
   - Убедиться, что gate-биты сняты (по `clk-mt6991`: в `set/clr` регистрах `0x1c016098` очистить `bit 15` (`0x8000` `vlp_usb_sel`) и при необходимости `bit 23` (`0x800000` `vlp_usb_xhci_sel`), в `0x100000b8` очистить `bit 31` (`0x80000000` `ck_usb_fmcnt_p1_sel`) — или проверить регистр статуса CG перед сбросом).
4. **HWRSCS v2 (`usbcfg_ao_clk@16790000`)**:
   - Для смещений `0x70, 0x74, 0x78, 0x7c, 0x80, 0x84, 0x88, 0x8c`: установить биты `[3:0] = 0xf`.

### Шаг 3. Сброс IPPC и перевод в Device Mode
1. Отключить `SOFT_CONN` для чистого переподключения на хосте: `MAC + 0x2404 &= ~0x1` (пауза ~50–100 мс, чтобы хост зафиксировал disconnect от fastboot!).
2. Импульс `usbcfg_ao_clk@16790000 + 0x0`: `val |= 0x13`, delay 1 мс, `val &= ~0x13`.
3. `IPPC + 0x00`: записать `1`, затем `0` (`IP_SW_RST`).
4. `IPPC + 0x08` (`IP_PW_CTRL2`): очистить `bit 0` (`IP_DEV_PDN = 0`).
5. `IPPC + 0x50` (`U2_CTRL(0)`):
   - Очистить `bits [2:0]` (PDN/SLEEP/HOST_EN) и `bit 7` (`0x80`, `OTG_MAC_AUTO_SEL`).
   - Выставить `bits [12:11] = 0x1800` (`FORCE_MODE = DEVICE`).
6. Дождаться `(readl(IPPC + 0x10) & 0x501) == 0x501` и `(readl(IPPC + 0x14) & 0x1) == 0x1`.
7. **eUSB2 PHY / Repeater**: проверить `u2phy0` (`0x16730300..0x344`) и повторитель `0xd00` на MT6379 (`eusb2_repeater_power_on` из отчёта 04; на первых тестах сравнить дамп `0xd00..0xda5` до и после `IP_SW_RST`, так как SPMI-чип MT6379 независим от сброса SoC IPPC!).

### Шаг 4. Инициализация MAC и QMU (`0x16701000`)
1. Проверить/сбросить device core (`MAC + 0x098`: установить и очистить бит сброса или читать `MAC + 0xa4`).
2. `MAC + 0xc84` (`MISC_CTRL`): выставить `bits [1:0] = 0x3` (`force_vbus = ON`). Если `bit 31` (`is_36bit`) установлен, включить 36-битный формат GPD (и желательно аллоцировать GPD-кольца и буферы в физической памяти `< 4 GB`, чтобы старшие биты `[35:32]` были `0`, хотя код для `[35:32]` элементарен — см. отчёт 02).
3. Инициализировать FIFO-аллокатор (`MAC + 0xc08`/`0xc0c` показывают размер в байтах; выделять по 512-байтным блокам) и EP0:
   - В `MAC + 0x100` (`EP0CSR`): установить `maxp = 64` (`bits [9:0]`).
   - В `MAC + 0x008`: записать `0x37` (разрешить LV1: EP0/EPn, QMU, Common USB, Link).
   - В `MAC + 0x088`: записать `0x10001` (разрешить EP0).
   - В `MAC + 0x854`: разрешить USB Reset / Suspend / Resume (`COMMON_USB_INTR_ENABLE`).
4. Поднять **`SOFT_CONN`**: `MAC + 0x2404 |= 0x41` (`HS_ENABLE | SOFT_CONN`).

### Шаг 5. Обработка Reset, EP0 и QMU Bulk IN/OUT (Polling -> IRQ)
1. В цикле опроса (позже — в обработчике GIC INTID `631`):
   - Проверять `MAC + 0x850 & MAC + 0x854` (Common USB): при `USB_RESET` сбросить адрес (в `MAC + 0x100` / `DEV_ADDR`), остановить старые QMU EP1..N, перепроверить `MAC + 0x800` (ожидается `speed == 3` High-Speed -> `MAC + 0x2444 = 0xa4f0`, `MAC + 0x2404 |= 0x6000`).
   - Проверять `MAC + 0x080 & MAC + 0x084` (`EP0`): при `SETUPPKTRDY` (`MAC + 0x100 bit 17`) прочитать 8 байт из `MAC + 0x300`, очистить `SETUPPKTRDY` / выставить `DATAEND` для zero-data или записать ответ в `MAC + 0x300` + `TXPKTRDY` (`bit 16`).
   - При `SET_CONFIGURATION(1)` и `SET_INTERFACE(data_intf, alt=1)`:
     - Вызвать `config_ep` + `qmu_start` для **EP1 IN (Bulk, 512B)** и **EP1 OUT (Bulk, 512B)** (при необходимости + EP2 IN Interrupt для CDC `NETWORK_CONNECTION` / `CONNECTION_SPEED_CHANGE`).
     - Выложить цепочку свободных RX GPD (по 1600–2048 байт каждый) в `RQCSR(1)` (`MAC + 0x600 + 0x10`) и дёрнуть `RESUME` (`0x2`).
     - Вызвать `hakios_net_link_state_unit(unit, true)`!
   - Проверять `MAC + 0x700 & MAC + 0x704` (`QISAR0`):
     - Для RX done: обойти завершённые GPD (`(dw0 & 1) == 0`), извлечь длину `dw3 & 0xfffff`, передать фрейм в **`hakios_net_input_unit(unit, buf, len)`**, переинициализировать GPD (`HWO | IOC`) и дёрнуть `RQCSR(1) = 0x2`.
     - В `link->transmit(mbuf, length)`: скопировать фрейм в TX DMA-буфер, заполнить свободный TX GPD (`ZLP` бит 6 `0x40` обязателен при `length % 512 == 0`!), `dsb sy`, `dw0 |= 0x81`, записать `TQCSR(1) = 0x2` (`RESUME`).

---

## 4. Чеклист перед началом кодирования и открытые риски

- [ ] **Проверить `hakios_pmif_write` на реальном железе**: вынести `pmif_spmi_write8` из `goodix_mtk.c` в `mtk_pmif.c` (обратить внимание на `PMIF_AP_SWINF`, который использует `mtk_pmif.c`, vs `SWINF_0` в `goodix_mtk.c` — использовать единый канал с блокировкой `spinlock`, чтобы не конфликтовать с goodix/rtc!).
- [ ] **Проверить, сбрасывает ли загрузчик eUSB2-повторитель при передаче управления ядру**: на первом запуске считать дампом `0x16730300..0x344` (`u2phy0`) и `SPMI 0x0e: 0xd00..0xda5` (`mt6379_eusb2_repeater`). Если загрузчик не выключает PHY (только снимает `SOFT_CONN` или держит fastboot), `eusb2_repeater` вообще не придётся трогать для HS Device Mode!
- [ ] **Внимание на DMA-когерентность (ARM64 Non-Cacheable / Clean+Invalidate)**:
  - В XNU `IOBufferMemoryDescriptor` с `kIOMemoryMapCopyback` требует явных `cache flush/invalidate` вокруг каждого GPD и TX/RX буфера, **либо** выделения `kIOMemoryInhibitCache` (Non-Cacheable / Write-Combine), как это обычно делают для колец дескрипторов! Из-за 36-битного поля в GPD (`[35:32]`) критически важно проверять физический адрес каждой страницы.
- [ ] **Проверка `en0` vs `en1` в `drivers/board/net.c`**: при подключении USB CDC-ECM нужно убедиться, что `unit` не занят (например, `hakios_net_attach` с `unit = 0`, `wireless = false` при отсутствии Wi-Fi, либо расширить `HAKIOS_NET_UNITS` при одновременной работе с Wi-Fi).
- [ ] **Риск при сбросе `usbcfg_ao_clk` (`0x16790000`)**: при импульсе `0x13` не потерять настройки `u2phy0` (`0x16730000`). Если `u2phy0` сбрасывается вместе с MAC, обязательно выполнить полную последовательность `u2_phy_instance_init` + `power_on` (отчёт 04) сразу после `ssusb_reset`.
- [ ] **Следующий шаг после Ethernet (`en0`)**: поверх того же `mtu3` (добавив 2 пары Bulk EP или `usbmux` интерфейс в USB Composite Configuration) можно поднять проброс `usbmuxd` к хосту.
- [ ] **Этап 2 (Host Mode `xhci0`)**: после отладки Device Mode добавить переключение `U2_CTRL(0)` в Host (`0x800`), настройку host-параметров `u2phy0`/`u3phy0` + `usb_dp_selector` (`0x1002d600`), включение 5V OTG boost на MT6379 (`0x108 bit 0`, с обязательной защитой от КЗ `0x603..0x606`) и драйвер xHCI на базе `0x16700000` (GIC 632).
