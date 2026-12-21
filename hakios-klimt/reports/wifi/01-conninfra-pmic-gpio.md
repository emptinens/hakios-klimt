# 01. Подсистема `connv3` (`conninfra.ko`), питание PMIC MT6376P, GPIO и тактирование на MT6991

## 1. Архитектурный сдвиг: `connv3` против legacy `consys`

На SoC `MT6991` (Xiaomi 15T Pro / `klimt`) беспроводной combo-чип `MT6653` выделен во внешний кристалл (A-die/D-die по PCIe + UART/GPIO), и управление его питанием, сбросом и сбросом дампов перенесено в новую платформенную архитектуру **`connv3`**.

Подтверждение из `dumps/phone.dts`:
- `consys@40000000` (`phone.dts:12011-12022`): `status = "disabled";` (оставлен только для описания `memory-region` зарезервированной памяти).
- `connv3@0` (`phone.dts:5660-5685`): `compatible = "mediatek,mt6991-connv3";`, `status = "okay";`, `co-clock = <1>;`.
- Связанный узел `wifi@40000000` (`phone.dts:19039-19076`): `compatible = "mediatek,wifi";`, `flavor-bin = "2g2a";`, `power-on-enable = <1>;`, `status = "okay";`.

В `conninfra.ko` платформа MT6991 представлена набором функций `connv3_*_mt6991` и `connv3_conninfra_*_mt6653` (см. `dumps/wifi/connv3_mt6991_dis.txt`):
- `connv3_soc_get_chipid_mt6991` (`0x4f484`): возвращает `0x6991`.
- `connv3_get_adie_chipid_mt6991` (`0x4f490`): возвращает `0x6653`.
- `connv3_reset_type_support_mt6991` (`0x4f49c`): возвращает `1`.

---

## 2. GPIO, PMIC MT6376P и `pinctrl` (`phone.dts` + `connv3_mt6991_dis.txt`)

### 2.1. Таблица пинов из `phone.dts`

| Назначение | Свойство DT / pinctrl state | GPIO (`pio`) | Доп. параметры (из `phone.dts`) |
|---|---|---|---|
| **PMIC FaultB (IRQ)** | `mt6376-gpio[0]` + `interrupts = <0x3a 8>` | **GPIO 202** | `interrupt-parent = <&pio>`, hwirq `0x3a` (58), `IRQ_TYPE_LEVEL_LOW` / trigger `IRQF_ONESHOT \| IRQF_TRIGGER_FALLING` (`0x2002`) |
| **PMIC Enable** | `mt6376-gpio[1]` | **GPIO 201** | Управляется через pinctrl `connsys-pin-pmic-en-set` / `default` |
| **POR Reset (A-die)** | `connsys-pin-por-reset-trigger` / `done` | **GPIO 137** | `pinmux = <0x8900>`, bias-pull-down / trigger |
| **DFD Trigger** | `connsys-pin-dfd-init` / `trigger` / `release` | **GPIO 128** | `pinmux = <0x8000>` (`phone.dts:8090-8115`) |
| **Combo UART / Co-exist** | `connsys-combo-gpio-init` / `pre-on` / `on` | **GPIO 130, 131** (и др.) | Используется при поднятии связи с `MT6653` (`phone.dts:8120-8220`) |

> Внимание: на живом устройстве в `/proc/interrupts` (`dumps/wifi/live/proc_interrupts.txt`) прерывание **`MT6376_FAULT`** зарегистрировано на контроллере `mtk-eint` (домен EINT пинов `0x1002d000` / pinctrl), а в обработчике `connv3_plt_pmic_initial_setting_mt6991` используется `irq_of_parse_and_map(np, 0)` и `devm_request_threaded_irq(..., pmic_fault_handler, 0x2002, "MT6376_FAULT", ...)`.

### 2.2. Инициализация PMIC: `connv3_plt_pmic_initial_setting_mt6991` (`0x4f718`)

Разбор дизассемблинга (`connv3_mt6991_dis.txt:331-545`):
1. Инициализирует `work_struct` **`g_pmic_faultb_work_mt6991`** с функцией **`check_faultb_status`** (`0x51058`).
2. Читает из DT `of_get_named_gpio(np, "mt6376-gpio", 0)` -> **`g_faultb_gpio_mt6991`** (`GPIO 202`) и индекс `1` -> **`g_pmic_en_gpio_mt6991`** (`GPIO 201`).
3. Получает `pinctrl` (`devm_pinctrl_get`), ищет состояния:
   - `"connsys-pin-por-reset-trigger"` -> `.bss+0x26f10`
   - `"connsys-pin-por-reset-done"` -> `.bss+0x26f18`
4. При старте выбирает `"connsys-pin-por-reset-done"` (переводя `POR_RST` в pull-down/неактивное состояние, лог: `POR_RST PD`).
5. Регистрирует IRQ #0 из DT с именем `"MT6376_FAULT"` (`IRQF_ONESHOT | IRQF_TRIGGER_FALLING` = `0x2002`).

### 2.3. Последовательность включения/выключения питания: `connv3_plt_pmic_common_power_ctrl_mt6991` (`0x4f960`)

Разбор дизассемблинга (`connv3_mt6991_dis.txt:548-1084`):

**Включение (`on == 1`, если ещё не включён):**
1. Запрашивает pinctrl state `"connsys-pin-pmic-en-set"`.
2. Выполняет длинную стабилизирующую паузу: **30 последовательных вызовов** `__const_udelay(0x418958)` (~10 ms каждый при типичной калибровке, итого ~300 ms — либо ожидание разряда шины до подачи `PMIC_EN`).
3. Применяет **`pinctrl_select_state("connsys-pin-pmic-en-set")`** -> подаёт `PMIC_EN = 1` на MT6376P (`GPIO 201`).
4. Далее следует задержка стабилизации питания (серия вызовов `__const_udelay(0x418958)`, ~50–100 ms) перед продолжением последовательности.

**Выключение (`on == 0`, если был включён):**
1. Цикл из 210 итераций `__const_udelay(0x418958)` (`mov x19, #-210 ... b.cc 4f9f8`).
2. Выставляет `g_spurious_pmic_exception_mt6991 = 1` (игнорирует ожидаемое падение FaultB при снятии питания).
3. Переводит FAULTB в `"connsys-pin-pmic-faultb-default"` и снимает `"connsys-pin-pmic-en-set"` (`PMIC_EN = 0`).

### 2.4. Сброс по питанию: `connv3_plt_pmic_pwr_rst_mt6991` (`0x50dec`)

Разбор (`connv3_mt6991_dis.txt:2270-2492`):
1. Вызывает `pinctrl_select_state(pinctrl, state_por_reset_trigger)` (активный сброс `GPIO 137`).
2. Выдерживает 30 вызовов `__const_udelay(0x418958)` (порядка 300 ms удержания POR reset).
3. Возвращает `pinctrl_select_state(pinctrl, state_por_reset_done)` (снятие сброса).

### 2.5. Проверка `FAULTB`: `check_faultb_status` (`0x51058`) и `pmic_fault_handler` (`0x51198`)

- При прерывании `MT6376_FAULT`, если `g_spurious_pmic_exception_mt6991 == 0`, планируется `g_pmic_faultb_work_mt6991` на `system_wq`.
- `check_faultb_status` ждёт 10 × `__const_udelay(0x418958)` (~100 ms), затем читает `gpiod_get_raw_value(g_faultb_gpio_mt6991)` и `gpiod_get_raw_value(g_pmic_en_gpio_mt6991)`.
- Если `faultb != 1` (линия просажена), вызывает registered PMIC fault callback (`[bss+0x26f20]`) с `(1, 1)` для аварийного дампа / сброса подсистемы.

### 2.6. Pinctrl combo UART и DFD: `connv3_plt_pinctrl_*_mt6991` (`0x51218..0x518f8`)

1. `connv3_plt_pinctrl_init_mt6991` (`0x51218`):
   - Получает состояния UART/combo: `"connsys-combo-gpio-init"`, `"connsys-combo-gpio-pre-on"`, `"connsys-combo-gpio-on"`.
   - Вызывает `connv3_plt_pinctrl_initial_state()` (`init`).
   - Получает состояния DFD: `"connsys-pin-dfd-init"`, `"connsys-pin-dfd-trigger"`, `"connsys-pin-dfd-release"` и выбирает `dfd-init`.
2. `connv3_plt_pinctrl_setup_pre_mt6991` (`0x5141c`):
   - Переключает пины в `"connsys-combo-gpio-pre-on"` и `"connsys-pin-dfd-release"`.
3. `connv3_plt_pinctrl_setup_done_mt6991` (`0x51528`):
   - После включения питания переводит combo UART пины в рабочее состояние `"connsys-combo-gpio-on"`.

---

## 3. Тактирование (`co_clock`, 32K, `connv3_clk_init_mt6991` и `conninfra.cfg`)

1. `/vendor/firmware/conninfra.cfg` (`17` байт):
   ```ini
   co_clock_flag=1
   ```
   Указывает, что `MT6653` и `MT6991` работают в режиме общего опорного тактирования (co-clock 26 MHz от системного PMIC/clock buffer `MT6685`).
2. `connv3_clk_init_mt6991` (`connv3_mt6991_dis.txt:7-89`):
   - Читает свойство `co-clock` из DT (`connv3@0`: `co-clock = <1>` -> `g_is_co_clock = 1`).
   - Печатает `CFG_CONNINFRA_EAP_COCLOCK not support` (т.е. EAP co-clock в этом билде не используется).
3. `connv3_get_custom_option_mt6991` (`0x4f4a8`):
   - Читает из DT опции `ext-32k-ticks`, `pmic-uvlo-level`, `pmic-rising-uvlo-level` и формирует 4-байтовую структуру custom options (передаётся в прошивку при инициализации).
4. **Внешний 32 кГц клок (`connv3_ext_32k_on`)**:
   - Вызывается непосредственно из `wlan_drv_gen4m_6991_6653.ko` внутри `mt6653_mcu_init` (см. `04-firmware-download-protocol.md`).
   - В `conninfra.ko` (`connv3_core_hw_dis.txt`) `connv3_ext_32k_on` запрашивает состояние внешнего 32K осциллятора через платформенный hook (для работы sleep/LP контроллера).

---

## 4. `connfem.ko` и связка с `wlan_drv_gen4m_6991_6653.ko`

- Файл `/vendor/firmware/connfem.cfg` на `klimt` имеет нулевой размер (`0` байт) — конфигурация Front-End Module (переключатели антенн, PA/LNA, SPDT) полностью задана в Device Tree (`connfem` узлы) и читается драйвером `connfem.ko`.
- В `mt6653_mcu_init` Wi-Fi драйвер вызывает экспортируемый символ `connfem_sku_flag_u8(0, "fe-bt-wf-usage", &flag)` для получения конфигурации совместного использования антенны BT/Wi-Fi.

---

## 5. Встроенный дамп и регистры `connv3` на MT6653 (`connv3_conninfra_*_mt6653`)

В `connv3_mt6991_dis.txt` (функции `connv3_conninfra_bus_dump_mt6653` `0x518f8`, `connv3_conninfra_power_info_dump_mt6653` `0x51ec4`, `connv3_conninfra_dump_von_mt6653` `0x525e4`) содержатся адреса внутренних регистров `MT6653` (`cb_infra` / `conn_infra`), которые `connv3` умеет читать при сбое через UART/PCIe:
- Это же подтверждается `wifi_chip_power_on` из `dmesg` на телефоне:
  ```
  [connv3_pwr_on] drv=[3] ref_cnt=[0]
  connv3_plt_pmic_common_power_ctrl_mt6991 ... PMIC_EN=1
  ```

### Ключевой вывод для HakiOS
Чтобы запитать `MT6653` без Linux-подсистем `connv3` и `pinctrl`, в HakiOS достаточно реализовать детерминированную последовательность над четырьмя пинами SoC (`GPIO@1002d000`):
1. Сбросить `POR_RST` (`GPIO 137`) в low (inactive / PD).
2. Выдержать задержку и поднять `PMIC_EN` (`GPIO 201 = 1`), затем выдержать >= 50–100 ms стабилизации MT6376P.
3. Убедиться, что `FAULTB` (`GPIO 202`) остался в состоянии `1` (high — нет КЗ/UVLO).
4. Настроить combo/UART пины (`GPIO 130/131` и `GPIO 128` DFD в `init`/`release`), после чего можно поднимать шину **PCIe Gen3 (`0x16910000`)**.
